/**
 * XeniaDestiny (SA2): see xdr_fireteam.h. Reads (and the one title call) at the xcall safe point, through the same checks as
 * xdr_notice_player's reads (one heap, readable pages).
 */
#include "xenia/xdr_fireteam.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/byte_order.h"
#include "xenia/base/logging.h"
#include "xenia/emulator.h"
#include "xenia/memory.h"
#include "xenia/xdr_notice_player.h"
#include "xenia/xdr_xcall.h"

namespace xe {
namespace xdr_notice {
namespace {

constexpr uint32_t kSessionMgrPtr = 0x8353A740u;   // *(ptr): the network session manager (0x826AA9B0); byte 0 = live
constexpr uint32_t kSessionSlotStride = 0x11B08u;  // per session index (0x824C68E0)
constexpr uint32_t kSessionStride = 0x8D80u;       // double buffer inside a slot
constexpr uint32_t kOffUpdate = 0x18, kOffLeader = 0x1C, kOffHost = 0x20, kOffLocal = 0x5D14, kOffState = 0x7FA0;
constexpr uint32_t kOffPlayerMask = 0x1D04, kOffPlayers = 0x1D08, kPlayerSize = 0xE0, kPlayerMax = 20;
constexpr uint32_t kPlayerXuid = 0x48, kPlayerPeer = 0xC;  // live sa2b: +0x48 = the XUID; +4 is another per-player id
constexpr uint32_t kDelegateLeadership = 0x82BACE88u;  // (session index, player index) -> 1 sent / applied
constexpr uint32_t kSafeTimeoutMs = 2000;
constexpr int kLogCap = 60;

std::atomic<int> g_log{0};
std::atomic<bool> g_watch{false};
std::atomic<bool> g_busy{false};
std::mutex g_tick_mu;
std::string g_last_event_key;
std::chrono::steady_clock::time_point g_next_tick;

void Log(const std::string& s) {
  if (g_log.fetch_add(1) < kLogCap) XELOGI("XDR: fireteam {}", s);
}

bool ReadU32(Memory* memory, uint32_t addr, uint32_t* out) {
  if (addr < 0x10000 || uint64_t(addr) + 4 > 0x100000000ull) return false;
  BaseHeap* heap = memory->LookupHeap(addr);
  if (!heap || heap != memory->LookupHeap(addr + 3)) return false;
  uint32_t p0 = 0, p1 = 0;
  if (!heap->QueryProtect(addr, &p0) || !heap->QueryProtect(addr + 3, &p1)) return false;
  if (!(p0 & kMemoryProtectRead) || !(p1 & kMemoryProtectRead)) return false;
  *out = xe::load_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(addr));
  return true;
}

struct Player {
  uint32_t index = 0;
  uint64_t xuid = 0;
  uint32_t peer = 0;
};

struct Snapshot {
  bool ok = false;        // a live fireteam session was read
  std::string why;        // when !ok: no_fireteam (+ detail)
  uint32_t session = 0, state = 0, leader = 0, host = 0, local = 0, mask = 0;
  std::vector<Player> players;
  uint64_t LeaderXuid() const {
    for (const Player& p : players) {
      if (p.peer == leader) return p.xuid;
    }
    return 0;
  }
};

// Game thread only.
Snapshot ReadSession(Memory* memory) {
  Snapshot s;
  uint32_t mgr = 0, slot_cur = 0, live = 0;
  if (!ReadU32(memory, kSessionMgrPtr, &mgr) || mgr < 0x10000 || !ReadU32(memory, mgr, &live) || (live >> 24) == 0) {
    s.why = "no_fireteam";
    return s;
  }
  const uint32_t slot = mgr + 0 * kSessionSlotStride + 8;
  if (!ReadU32(memory, slot, &slot_cur) || slot_cur > 1) {
    s.why = "no_fireteam";
    return s;
  }
  s.session = slot + slot_cur * kSessionStride + 8;
  uint32_t update = 0;
  if (!ReadU32(memory, s.session + kOffState, &s.state) || !ReadU32(memory, s.session + kOffUpdate, &update) ||
      !ReadU32(memory, s.session + kOffLeader, &s.leader) || !ReadU32(memory, s.session + kOffHost, &s.host) ||
      !ReadU32(memory, s.session + kOffLocal, &s.local) || !ReadU32(memory, s.session + kOffPlayerMask, &s.mask)) {
    s.why = "no_fireteam";
    return s;
  }
  if (s.state < 4 || s.state > 9 || update == 0xFFFFFFFFu) {
    s.why = "no_fireteam";
    return s;
  }
  for (uint32_t i = 0; i < kPlayerMax; ++i) {
    if (!(s.mask & (1u << i))) continue;
    const uint32_t rec = s.session + kOffPlayers + i * kPlayerSize;
    uint32_t hi = 0, lo = 0, peer = 0;
    if (!ReadU32(memory, rec + kPlayerXuid, &hi) || !ReadU32(memory, rec + kPlayerXuid + 4, &lo) ||
        !ReadU32(memory, rec + kPlayerPeer, &peer)) {
      continue;
    }
    Player p;
    p.index = i;
    p.xuid = (uint64_t(hi) << 32) | lo;
    p.peer = peer;
    s.players.push_back(p);
  }
  s.ok = true;
  return s;
}

std::string RcWhy(uint32_t rc) {
  switch (rc) {
    case xdr_xcall::kRcDisabled: return "no_safe_point (xcall off)";
    case xdr_xcall::kRcNoSafePoint: return "no_safe_point";
    case xdr_xcall::kRcTimeout: return "busy (the game thread did not reach a safe point in time)";
    case xdr_xcall::kRcQueueFull: return "busy (safe-point queue full)";
    default: return fmt::format("no_safe_point (rc {})", rc);
  }
}

// Runs `fn` at the safe point. -> the rc (0 = ran).
uint32_t AtSafePoint(std::function<void()> fn) {
  xdr_xcall::CallResult rs;
  xdr_xcall::SubmitWork(std::move(fn), kSafeTimeoutMs, &rs);
  return rs.rc;
}

bool ReadNow(Snapshot* out, std::string* why) {
  Emulator* emu = CurrentEmulator();
  if (!emu || !emu->memory()) {
    *why = "no_safe_point (no emulator)";
    return false;
  }
  Memory* memory = emu->memory();
  auto snap = std::make_shared<Snapshot>();
  uint32_t rc = AtSafePoint([memory, snap]() { *snap = ReadSession(memory); });
  if (rc != xdr_xcall::kRcOk) {
    *why = RcWhy(rc);
    return false;
  }
  *out = *snap;
  return true;
}

std::string Hex(uint64_t v) { return fmt::format("{:016X}", v); }

std::string MembersJson(const Snapshot& s) {
  std::string out = "[";
  for (size_t i = 0; i < s.players.size(); ++i) out += (i ? ",\"" : "\"") + Hex(s.players[i].xuid) + "\"";
  return out + "]";
}

std::string StateFields(const Snapshot& s) {
  return fmt::format("\"leader\":\"{}\",\"members\":{},\"self_leader\":{},\"self_host\":{},\"session_state\":{}", Hex(s.LeaderXuid()),
                     MembersJson(s), s.leader == s.local ? "true" : "false", s.host == s.local ? "true" : "false", s.state);
}

std::string Fail(const std::string& op, long long req, const std::string& why) {
  Log(fmt::format("{} req={} ok=false why={}", op, req, why));
  return fmt::format("{{\"reply\":\"fireteam\",\"req\":{},\"op\":\"{}\",\"ok\":false,\"why\":\"{}\"}}\n", req, op, why);
}

bool ParseXuid(const std::string& hex, uint64_t* out) {
  if (hex.size() != 16) return false;
  uint64_t v = 0;
  for (char c : hex) {
    int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
    if (d < 0) return false;
    v = (v << 4) | uint64_t(d);
  }
  *out = v;
  return v != 0;
}

std::string Promote(const std::string& xuid_hex, long long req) {
  uint64_t xuid = 0;
  if (!ParseXuid(xuid_hex, &xuid)) return Fail("promote", req, "bad_xuid");
  Emulator* emu = CurrentEmulator();
  if (!emu || !emu->memory()) return Fail("promote", req, "no_safe_point (no emulator)");
  Memory* memory = emu->memory();
  struct Out {
    Snapshot before;
    std::string why;
    uint32_t index = 0, target_peer = 0;
    bool called = false, ran = false;
    uint64_t r3 = 0;
  };
  auto o = std::make_shared<Out>();
  // 1. checks and the title's own call, at one safe point
  uint32_t rc = AtSafePoint([memory, o, xuid]() {
    o->before = ReadSession(memory);
    const Snapshot& s = o->before;
    if (!s.ok) {
      o->why = s.why;
      return;
    }
    if (s.leader != s.local) {
      o->why = "not_leader";
      return;
    }
    const Player* t = nullptr;
    for (const Player& p : s.players) {
      if (p.xuid == xuid) t = &p;
    }
    if (!t) {
      o->why = "not_a_member";
      return;
    }
    if (t->peer == s.local) {
      o->why = "already_leader";
      return;
    }
    o->index = t->index;
    o->target_peer = t->peer;
    const uint64_t args[2] = {0, t->index};
    o->called = true;
    o->ran = xdr_xcall::CallHere(kDelegateLeadership, args, 2, &o->r3);
  });
  if (rc != xdr_xcall::kRcOk) return Fail("promote", req, RcWhy(rc));
  if (!o->called) return Fail("promote", req, o->why);
  if (!o->ran) return Fail("promote", req, "call_failed");
  if ((o->r3 & 0xFF) == 0) return Fail("promote", req, "refused (the title's delegate_leadership returned 0)");
  // 2. the leader change in this console's membership: at once when this console is also the host, else when the host's membership
  //    update arrives. Up to 5 s.
  Snapshot after;
  bool confirmed = false;
  for (int i = 0; i < 20 && !confirmed; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(i == 0 ? 50 : 250));
    std::string w;
    if (ReadNow(&after, &w) && after.ok && after.leader == o->target_peer) confirmed = true;
  }
  Log(fmt::format("promote req={} ok=true xuid={} player={} peer={} confirmed={} (leader peer {} -> {}, host peer {}, local {})", req,
                  xuid_hex, o->index, o->target_peer, confirmed ? "true" : "false", o->before.leader, after.ok ? after.leader : 0xFFFFFFFFu,
                  o->before.host, o->before.local));
  return fmt::format("{{\"reply\":\"fireteam\",\"req\":{},\"op\":\"promote\",\"ok\":true,\"why\":\"\",\"xuid\":\"{}\",\"confirmed\":{}{}}}\n",
                     req, Hex(xuid), confirmed ? "true" : "false", after.ok ? "," + StateFields(after) : std::string());
}

}  // namespace

std::string FireteamRequest(const std::string& op, const std::string& xuid_hex, long long req, bool watch_on) {
  if (op == "watch") {
    g_watch.store(watch_on);
    {
      std::lock_guard<std::mutex> lock(g_tick_mu);
      g_last_event_key.clear();  // the first tick sends the current state
      g_next_tick = std::chrono::steady_clock::now();
    }
    Log(fmt::format("watch req={} on={}", req, watch_on ? "true" : "false"));
    return fmt::format("{{\"reply\":\"fireteam\",\"req\":{},\"op\":\"watch\",\"ok\":true,\"why\":\"\",\"on\":{}}}\n", req,
                       watch_on ? "true" : "false");
  }
  if (op != "promote" && op != "state") return Fail(op.empty() ? "?" : op, req, "unknown_op");
  bool expected = false;
  if (!g_busy.compare_exchange_strong(expected, true)) return Fail(op, req, "busy");
  std::string line;
  if (op == "promote") {
    line = Promote(xuid_hex, req);
  } else {
    Snapshot s;
    std::string why;
    if (!ReadNow(&s, &why)) {
      line = Fail("state", req, why);
    } else if (!s.ok) {
      line = Fail("state", req, s.why);
    } else {
      line = fmt::format("{{\"reply\":\"fireteam\",\"req\":{},\"op\":\"state\",\"ok\":true,\"why\":\"\",{}}}\n", req, StateFields(s));
    }
  }
  g_busy.store(false);
  return line;
}

bool FireteamWatching() { return g_watch.load(std::memory_order_relaxed); }

void FireteamTick(const std::function<bool(const std::string&)>& send) {
  {
    std::lock_guard<std::mutex> lock(g_tick_mu);
    auto now = std::chrono::steady_clock::now();
    if (now < g_next_tick) return;
    g_next_tick = now + std::chrono::seconds(2);
  }
  bool expected = false;
  if (!g_busy.compare_exchange_strong(expected, true)) return;  // a request is reading; next tick
  Snapshot s;
  std::string why;
  const bool read = ReadNow(&s, &why);
  g_busy.store(false);
  if (!read) return;
  const std::string key = s.ok ? Hex(s.LeaderXuid()) + MembersJson(s) : std::string("none");
  {
    std::lock_guard<std::mutex> lock(g_tick_mu);
    if (key == g_last_event_key) return;
    g_last_event_key = key;
  }
  std::string line = s.ok ? fmt::format("{{\"event\":\"fireteam\",\"leader\":\"{}\",\"members\":{}}}\n", Hex(s.LeaderXuid()), MembersJson(s))
                          : std::string("{\"event\":\"fireteam\",\"leader\":\"\",\"members\":[]}\n");
  Log("event " + line.substr(0, line.size() - 1));
  send(line);
}

void FireteamReset() { g_watch.store(false); }

}  // namespace xdr_notice
}  // namespace xe
