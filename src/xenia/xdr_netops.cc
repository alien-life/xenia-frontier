/**
 * XeniaDestiny (NETOPS-1): see xdr_netops.h. Every guest access is checked (one heap, readable pages; the same rule as
 * xdr_fireteam's ReadU32) and runs on the game thread at the xcall safe point. The layouts are the ones the agent tooling
 * verified live (tools/xops/units.py, kill.py; destiny_re/tools/sensor_dump.py; FINDINGS X305 / X390; NOTES_W3):
 *
 *   object handle h -> record = OBJECTS.base + (h & 0x1FFF) * stride, object = record - (u32(record + 8) & mask)
 *   vitality component: an object of type 0x80AABF2C whose node handle (+0x1C) is the unit's (or the player's) node
 *   tag handle -> body: the tag table at *TABLE_PTR (sensor_dump.Reader.resolve)
 *   health / shield: the definition's vitality rows and instances, fraction slots at o + 0x290 + rel + 0x10 + 4 k
 *   squads: the sensor registry's type-1 slots; each slot's replication record (+0x104) carries the wire key (bundle, type, index)
 */
#include "xenia/xdr_netops.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/byte_order.h"
#include "xenia/base/logging.h"
#include "xenia/emulator.h"
#include "xenia/memory.h"
#include "xenia/xdr_notice.h"
#include "xenia/xdr_notice_player.h"
#include "xenia/xdr_xcall.h"

namespace xe {
namespace xdr_notice {
namespace {

// ---- 360 build 41375 addresses (tools/symbols_41375.json, tools/symbols.d/kill.json) ---------------------------------------------
constexpr uint32_t kLocalPlayersPtr = 0x835B9F40u;  // LOCAL_PLAYERS_PTR: *(ptr) + 0xD8 + 4 * controller = the local player handle
constexpr uint32_t kPlayersPtr = 0x835B9E78u;       // PLAYERS_PTR: *(*(ptr) + 4) + (handle & 0xFFFF) * 0x27B0 = the player record
constexpr uint32_t kPlayerSize = 0x27B0u, kPlayerObject = 0x644u, kLocalHandleOff = 0xD8u;
constexpr uint32_t kObjects = 0x83346A10u;          // OBJECTS: +8 base, +0xC stride, +0x10 capacity, +0x24 mask
constexpr uint32_t kTablePtr = 0x8347C860u;         // TABLE_PTR: the tag table holder
constexpr uint32_t kHealthTypePtr = 0x833ADED0u;    // HEALTH_TYPE_PTR: **ptr = the death-vitality entry type (0x80802375)
constexpr uint32_t kPools = 0x833F5680u;            // POOLS
constexpr uint32_t kRegistryHandle = 0x833469B0u;   // REGISTRY_HANDLE: u16 pool handle of the sensor registry
constexpr uint32_t kActorsBase = 0x83348008u, kActorsStride = 0x8334800Cu;
constexpr uint32_t kNodesBase = 0x83346718u, kNodesStride = 0x8334671Cu;
constexpr uint32_t kSimPlayers = 0x833462A0u;       // SIMPLAYERS: +8 base, +0xC stride
constexpr uint32_t kNullSourcePtr = 0x83353248u;    // NULL_SOURCE_PTR (INFERRED; the block is checked before use)
constexpr uint32_t kFnObjectCtx = 0x824D4AD0u;      // FN_OBJECT_CTX (VERIFIED): r3 = out ctx, r4 = vitality component
constexpr uint32_t kFnObjectKill = 0x8273BF20u;     // FN_OBJECT_KILL (VERIFIED): r3 = ctx, r4 = damage source (0x30 bytes)
constexpr uint32_t kFnLocalSimPlayer = 0x82418858u; // FN_LOCAL_SIMPLAYER (VERIFIED): r3 = out u32

constexpr uint32_t kVitalityType = 0x80AABF2Cu;
constexpr uint32_t kObjDeadFlags = 0x2A0u, kObjFractionRel = 0x290u, kObjScale = 0x2B0u, kObjMaxBit1 = 0x9Cu, kObjMaxBit2 = 0x24u;
constexpr uint32_t kObjSize = 0x2C0u;
// sensor registry (sensor_dump.py; same members on 360, symbols_41375 REGISTRY_HANDLE evidence)
constexpr uint32_t kRSlots = 0x510u, kRSlotSize = 0x1Cu, kRTypeIndex = 0x15510u, kRTypeTable = 0x16D10u, kMaxSlots = 3072;
constexpr uint32_t kSRecord = 0x104u, kSqActorCount = 0x1D8u, kSqActors = 0x1E0u, kSqSense = 0x108u;
constexpr uint32_t kActorNode = 0x2Cu, kActorObject = 0x30u;

constexpr uint32_t kSafeTimeoutMs = 2000;
constexpr size_t kMaxWatches = 8, kMaxUnitsPerWatch = 32, kMaxThresholds = 8;
constexpr int kLogCap = 200;
constexpr uint32_t kScratchTail = 0x200;  // the last 0x200 bytes of the xcall scratch area (xguest allocates from its start)

std::atomic<int> g_log{0};
void Log(const std::string& s) {
  if (g_log.fetch_add(1) < kLogCap) XELOGI("XDR: netops {}", s);
}

double NowS() {
  static const auto t0 = std::chrono::steady_clock::now();
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

std::string Esc(const std::string& s) {
  std::string out;
  for (char c : s) out.push_back(c == '"' || c == '\\' ? '\'' : (c == '\n' || c == '\r' ? ' ' : c));
  return out;
}

// ---- checked guest reads (game thread) ---------------------------------------------------------------------------------------------
struct G {
  Memory* mem;
  bool Readable(uint32_t addr, uint32_t n) {
    if (addr < 0x10000 || n == 0 || uint64_t(addr) + n > 0x100000000ull) return false;
    BaseHeap* heap = mem->LookupHeap(addr);
    if (!heap || heap != mem->LookupHeap(addr + n - 1)) return false;
    for (uint64_t page = addr & ~0xFFFull; page <= uint64_t(addr + n - 1); page += 0x1000) {
      uint32_t p = 0;
      const uint32_t a = page < addr ? addr : uint32_t(page);
      if (!heap->QueryProtect(a, &p) || !(p & kMemoryProtectRead)) return false;
    }
    return true;
  }
  const uint8_t* P(uint32_t addr) { return mem->TranslateVirtual<const uint8_t*>(addr); }
  bool U32(uint32_t a, uint32_t* v) {
    if (!Readable(a, 4)) return false;
    *v = xe::load_and_swap<uint32_t>(P(a));
    return true;
  }
  bool S32(uint32_t a, int32_t* v) {
    uint32_t u = 0;
    if (!U32(a, &u)) return false;
    *v = int32_t(u);
    return true;
  }
  bool U16(uint32_t a, uint16_t* v) {
    if (!Readable(a, 2)) return false;
    *v = xe::load_and_swap<uint16_t>(P(a));
    return true;
  }
  bool U8(uint32_t a, uint8_t* v) {
    if (!Readable(a, 1)) return false;
    *v = *P(a);
    return true;
  }
  bool F32(uint32_t a, float* f) {
    uint32_t u = 0;
    if (!U32(a, &u)) return false;
    std::memcpy(f, &u, 4);
    return true;
  }
};

// object handle -> object address (0 when it does not resolve to an object whose own handle at +0x14 is h)
uint32_t ResolveObject(G& g, uint32_t h, bool check_own = true) {
  if (h == 0 || h == 0xFFFFFFFFu) return 0;
  uint32_t base = 0, stride = 0, mask = 0, tail = 0;
  if (!g.U32(kObjects + 8, &base) || !g.U32(kObjects + 0xC, &stride) || !g.U32(kObjects + 0x24, &mask)) return 0;
  const uint32_t rec = base + (h & 0x1FFF) * stride;
  if (!g.U32(rec + 8, &tail)) return 0;
  const uint32_t o = rec - (tail & mask);
  if (check_own) {
    uint32_t own = 0;
    if (!g.U32(o + 0x14, &own) || own != h) return 0;
  }
  return o;
}

// tag handle -> body (sensor_dump.Reader.resolve), 0 when unreadable
uint32_t TagBody(G& g, uint32_t h) {
  if (h == 0 || h == 0xFFFFFFFFu) return 0;
  const uint32_t hi = h >> 13;
  const uint32_t index = hi & ((h & 0x80000000u) ? 0x3FFFu : 0x3FFu);
  uint32_t holder = 0, table = 0, data = 0, stride = 0, emask = 0, tail = 0;
  if (!g.U32(kTablePtr, &holder) || !g.U32(holder, &table)) return 0;
  const uint32_t ent = table + index * 0x40;
  if (!g.U32(ent + 0x10, &data) || !g.U32(ent + 0x30, &stride) || !g.U32(ent + 0x34, &emask)) return 0;
  const uint32_t rec = data + (h & 0x1FFF) * stride;
  if (!g.U32(rec + 8, &tail)) return 0;
  return rec - (tail & emask);
}

struct Vit {
  bool ok = false;
  bool dead = false;
  uint8_t flags = 0;
  bool has_health = false, has_shield = false, has_death_row = false;
  double health = 0, health_max = 0, shield = 0, shield_max = 0;  // fractions and maxima
};

// tools/xops/units.py parse_object + death_vitality, read only
Vit ParseVitality(G& g, uint32_t o, uint32_t death_type) {
  Vit v;
  if (!g.Readable(o, kObjSize)) return v;
  uint32_t typ = 0, tag = 0, off = 0, rel = 0;
  g.U32(o + 8, &typ);
  if (typ != kVitalityType) return v;
  g.U8(o + kObjDeadFlags, &v.flags);
  v.dead = (v.flags & 1) != 0;
  g.U32(o, &tag);
  g.U32(o + 4, &off);
  g.U32(o + kObjFractionRel, &rel);
  float scale = 0, mx1 = 0, mx2 = 0;
  g.F32(o + kObjScale, &scale);
  g.F32(o + kObjMaxBit1, &mx1);
  g.F32(o + kObjMaxBit2, &mx2);
  const uint32_t body = TagBody(g, tag);
  if (!body) return v;
  const uint32_t d = body + off;
  int32_t n = 0, ninst = 0;
  uint32_t rrel = 0, irel = 0;
  if (!g.S32(d + 0x110, &n) || n < 0 || n > 16 || !g.U32(d + 0x114, &rrel) || !g.S32(d + 0x1CC, &ninst) || !g.U32(d + 0x1D0, &irel)) {
    return v;
  }
  int death_row = -1;
  struct Row { int kind; double frac, max; };
  std::vector<std::pair<int, Row>> rows;
  for (int i = 0; i < n; ++i) {
    const uint32_t row = d + 0x114 + rrel + 0x10 + uint32_t(i) * 0x8C;
    uint8_t kind_u = 0;
    int32_t j = -1;
    if (!g.U8(row + 0x6C, &kind_u) || !g.S32(row + 0x70, &j)) return v;
    // the death vitality (sub_3DE1C8): a sub-block entry of the health type with bit 0
    if (death_row < 0 && death_type) {
      int32_t nsub = 0;
      uint32_t srel = 0;
      if (g.S32(row + 0x44, &nsub) && g.U32(row + 0x48, &srel)) {
        for (int s = 0; s < std::min(nsub, 16) && death_row < 0; ++s) {
          const uint32_t sub = row + 0x48 + srel + 0x10 + uint32_t(s) * 0x88;
          int32_t nent = 0;
          uint32_t erel = 0;
          if (!g.S32(sub + 0x7C, &nent) || !g.U32(sub + 0x80, &erel)) break;
          for (int k = 0; k < std::min(nent, 32); ++k) {
            const uint32_t slot = sub + 0x80 + erel + 0x10 + 4 * uint32_t(k);
            uint32_t r = 0, t = 0;
            uint8_t b = 0;
            if (!g.U32(slot, &r) || r == 0) continue;
            const uint32_t tgt = slot + r;
            if (g.U32(tgt - 4, &t) && t == death_type && g.U8(tgt, &b) && (b & 1)) {
              death_row = i;
              break;
            }
          }
        }
      }
    }
    if (j < 0 || j >= ninst) continue;
    const uint32_t inst = d + 0x1D0 + irel + 0x10 + uint32_t(j) * 0x3C;
    uint32_t k = 0;
    float base = 0, frac = 0;
    uint8_t fl = 0;
    if (!g.U32(inst, &k) || k > 63 || !g.F32(inst + 4, &base) || !g.U8(inst + 0xC, &fl)) continue;
    if (!g.F32(o + kObjFractionRel + rel + 0x10 + 4 * k, &frac)) continue;
    const double mx = (fl & 2) ? mx1 : ((fl & 4) ? mx2 : double(base) * scale);
    rows.push_back({i, Row{int(int8_t(kind_u)), frac, mx}});
  }
  v.has_death_row = death_row >= 0;
  for (const auto& r : rows) {
    if (r.second.kind == 0 && !v.has_health) {
      v.has_health = true;
      v.health = r.second.frac;
      v.health_max = r.second.max;
    }
  }
  if (!v.has_health && death_row >= 0) {
    for (const auto& r : rows) {
      if (r.first == death_row) {
        v.has_health = true;
        v.health = r.second.frac;
        v.health_max = r.second.max;
      }
    }
  }
  double sv = 0, sm = 0;
  for (const auto& r : rows) {
    if (r.second.kind == 1 || r.second.kind == 2) {
      v.has_shield = true;
      sv += r.second.frac * r.second.max;
      sm += r.second.max;
    }
  }
  if (v.has_shield) {
    v.shield_max = sm;
    v.shield = sm > 0 ? sv / sm : 0;
  }
  v.ok = !rows.empty();
  return v;
}

uint32_t DeathType(G& g) {
  uint32_t p = 0, t = 0;
  if (!g.U32(kHealthTypePtr, &p) || !g.U32(p, &t)) return 0;
  return t;
}

// node handle -> its vitality component (the one with a death row when there are several: the raid Praetorian has two, W8-25).
// One pass over the OBJECTS records for every wanted node. Game thread.
void FindVitality(G& g, const std::set<uint32_t>& nodes, uint32_t death_type, std::map<uint32_t, uint32_t>* out) {
  uint32_t base = 0, stride = 0, cap = 0, mask = 0;
  if (nodes.empty() || !g.U32(kObjects + 8, &base) || !g.U32(kObjects + 0xC, &stride) || !g.U32(kObjects + 0x10, &cap) ||
      !g.U32(kObjects + 0x24, &mask)) {
    return;
  }
  if (stride < 0x18 || stride > 0x40 || cap == 0 || cap > 0x4000 || !g.Readable(base, cap * stride)) return;
  const uint8_t* arr = g.P(base);
  std::map<uint32_t, bool> with_death;
  for (uint32_t i = 0; i < cap; ++i) {
    const uint8_t* rec = arr + size_t(i) * stride;
    if (xe::load_and_swap<uint32_t>(rec) == 0) continue;
    const uint32_t o = (base + i * stride) - (xe::load_and_swap<uint32_t>(rec + 8) & mask);
    if (!g.Readable(o, 0x20)) continue;
    const uint8_t* hdr = g.P(o);
    if (xe::load_and_swap<uint32_t>(hdr + 8) != kVitalityType) continue;
    const uint32_t node = xe::load_and_swap<uint32_t>(hdr + 0x1C);
    if (!nodes.count(node)) continue;
    auto it = with_death.find(node);
    if (it != with_death.end() && it->second) continue;  // already the one with a death row
    Vit v = ParseVitality(g, o, death_type);
    if (!v.ok) continue;
    (*out)[node] = o;
    with_death[node] = v.has_death_row;
  }
}

// the local player's object node handle; 0 + why when there is none
uint32_t LocalPlayerNode(G& g, std::string* why) {
  uint32_t table = 0;
  if (!g.U32(kLocalPlayersPtr, &table) || table == 0) {
    *why = "no local player table (not in a game world)";
    return 0;
  }
  uint32_t handle = 0xFFFFFFFFu;
  for (uint32_t c = 0; c < 4; ++c) {
    uint32_t h = 0;
    if (g.U32(table + kLocalHandleOff + 4 * c, &h) && h != 0xFFFFFFFFu) {
      handle = h;
      break;
    }
  }
  if (handle == 0xFFFFFFFFu) {
    *why = "no local player";
    return 0;
  }
  uint32_t pb = 0, players = 0, obj_h = 0;
  if (!g.U32(kPlayersPtr, &pb) || !g.U32(pb + 4, &players) || !g.U32(players + (handle & 0xFFFF) * kPlayerSize + kPlayerObject, &obj_h)) {
    *why = "player record unreadable";
    return 0;
  }
  if (obj_h == 0xFFFFFFFFu) {
    *why = "the player has no object (dead or not spawned)";
    return 0;
  }
  const uint32_t obj = ResolveObject(g, obj_h, false);
  uint32_t node = 0;
  if (!obj || !g.U32(obj + 0x1C, &node) || node == 0xFFFFFFFFu) {
    *why = "the player's object has no node";
    return 0;
  }
  return node;
}

// a vitality component is still what it was: tag, type, node (re-checked right before a call; X390's stale-object crash)
bool StillVitality(G& g, uint32_t o, uint32_t node, uint32_t* tag) {
  uint32_t t = 0, typ = 0, n = 0;
  if (!g.Readable(o, kObjSize) || !g.U32(o, &t) || t == 0 || t == 0xFFFFFFFFu || !g.U32(o + 8, &typ) || typ != kVitalityType ||
      !g.U32(o + 0x1C, &n) || n != node) {
    return false;
  }
  *tag = t;
  return true;
}

uint32_t NodeFlags(G& g, uint32_t node) {
  uint32_t base = 0, stride = 0, f = 0;
  if (!g.U32(kNodesBase, &base) || !g.U32(kNodesStride, &stride) || stride == 0 || stride > 0x400) return 0;
  if (!g.U32(base + (node & 0x1FFF) * stride + 4, &f)) return 0;
  return f;
}

uint32_t SafeWork(std::function<void()> fn) {
  xdr_xcall::CallResult rs;
  xdr_xcall::SubmitWork(std::move(fn), kSafeTimeoutMs, &rs);
  return rs.rc;
}

std::string RcWhy(uint32_t rc) {
  switch (rc) {
    case xdr_xcall::kRcDisabled: return "no_safe_point (xcall off: --pine xenia)";
    case xdr_xcall::kRcNoSafePoint: return "no_safe_point";
    case xdr_xcall::kRcTimeout: return "busy (no safe point in time)";
    case xdr_xcall::kRcQueueFull: return "busy (safe-point queue full)";
    default: return fmt::format("safe point rc {}", rc);
  }
}

std::string F(double v) { return std::isfinite(v) ? fmt::format("{:.4f}", v) : "null"; }

// ---- kill_player ------------------------------------------------------------------------------------------------------------------
std::mutex g_kill_mu;
double g_last_kill = -1e9;
constexpr double kKillMinGapS = 2.0;

struct KillStep {
  bool found = false, dead_before = false, called = false, ran_ctx = false, ran_kill = false;
  std::string why;
  uint32_t node = 0, vo = 0;
  Vit before;
};

}  // namespace

std::string NetopsKillPlayer(long long req, const std::string& source_in) {
  const std::string source = source_in.empty() ? "ambient" : source_in;
  auto reply = [&](bool ok, const std::string& why, const std::string& extra) {
    std::string line = fmt::format("{{\"reply\":\"kill_player\",\"req\":{},\"ok\":{},\"why\":\"{}\",\"source\":\"{}\"{}}}\n", req,
                                   ok ? "true" : "false", Esc(why), Esc(source), extra);
    Log(fmt::format("kill_player req={} ok={} why={} source={}{}", req, ok ? "true" : "false", why, source, extra));
    return line;
  };
  if (source != "ambient" && source != "self") return reply(false, "bad_source (ambient | self)", "");
  {
    std::lock_guard<std::mutex> lock(g_kill_mu);
    const double now = NowS();
    if (now - g_last_kill < kKillMinGapS) return reply(false, "rate_limited (one kill per 2 s)", "");
    g_last_kill = now;
  }
  Emulator* emu = CurrentEmulator();
  if (!emu || !emu->memory()) return reply(false, "no_emulator", "");
  uint32_t src_rc = 0, sbase = 0, ssize = 0;
  xdr_xcall::GetScratch(&src_rc, &sbase, &ssize);
  if (src_rc != xdr_xcall::kRcOk || ssize < kScratchTail) return reply(false, RcWhy(xdr_xcall::kRcDisabled), "");
  const uint32_t area = sbase + ssize - kScratchTail;  // ctx +0 (0x20), source +0x40 (0x30), out +0x80
  Memory* memory = emu->memory();
  Vit first;
  bool have_first = false;
  int attempts = 0;
  for (attempts = 1; attempts <= 2; ++attempts) {
    auto st = std::make_shared<KillStep>();
    const std::string src_kind = source;
    uint32_t rc = SafeWork([memory, st, area, src_kind]() {
      G g{memory};
      st->node = LocalPlayerNode(g, &st->why);
      if (!st->node) return;
      const uint32_t dt = DeathType(g);
      std::map<uint32_t, uint32_t> found;
      FindVitality(g, {st->node}, dt, &found);
      if (!found.count(st->node)) {
        st->why = "no vitality component with the player's node";
        return;
      }
      st->vo = found[st->node];
      st->found = true;
      st->before = ParseVitality(g, st->vo, dt);
      if (st->before.dead || (st->before.has_health && st->before.health <= 0)) {
        st->dead_before = true;
        return;
      }
      if (!st->before.has_death_row) {
        st->why = "the player's vitality has no death row";
        return;
      }
      // the damage source block at area + 0x40
      uint8_t* dst = memory->TranslateVirtual<uint8_t*>(area + 0x40);
      if (src_kind == "self") {
        uint64_t a[1] = {area + 0x80};
        uint64_t r3 = 0;
        uint32_t sh = 0xFFFFFFFFu, base = 0, stride = 0;
        if (!xdr_xcall::CallHere(kFnLocalSimPlayer, a, 1, &r3) || !g.U32(area + 0x80, &sh) || sh == 0xFFFFFFFFu ||
            !g.U32(kSimPlayers + 8, &base) || !g.U32(kSimPlayers + 0xC, &stride)) {
          st->why = "no local sim-player (source self)";
          return;
        }
        const uint32_t el = base + (sh & 0x1FFF) * stride + 0x10;
        if (!g.Readable(el, 0x30)) {
          st->why = "sim-player element unreadable";
          return;
        }
        std::memcpy(dst, g.P(el), 0x30);
      } else {
        // the null source: no attacker (the +8 id all 0xFF); the pointed block is used only when it says so
        std::memset(dst, 0xFF, 0x30);
        uint32_t np = 0;
        if (g.U32(kNullSourcePtr, &np) && g.Readable(np, 0x30)) {
          const uint8_t* s = g.P(np);
          bool no_id = true;
          for (int i = 8; i < 16; ++i) no_id = no_id && s[i] == 0xFF;
          if (no_id) std::memcpy(dst, s, 0x30);
        }
      }
      uint32_t tag = 0;
      if (!StillVitality(g, st->vo, st->node, &tag)) {
        st->why = "the vitality component changed before the call";
        return;
      }
      uint64_t a1[2] = {area, st->vo};
      uint64_t r3 = 0;
      st->called = true;
      st->ran_ctx = xdr_xcall::CallHere(kFnObjectCtx, a1, 2, &r3);
      if (!st->ran_ctx) return;
      uint64_t a2[2] = {area, area + 0x40};
      st->ran_kill = xdr_xcall::CallHere(kFnObjectKill, a2, 2, &r3);
    });
    if (rc != xdr_xcall::kRcOk) return reply(false, RcWhy(rc), fmt::format(",\"attempts\":{}", attempts));
    if (!have_first && st->found) {
      first = st->before;
      have_first = true;
    }
    if (st->dead_before) {
      if (attempts == 1) return reply(false, "already_dead", fmt::format(",\"health_before\":{}", F(st->before.health)));
      return reply(true, "", fmt::format(",\"dead\":true,\"attempts\":{},\"health_before\":{}", attempts - 1, F(first.health)));
    }
    if (!st->why.empty() && !st->called) return reply(false, st->why, fmt::format(",\"attempts\":{}", attempts));
    if (!st->ran_ctx || !st->ran_kill) return reply(false, "call_failed", fmt::format(",\"attempts\":{}", attempts));
    // the death follows from the game's update: read again a few times
    bool dead = false;
    for (int k = 0; k < 6 && !dead; ++k) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      auto d = std::make_shared<bool>(false);
      const uint32_t node = st->node;
      SafeWork([memory, d, node]() {
        G g{memory};
        std::string why;
        const uint32_t n2 = LocalPlayerNode(g, &why);
        if (!n2 || n2 != node) {   // no object any more / a new body: the death went through
          *d = true;
          return;
        }
        std::map<uint32_t, uint32_t> found;
        const uint32_t dt = DeathType(g);
        FindVitality(g, {node}, dt, &found);
        if (!found.count(node)) {
          *d = true;
          return;
        }
        Vit v = ParseVitality(g, found[node], dt);
        *d = v.dead || (v.has_health && v.health <= 0);
      });
      dead = *d;
    }
    if (dead) {
      return reply(true, "", fmt::format(",\"dead\":true,\"attempts\":{},\"health_before\":{},\"shield_before\":{}", attempts,
                                         F(first.health), F(first.has_shield ? first.shield : NAN)));
    }
  }
  return reply(false, "still_alive (protected or respawning?)", fmt::format(",\"dead\":false,\"attempts\":{},\"health_before\":{}",
                                                                            attempts - 1, F(have_first ? first.health : NAN)));
}

// ---- unit_watch ---------------------------------------------------------------------------------------------------------------------
namespace {

struct UnitState {
  uint32_t node = 0, actor = 0, object = 0, vo = 0;
  bool seen = false, dead = false, gone = false;
  double missing_since = -1;   // left the squad's list at this time (its death is decided within kGoneWindowS)
  int alive_before = -1;       // the squad's alive count before it left
  double health = NAN, shield = NAN;
  std::set<int> fired_h, fired_s;   // threshold indices already reported (re-armed when the fraction rises 0.02 above)
};

struct Watch {
  WatchSpec spec;
  double until = 0;
  double next_poll = 0;
  double next_scan = 0;
  std::map<uint32_t, UnitState> units;   // by node
  uint32_t squad_sensor = 0;             // cached sensor object of the squad (re-checked each poll)
  int events = 0;
  int last_alive = -1;                   // the squad's alive count at the last poll
};

std::mutex g_w_mu;
std::map<std::string, Watch> g_watches;
std::atomic<bool> g_watching{false};
constexpr int kMaxEventsPerWatch = 2000;
constexpr double kGoneWindowS = 2.5;   // live nw1: the squad's alive count drops a few polls AFTER the unit leaves the actor list

struct Reading {
  uint32_t node = 0, actor = 0, object = 0, vo = 0, flags = 0;
  bool listed = true;   // in the squad's actor list (or a named node)
  bool vit = false;
  Vit v;
};

struct PollOut {
  bool squad_found = false;
  uint32_t sensor = 0;
  int alive = -1;
  std::vector<Reading> rows;
};

// the squad sensor of a wire key (bundle, type, index): the registry's type-`type` slots, matched by their replication record
uint32_t FindSquad(G& g, uint32_t bundle, int type, int index) {
  uint16_t h = 0;
  if (!g.U16(kRegistryHandle, &h) || h == 0) return 0;
  uint32_t p0 = 0, pstride = 0, reg = 0;
  if (!g.U32(kPools, &p0) || !g.U32(kPools + 8, &pstride)) return 0;
  if (!g.U32(kPools + p0 + uint32_t(h) * pstride + 0x30, &reg) || !reg) return 0;
  if (type < 0 || type >= 64) return 0;
  if (!g.Readable(reg + kRTypeTable + 4 * uint32_t(type), 4)) return 0;
  const int16_t first = int16_t(xe::load_and_swap<uint16_t>(g.P(reg + kRTypeTable + 4 * uint32_t(type))));
  const int16_t count = int16_t(xe::load_and_swap<uint16_t>(g.P(reg + kRTypeTable + 4 * uint32_t(type) + 2)));
  for (int k = 0; k < std::min<int>(count, 512); ++k) {
    uint16_t gi = 0;
    if (!g.U16(reg + kRTypeIndex + 2 * uint32_t(first + k), &gi)) continue;
    const int16_t slot = int16_t(gi);
    if (slot < 0 || slot >= int(kMaxSlots)) continue;
    uint32_t oh = 0, off = 0;
    const uint32_t ent = reg + kRSlots + uint32_t(slot) * kRSlotSize;
    if (!g.U32(ent, &oh) || !g.U32(ent + 4, &off)) continue;
    const uint32_t obj = TagBody(g, oh);
    if (!obj) continue;
    const uint32_t s = obj + off;
    uint32_t rh = 0;
    if (!g.U32(s + kSRecord, &rh)) continue;
    const uint32_t rec = TagBody(g, rh);
    if (!rec || !g.Readable(rec, 0x44)) continue;
    const uint8_t* rr = g.P(rec);
    if (xe::load_and_swap<uint32_t>(rr) == bundle && int(int8_t(rr[4])) == type &&
        int(int16_t(xe::load_and_swap<uint16_t>(rr + 6))) == index) {
      return s;
    }
  }
  return 0;
}

// one poll of a watch at the safe point. known: node -> cached vitality component (updated in place)
// extra: nodes seen before; one that left the squad's list is still read through its cached component (a unit removed right after its
// death: the death is then still reported)
void PollWatch(G& g, const WatchSpec& spec, uint32_t cached_sensor, std::map<uint32_t, uint32_t>* known, bool allow_scan,
               const std::set<uint32_t>& extra, PollOut* out) {
  std::vector<std::pair<uint32_t, std::pair<uint32_t, uint32_t>>> list;  // node -> (actor, object)
  if (spec.by_squad) {
    uint32_t s = cached_sensor;
    if (s) {   // still the same squad? its record reference again
      uint32_t rh = 0;
      const uint32_t rec = g.U32(s + kSRecord, &rh) ? TagBody(g, rh) : 0;
      if (!rec || !g.Readable(rec, 8) || xe::load_and_swap<uint32_t>(g.P(rec)) != spec.bundle ||
          int(int16_t(xe::load_and_swap<uint16_t>(g.P(rec) + 6))) != spec.index) {
        s = 0;
      }
    }
    if (!s) s = FindSquad(g, spec.bundle, spec.type, spec.index);
    if (!s) return;
    out->squad_found = true;
    out->sensor = s;
    int32_t alive = -1, n = 0;
    g.S32(s + kSqSense + 0xC, &alive);
    out->alive = alive;
    uint32_t abase = 0, astride = 0;
    if (!g.S32(s + kSqActorCount, &n) || n < 0 || n > 64 || !g.U32(kActorsBase, &abase) || !g.U32(kActorsStride, &astride)) return;
    for (int i = 0; i < n && list.size() < kMaxUnitsPerWatch; ++i) {
      uint32_t ah = 0, node = 0, oh = 0;
      if (!g.U32(s + kSqActors + 8 * uint32_t(i), &ah) || ah == 0xFFFFFFFFu) continue;
      const uint32_t a = abase + (ah & 0x1FFF) * astride;
      if (!g.U32(a + kActorNode, &node) || !g.U32(a + kActorObject, &oh) || node == 0xFFFFFFFFu || node == 0) continue;
      list.push_back({node, {ah, oh}});
    }
  } else {
    for (uint32_t n : spec.nodes) list.push_back({n, {0, 0}});
  }
  const uint32_t dt = DeathType(g);
  std::set<uint32_t> missing;
  for (auto& e : list) {
    auto it = known->find(e.first);
    uint32_t tag = 0;
    if (it == known->end() || !StillVitality(g, it->second, e.first, &tag)) missing.insert(e.first);
  }
  if (!missing.empty() && allow_scan) {
    std::map<uint32_t, uint32_t> found;
    FindVitality(g, missing, dt, &found);
    for (auto& f : found) (*known)[f.first] = f.second;
  }
  for (auto& e : list) {
    Reading r;
    r.node = e.first;
    r.actor = e.second.first;
    r.object = e.second.second;
    r.flags = NodeFlags(g, r.node);
    auto it = known->find(r.node);
    uint32_t tag = 0;
    if (it != known->end() && StillVitality(g, it->second, r.node, &tag)) {
      r.vo = it->second;
      r.v = ParseVitality(g, r.vo, dt);
      r.vit = r.v.ok;
    }
    out->rows.push_back(r);
  }
  std::set<uint32_t> listed;
  for (auto& e : list) listed.insert(e.first);
  for (uint32_t node : extra) {
    if (listed.count(node)) continue;
    Reading r;
    r.node = node;
    r.listed = false;
    r.flags = NodeFlags(g, node);
    auto it = known->find(node);
    uint32_t tag = 0;
    if (it != known->end() && StillVitality(g, it->second, node, &tag)) {
      r.vo = it->second;
      r.v = ParseVitality(g, r.vo, dt);
      r.vit = r.v.ok;
    }
    out->rows.push_back(r);
  }
}

std::string KeyJson(const WatchSpec& s) {
  if (s.by_squad) return fmt::format("[\"{:08X}\",{},{}]", s.bundle, s.type, s.index);
  return "null";
}

std::string UnitEvent(const Watch& w, const Reading& r, const std::string& kind, double fraction, double crossed, const std::string& dir) {
  return fmt::format(
      "{{\"event\":\"unit_watch\",\"id\":\"{}\",\"squad\":{},\"kind\":\"{}\",\"node\":\"{:08X}\",\"actor\":\"{:08X}\",\"object\":\"{:08X}\","
      "\"fraction\":{},\"crossed\":{},\"dir\":\"{}\",\"health\":{},\"health_max\":{},\"shield\":{},\"local\":{},\"flags\":\"{:08X}\",\"t\":{:.3f}}}\n",
      Esc(w.spec.id), KeyJson(w.spec), kind, r.node, r.actor, r.object, F(fraction), F(crossed), dir, F(r.vit ? r.v.health : NAN),
      r.vit ? fmt::format("{:.1f}", r.v.health_max) : "null", F(r.vit && r.v.has_shield ? r.v.shield : NAN),
      (r.flags & 0x00080000u) ? "true" : "false", r.flags, NowS());
}

// threshold crossings of one fraction. -> events (appended)
void Cross(const Watch& w, const Reading& r, const char* kind, double prev, double cur, std::set<int>* fired, std::vector<std::string>* ev) {
  if (!std::isfinite(cur)) return;
  for (size_t i = 0; i < w.spec.thresholds.size(); ++i) {
    const double t = w.spec.thresholds[i];
    if (fired->count(int(i))) {
      if (cur > t + 0.02) fired->erase(int(i));   // re-armed (a shield that came back)
      continue;
    }
    if (cur <= t && (!std::isfinite(prev) || prev > t)) {
      fired->insert(int(i));
      ev->push_back(UnitEvent(w, r, kind, cur, t, "down"));
    }
  }
}

}  // namespace

std::string NetopsWatch(long long req, const WatchSpec& in) {
  auto bad = [&](const std::string& why) {
    Log(fmt::format("unit_watch req={} id={} refused: {}", req, in.id, why));
    return fmt::format("{{\"reply\":\"unit_watch\",\"req\":{},\"ok\":false,\"id\":\"{}\",\"why\":\"{}\"}}\n", req, Esc(in.id), Esc(why));
  };
  if (in.id.empty() || in.id.size() > 48) return bad("bad_id (1..48 chars)");
  if (!in.by_squad && in.nodes.empty()) return bad("no_target (squad or nodes)");
  if (in.nodes.size() > kMaxUnitsPerWatch) return bad("too_many_nodes (32)");
  if (in.by_squad && (in.type < 0 || in.type >= 64 || in.index < 0 || in.index > 0x7FFF)) return bad("bad_squad_key");
  if (in.thresholds.size() > kMaxThresholds) return bad("too_many_thresholds (8)");
  WatchSpec spec = in;
  for (double t : spec.thresholds) {
    if (!std::isfinite(t) || t < 0 || t > 1) return bad("thresholds are fractions 0..1");
  }
  std::sort(spec.thresholds.begin(), spec.thresholds.end(), std::greater<double>());
  spec.ttl_s = std::isfinite(spec.ttl_s) ? std::min(3600.0, std::max(5.0, spec.ttl_s)) : 600.0;
  spec.poll_ms = std::min(2000, std::max(100, spec.poll_ms));
  Emulator* emu = CurrentEmulator();
  if (!emu || !emu->memory()) return bad("no_emulator");
  {
    std::lock_guard<std::mutex> lock(g_w_mu);
    if (!g_watches.count(spec.id) && g_watches.size() >= kMaxWatches) return bad("too_many_watches (8)");
  }
  // the first read: what this console sees of the target now
  Memory* memory = emu->memory();
  auto out = std::make_shared<PollOut>();
  auto known = std::make_shared<std::map<uint32_t, uint32_t>>();
  uint32_t rc = SafeWork([memory, spec, out, known]() {
    G g{memory};
    PollWatch(g, spec, 0, known.get(), true, {}, out.get());
  });
  if (rc != xdr_xcall::kRcOk) return bad(RcWhy(rc));
  Watch w;
  w.spec = spec;
  w.until = NowS() + spec.ttl_s;
  w.next_poll = NowS() + spec.poll_ms / 1000.0;
  w.next_scan = NowS() + 1.0;
  w.squad_sensor = out->sensor;
  w.last_alive = out->squad_found ? out->alive : -1;
  std::string units;
  int local = 0;
  for (const Reading& r : out->rows) {
    UnitState u;
    u.node = r.node;
    u.actor = r.actor;
    u.object = r.object;
    u.vo = r.vo;
    u.seen = true;
    if (r.vit) {
      u.health = r.v.health;
      u.shield = r.v.has_shield ? r.v.shield : NAN;
      u.dead = r.v.dead || (r.v.has_health && r.v.health <= 0);
      for (size_t i = 0; i < spec.thresholds.size(); ++i) {   // thresholds already passed count as fired
        if (std::isfinite(u.health) && u.health <= spec.thresholds[i]) u.fired_h.insert(int(i));
        if (std::isfinite(u.shield) && u.shield <= spec.thresholds[i]) u.fired_s.insert(int(i));
      }
    }
    if (r.flags & 0x00080000u) ++local;
    w.units[r.node] = u;
    if (units.size() < 3000) {
      units += fmt::format("{}{{\"node\":\"{:08X}\",\"health\":{},\"health_max\":{},\"shield\":{},\"dead\":{},\"local\":{},\"flags\":\"{:08X}\"}}",
                           units.empty() ? "" : ",", r.node, F(r.vit ? r.v.health : NAN), r.vit ? fmt::format("{:.1f}", r.v.health_max) : "null",
                           F(r.vit && r.v.has_shield ? r.v.shield : NAN), u.dead ? "true" : "false",
                           (r.flags & 0x00080000u) ? "true" : "false", r.flags);
    }
  }
  {
    std::lock_guard<std::mutex> lock(g_w_mu);
    g_watches[spec.id] = std::move(w);
    g_watching.store(true);
  }
  Log(fmt::format("unit_watch req={} id={} squad={} nodes={} found={} units={} local={} thresholds={} shield={} ttl_s={:.0f}", req, spec.id,
                  KeyJson(spec), spec.nodes.size(), out->squad_found ? "true" : "false", out->rows.size(), local, spec.thresholds.size(),
                  spec.shield ? "true" : "false", spec.ttl_s));
  return fmt::format("{{\"reply\":\"unit_watch\",\"req\":{},\"ok\":true,\"id\":\"{}\",\"squad\":{},\"squad_found\":{},\"alive\":{},\"units\":[{}],"
                     "\"local\":{},\"poll_ms\":{},\"ttl_s\":{:.0f}}}\n",
                     req, Esc(spec.id), KeyJson(spec), out->squad_found ? "true" : "false", out->alive, units, local, spec.poll_ms, spec.ttl_s);
}

std::string NetopsUnwatch(long long req, const std::string& id) {
  size_t n = 0;
  {
    std::lock_guard<std::mutex> lock(g_w_mu);
    if (id == "*") {
      n = g_watches.size();
      g_watches.clear();
    } else {
      n = g_watches.erase(id);
    }
    g_watching.store(!g_watches.empty());
  }
  Log(fmt::format("unit_unwatch req={} id={} removed={}", req, id, n));
  return fmt::format("{{\"reply\":\"unit_unwatch\",\"req\":{},\"ok\":true,\"id\":\"{}\",\"removed\":{}}}\n", req, Esc(id), n);
}

bool NetopsWatching() { return g_watching.load(std::memory_order_relaxed); }

void NetopsReset() {
  std::lock_guard<std::mutex> lock(g_w_mu);
  if (!g_watches.empty()) Log(fmt::format("link closed: {} watches end", g_watches.size()));
  g_watches.clear();
  g_watching.store(false);
}

void NetopsTick(const std::function<bool(const std::string&)>& send) {
  Emulator* emu = CurrentEmulator();
  if (!emu || !emu->memory()) return;
  Memory* memory = emu->memory();
  const double now = NowS();
  std::vector<std::string> ev;
  // the due watches (copied out: the safe-point work must not hold the lock)
  struct Due {
    std::string id;
    WatchSpec spec;
    uint32_t sensor;
    std::map<uint32_t, uint32_t> known;
    bool scan;
    std::set<uint32_t> extra;   // seen units not yet gone
  };
  std::vector<Due> due;
  {
    std::lock_guard<std::mutex> lock(g_w_mu);
    for (auto it = g_watches.begin(); it != g_watches.end();) {
      Watch& w = it->second;
      if (now >= w.until) {
        ev.push_back(fmt::format("{{\"event\":\"unit_watch\",\"id\":\"{}\",\"squad\":{},\"kind\":\"expired\",\"t\":{:.3f}}}\n", Esc(w.spec.id),
                                 KeyJson(w.spec), now));
        it = g_watches.erase(it);
        continue;
      }
      if (now >= w.next_poll) {
        Due d{it->first, w.spec, w.squad_sensor, {}, now >= w.next_scan, {}};
        for (auto& u : w.units) {
          if (u.second.vo) d.known[u.first] = u.second.vo;
          if (w.spec.by_squad && !u.second.gone) d.extra.insert(u.first);
        }
        due.push_back(std::move(d));
        w.next_poll = now + w.spec.poll_ms / 1000.0;
      }
      ++it;
    }
    g_watching.store(!g_watches.empty());
  }
  if (!due.empty()) {
    auto outs = std::make_shared<std::vector<PollOut>>(due.size());
    auto dues = std::make_shared<std::vector<Due>>(std::move(due));
    uint32_t rc = SafeWork([memory, outs, dues]() {
      G g{memory};
      for (size_t i = 0; i < dues->size(); ++i) {
        PollWatch(g, (*dues)[i].spec, (*dues)[i].sensor, &(*dues)[i].known, (*dues)[i].scan, (*dues)[i].extra, &(*outs)[i]);
      }
    });
    if (rc == xdr_xcall::kRcOk) {
      std::lock_guard<std::mutex> lock(g_w_mu);
      for (size_t i = 0; i < dues->size(); ++i) {
        auto it = g_watches.find((*dues)[i].id);
        if (it == g_watches.end()) continue;
        Watch& w = it->second;
        const PollOut& po = (*outs)[i];
        const size_t ev0 = ev.size();
        bool missing_vit = false;
        if (w.spec.by_squad) w.squad_sensor = po.sensor;
        std::set<uint32_t> listed;
        for (const Reading& r : po.rows) {
          if (r.listed) listed.insert(r.node);
          if (!r.listed && (!r.vit || !w.units.count(r.node))) continue;   // left the list and its component is gone: below
          UnitState& u = w.units[r.node];
          if (!u.seen) {   // a unit that appeared after the arm: its current fractions are the start (thresholds below them count as passed)
            u.seen = true;
            u.node = r.node;
            u.actor = r.actor;
            u.object = r.object;
            if (r.vit) {
              u.health = r.v.health;
              u.shield = r.v.has_shield ? r.v.shield : NAN;
              for (size_t k = 0; k < w.spec.thresholds.size(); ++k) {
                if (std::isfinite(u.health) && u.health <= w.spec.thresholds[k]) u.fired_h.insert(int(k));
                if (std::isfinite(u.shield) && u.shield <= w.spec.thresholds[k]) u.fired_s.insert(int(k));
              }
            }
            ev.push_back(UnitEvent(w, r, "seen", r.vit ? r.v.health : NAN, NAN, ""));
          }
          u.gone = false;
          if (r.listed) u.missing_since = -1;
          if (!r.vit) {
            missing_vit = true;
            if (u.vo && !u.dead) {   // the component is gone: the unit died and was cleaned up, or it moved away
              u.vo = 0;
            }
            continue;
          }
          u.vo = r.vo;
          const double h = r.v.health;
          const double s = r.v.has_shield ? r.v.shield : NAN;
          if (r.v.has_health) Cross(w, r, "health", u.health, h, &u.fired_h, &ev);
          if (w.spec.shield && r.v.has_shield) Cross(w, r, "shield", u.shield, s, &u.fired_s, &ev);
          const bool dead = r.v.dead || (r.v.has_health && h <= 0);
          if (dead && !u.dead) ev.push_back(UnitEvent(w, r, "death", h, NAN, ""));
          u.dead = dead;
          u.health = h;
          u.shield = s;
        }
        if (w.spec.by_squad && po.squad_found) {
          for (auto& u : w.units) {
            if (!listed.count(u.first) && !u.second.gone) {
              Reading r;
              r.node = u.first;
              r.actor = u.second.actor;
              r.object = u.second.object;
              if (u.second.dead) {
                u.second.gone = true;
                ev.push_back(UnitEvent(w, r, "gone", NAN, NAN, ""));
                continue;
              }
              // its component is gone too (the game removed the unit right after it died): a drop of the squad's alive count
              // within kGoneWindowS of its leaving the list is its death; no drop by then = it left alive (despawned / a transfer)
              if (u.second.missing_since < 0) {
                u.second.missing_since = now;
                u.second.alive_before = w.last_alive;
                continue;
              }
              if (u.second.alive_before >= 0 && po.alive >= 0 && po.alive < u.second.alive_before) {
                ev.push_back(UnitEvent(w, r, "death", 0.0, NAN, "inferred"));
                u.second.dead = true;
                u.second.gone = true;
                for (auto& o : w.units) {   // one drop accounts for one unit
                  if (o.first != u.first && o.second.missing_since >= 0 && !o.second.gone) o.second.alive_before -= 1;
                }
                ev.push_back(UnitEvent(w, r, "gone", NAN, NAN, ""));
              } else if (now - u.second.missing_since >= kGoneWindowS) {
                u.second.gone = true;
                ev.push_back(UnitEvent(w, r, "gone_alive", NAN, NAN, ""));
              }
            }
          }
        }
        if (po.squad_found) w.last_alive = po.alive;
        if ((*dues)[i].scan || !missing_vit) w.next_scan = NowS() + 1.0;   // a rescan at most once a second while one is missing
        w.events += int(ev.size() - ev0);
        if (w.events > kMaxEventsPerWatch) {
          ev.push_back(fmt::format("{{\"event\":\"unit_watch\",\"id\":\"{}\",\"kind\":\"ended\",\"why\":\"event cap\"}}\n", Esc(w.spec.id)));
          g_watches.erase(it);
        }
      }
      g_watching.store(!g_watches.empty());
    }
  }
  for (const std::string& line : ev) {
    send(line);
    Log(line.substr(0, std::min<size_t>(line.size() - 1, 400)));
  }
}

}  // namespace xdr_notice
}  // namespace xe
