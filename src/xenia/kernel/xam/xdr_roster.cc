/**
 * XeniaDestiny (PLAN_ROSTER section 3 X): the in-game Roster. See xdr_roster.h.
 */
#include "xenia/kernel/xam/xdr_roster.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/rapidjson/include/rapidjson/document.h"
#include "xenia/base/byte_order.h"
#include "xenia/base/logging.h"
#include "xenia/base/memory.h"
#include "xenia/base/string.h"
#include "xenia/kernel/xam/xdr_mp.h"
#include "xenia/kernel/xam/xdr_net.h"

namespace xe {
namespace kernel {
namespace xam {
namespace xdr {
namespace roster {

namespace {
struct State {
  std::mutex mu;
  bool have = false;            // a roster line arrived
  uint64_t version = 0;         // the last "v" (or a local counter for the file)
  std::vector<Player> players;  // own XUID dropped
  std::function<bool(const std::string&)> sender;
  std::function<void()> presence_changed;
  std::function<void()> invite_accepted;
  std::string file;             // XDR_ROSTER_FILE
  int64_t file_mtime = -1;
  std::atomic<int> logs{0};
};
State* S() {
  static State* s = [] {
    auto* st = new State();
    if (const char* v = std::getenv("XDR_ROSTER_FILE"); v && *v) st->file = v;
    return st;
  }();
  return s;
}

void Log(const std::string& text) {
  int n = S()->logs.fetch_add(1);
  if (n < 50 || n % 500 == 0) XELOGI("XDR: roster {}", text);
}

uint64_t ParseXuid(const std::string& s) {
  if (s.empty() || s.size() > 16) return 0;
  uint64_t v = 0;
  for (char c : s) {
    int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
    if (d < 0) return 0;
    v = (v << 4) | uint64_t(d);
  }
  return v;
}

std::string HexXuid(uint64_t x) { return fmt::format("{:016X}", x); }

std::string JsonEsc(const std::string& s) {
  std::string o;
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') { o += '\\'; o += char(c); }
    else if (c < 0x20) o += fmt::format("\\u{:04x}", unsigned(c));
    else o += char(c);
  }
  return o;
}

// XDR_ROSTER_FILE: re-read when its mtime changes (called from the 0x58020 handler, about every 15 s by the title)
void PollFile() {
  State* st = S();
  if (st->file.empty()) return;
  std::error_code ec;
  auto mt = std::filesystem::last_write_time(st->file, ec);
  if (ec) return;
  int64_t key = int64_t(mt.time_since_epoch().count());
  {
    std::lock_guard<std::mutex> lock(st->mu);
    if (key == st->file_mtime) return;
    st->file_mtime = key;
  }
  std::ifstream f(st->file, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  if (!SetFromJson(ss.str())) Log(fmt::format("file {} ignored (not a roster object)", st->file));
}
}  // namespace

void SetSender(std::function<bool(const std::string& line)> fn) {
  std::lock_guard<std::mutex> lock(S()->mu);
  S()->sender = std::move(fn);
}

void SetPosters(std::function<void()> presence_changed, std::function<void()> invite_accepted) {
  std::lock_guard<std::mutex> lock(S()->mu);
  S()->presence_changed = std::move(presence_changed);
  S()->invite_accepted = std::move(invite_accepted);
}

std::vector<std::string> Caps() { return {"roster", "invite_send", "invite"}; }

bool Enabled() {
  State* st = S();
  if (!st->file.empty()) return true;
  std::lock_guard<std::mutex> lock(st->mu);
  return st->have;
}

std::vector<Player> Snapshot() {
  PollFile();
  std::lock_guard<std::mutex> lock(S()->mu);
  return S()->players;
}

bool SetFromJson(const std::string& json) {
  rapidjson::Document d;
  d.Parse(json.c_str(), json.size());
  if (d.HasParseError() || !d.IsObject() || !d.HasMember("players") || !d["players"].IsArray()) return false;
  const uint64_t self = Config().xuid;
  std::vector<Player> out;
  for (const auto& p : d["players"].GetArray()) {
    if (!p.IsObject() || !p.HasMember("xuid") || !p["xuid"].IsString()) continue;
    Player q;
    q.xuid = ParseXuid(p["xuid"].GetString());
    if (!q.xuid || q.xuid == self) continue;
    if (p.HasMember("gt") && p["gt"].IsString()) q.gamertag = std::string(p["gt"].GetString()).substr(0, 15);
    if (p.HasMember("state") && p["state"].IsNumber()) q.state = uint32_t(p["state"].GetDouble());
    q.state &= ~0xC0000000u;  // the title skips entries with these bits (R1-4)
    if (p.HasMember("xnkid") && p["xnkid"].IsString()) q.xnkid = ParseXuid(p["xnkid"].GetString());
    if (p.HasMember("title") && p["title"].IsNumber()) q.title_id = uint32_t(p["title"].GetDouble());
    if (p.HasMember("rp") && p["rp"].IsString()) q.rich = xe::to_utf16(std::string(p["rp"].GetString())).substr(0, 63);
    out.push_back(std::move(q));
    if (out.size() >= kMaxBuffer / kFriendSize) break;
  }
  uint64_t v = (d.HasMember("v") && d["v"].IsNumber()) ? uint64_t(d["v"].GetDouble()) : 0;
  std::function<void()> post;
  bool changed;
  size_t n = out.size();
  {
    std::lock_guard<std::mutex> lock(S()->mu);
    if (!v) v = S()->version + 1;
    changed = !S()->have || v != S()->version;
    S()->have = true;
    S()->version = v;
    S()->players = std::move(out);
    post = S()->presence_changed;
  }
  if (changed) {
    Log(fmt::format("list v={} players={}", v, n));
    if (post) post();
  }
  return true;
}

void WriteFriend(const Player& p, uint8_t* rec) {
  std::memset(rec, 0, kFriendSize);
  xe::store_and_swap<uint64_t>(rec + 0x00, p.xuid);
  std::memcpy(rec + 0x08, p.gamertag.data(), std::min<size_t>(p.gamertag.size(), 15));
  xe::store_and_swap<uint32_t>(rec + 0x18, p.state);
  xe::store_and_swap<uint64_t>(rec + 0x1C, p.xnkid);   // XNKID: 8 bytes, the hex string's order
  xe::store_and_swap<uint32_t>(rec + 0x24, p.title_id);
  // +0x28 ftUserTime, +0x30 xnkidInvite, +0x38 gameinviteTime: 0
  uint32_t cch = uint32_t(std::min<size_t>(p.rich.size(), 63));
  xe::store_and_swap<uint32_t>(rec + 0x40, cch);
  for (uint32_t i = 0; i < cch; ++i) xe::store_and_swap<uint16_t>(rec + 0x44 + 2 * i, uint16_t(p.rich[i]));
}

bool ParseInviteWire(const uint8_t* wire, uint32_t len, std::vector<uint64_t>* to, std::u16string* text) {
  if (!wire || len < 12) return false;
  uint32_t n = xe::load_and_swap<uint32_t>(wire + 4);
  if (n < 1 || n > 16 || 8 + 8ull * n + 4 > len) return false;
  to->clear();
  for (uint32_t i = 0; i < n; ++i) to->push_back(xe::load_and_swap<uint64_t>(wire + 8 + 8 * i));
  size_t off = 8 + 8 * size_t(n);
  uint32_t cch = xe::load_and_swap<uint32_t>(wire + off);
  off += 4;
  if (cch > 256 || off + 2ull * cch > len) return false;
  text->clear();
  for (uint32_t i = 0; i < cch; ++i) {
    char16_t c = char16_t(xe::load_and_swap<uint16_t>(wire + off + 2 * i));
    if (!c) break;
    text->push_back(c);
  }
  return true;
}

bool ParseFindUsersWire(const uint8_t* wire, uint32_t len, std::vector<uint64_t>* xuids) {
  // XeniaDestiny (NOTES_R3 R3-12): little-endian wire, count at +0x28, users (0x18 each) from +0x2C
  if (!wire || len < 0x2C) return false;
  uint32_t n = xe::load<uint32_t>(wire + 0x28);
  if (n < 1 || n > 100 || 0x2Cull + uint64_t(n) * kFindUserInfoSize > len) return false;
  xuids->clear();
  for (uint32_t i = 0; i < n; ++i) xuids->push_back(xe::load<uint64_t>(wire + 0x2C + kFindUserInfoSize * i));
  return true;
}

std::string GamertagOf(uint64_t xuid) {
  for (const auto& p : Snapshot()) {
    if (p.xuid == xuid) return p.gamertag;
  }
  return std::string();
}

int WriteFindUsersResponse(const std::vector<uint64_t>& xuids, const std::function<std::string(uint64_t)>& name_of,
                           uint32_t results_guest, uint8_t* results, uint32_t cb) {
  std::vector<std::pair<uint64_t, std::string>> found;
  for (uint64_t x : xuids) {
    std::string gt = name_of ? name_of(x) : std::string();
    if (!gt.empty()) found.emplace_back(x, gt.substr(0, 15));
  }
  if (!results || cb < 8 + kFindUserInfoSize * found.size()) return -1;
  std::memset(results, 0, 8 + kFindUserInfoSize * found.size());
  xe::store_and_swap<uint32_t>(results + 0, uint32_t(found.size()));
  xe::store_and_swap<uint32_t>(results + 4, found.empty() ? 0 : results_guest + 8);
  for (size_t i = 0; i < found.size(); ++i) {
    uint8_t* e = results + 8 + kFindUserInfoSize * i;
    xe::store_and_swap<uint64_t>(e, found[i].first);
    std::memcpy(e + 8, found[i].second.data(), found[i].second.size());
  }
  return int(found.size());
}

bool SendInvite(const std::vector<uint64_t>& to, const std::u16string& text) {
  std::string list;
  for (uint64_t x : to) list += (list.empty() ? "\"" : ",\"") + HexXuid(x) + "\"";
  std::string line = "{\"event\":\"invite_send\",\"to\":[" + list + "],\"text\":\"" + JsonEsc(xe::to_utf8(text)) + "\"}\n";
  std::function<bool(const std::string&)> sender;
  {
    std::lock_guard<std::mutex> lock(S()->mu);
    sender = S()->sender;
  }
  bool sent = sender && sender(line);
  if (!sent) {
    if (const char* ob = std::getenv("XDR_INVITE_OUTBOX"); ob && *ob) {
      if (FILE* f = std::fopen(ob, "ab")) {
        sent = std::fwrite(line.data(), 1, line.size(), f) == line.size();
        std::fclose(f);
      }
    }
  }
  Log(fmt::format("invite_send to={} sent={}", to.empty() ? std::string("-") : HexXuid(to[0]), sent));
  return sent;
}

bool HandleNoticeLine(const std::string& type, const std::string& line) {
  if (type == "roster") {
    if (!SetFromJson(line)) Log("roster line ignored (malformed)");
    return true;
  }
  if (type == "invite") {
    rapidjson::Document d;
    d.Parse(line.c_str(), line.size());
    std::string hex = (!d.HasParseError() && d.IsObject() && d.HasMember("xinvite_hex") && d["xinvite_hex"].IsString())
                          ? d["xinvite_hex"].GetString() : "";
    uint8_t bytes[0x54];
    bool ok = hex.size() == 2 * sizeof(bytes);
    for (size_t i = 0; ok && i < sizeof(bytes); ++i) {
      unsigned v = 0;
      ok = std::sscanf(hex.c_str() + 2 * i, "%2x", &v) == 1;
      bytes[i] = uint8_t(v);
    }
    if (!ok) {
      Log(fmt::format("invite line ignored ({} hex characters, want 168)", hex.size()));
      return true;
    }
    mp::OfferInvite(bytes);
    std::function<void()> post;
    {
      std::lock_guard<std::mutex> lock(S()->mu);
      post = S()->invite_accepted;
    }
    Log(fmt::format("invite offered over the notice link (inviter {:016X})", xe::load_and_swap<uint64_t>(bytes + 0)));
    if (post) post();
    return true;
  }
  return false;
}

void SelfTest() {
  int checks = 0;
  std::string fails;
  auto check = [&](bool c, const char* what) {
    ++checks;
    if (!c) fails += std::string(fails.empty() ? "" : "; ") + what;
  };
  // X1: the record layout (PLAN_ROSTER 3 X, run_roster_x360.py)
  Player p;
  p.xuid = 0x0009F10000000005ull;
  p.gamertag = "Alice";
  p.state = 0x13;
  p.xnkid = 0x0011223344556677ull;
  p.rich = u"Tower";
  uint8_t rec[kFriendSize];
  WriteFriend(p, rec);
  check(xe::load_and_swap<uint64_t>(rec) == p.xuid && std::memcmp(rec + 8, "Alice\0", 6) == 0, "xuid + gamertag");
  check(xe::load_and_swap<uint32_t>(rec + 0x18) == 0x13 && rec[0x1C] == 0x00 && rec[0x1D] == 0x11 && rec[0x23] == 0x77, "state + xnkid bytes");
  check(xe::load_and_swap<uint32_t>(rec + 0x24) == kDestinyTitleId && xe::load_and_swap<uint32_t>(rec + 0x40) == 5 &&
            xe::load_and_swap<uint16_t>(rec + 0x44) == 'T' && xe::load_and_swap<uint16_t>(rec + 0x4C) == 'r', "title + rich presence");
  check(100 * kFriendSize == kMaxBuffer, "100 records = the title's buffer cap");
  // the JSON: own XUID dropped, bad state bits cleared, three players
  std::string json = fmt::format(
      "{{\"type\":\"roster\",\"v\":7,\"players\":[{{\"xuid\":\"0009F10000000005\",\"gt\":\"Alice\",\"state\":3}},"
      "{{\"xuid\":\"{:016X}\",\"gt\":\"Me\"}},{{\"xuid\":\"0009F1000000000A\",\"gt\":\"Bob\",\"state\":3221225491,\"rp\":\"Patrol\"}},"
      "{{\"xuid\":\"0009F1000000000B\",\"gt\":\"AVeryLongGamertagHere\"}}]}}",
      Config().xuid ? Config().xuid : 0x0009F100000000FFull);
  bool parsed = SetFromJson(json);
  std::vector<Player> snap;  // read directly: Snapshot() would re-read XDR_ROSTER_FILE over the test list
  {
    std::lock_guard<std::mutex> lock(S()->mu);
    snap = S()->players;
  }
  size_t want = Config().xuid ? 3 : 4;
  check(parsed && snap.size() == want, "players parsed, own xuid dropped");
  bool bob_ok = false, long_ok = false;
  for (const auto& q : snap) {
    if (q.gamertag == "Bob") bob_ok = q.state == 0x13 && q.rich == u"Patrol";
    if (q.xuid == 0x0009F1000000000Bull) long_ok = q.gamertag.size() == 15;
  }
  check(bob_ok, "0xC0000000 state bits cleared, rich presence");
  check(long_ok, "gamertag cut at 15");
  check(!SetFromJson("{\"players\":3}") && !SetFromJson("not json"), "malformed objects refused");
  // X2: the 0x50002 wire (R1-7): user 0, one XUID, "Join me"
  uint8_t wire[64] = {};
  xe::store_and_swap<uint32_t>(wire + 0, 0);
  xe::store_and_swap<uint32_t>(wire + 4, 1);
  xe::store_and_swap<uint64_t>(wire + 8, 0x0009F1000000000Aull);
  const char16_t* msg = u"Join me";
  xe::store_and_swap<uint32_t>(wire + 16, 7);
  for (int i = 0; i < 7; ++i) xe::store_and_swap<uint16_t>(wire + 20 + 2 * i, uint16_t(msg[i]));
  std::vector<uint64_t> to;
  std::u16string text;
  check(ParseInviteWire(wire, 34, &to, &text) && to.size() == 1 && to[0] == 0x0009F1000000000Aull && text == u"Join me", "invite wire parsed");
  xe::store_and_swap<uint32_t>(wire + 4, 17);
  check(!ParseInviteWire(wire, 34, &to, &text), "17 targets refused");
  check(!ParseInviteWire(wire, 10, &to, &text), "short wire refused");
  // X4: the XUserFindUsers wire (R3-12: LE, count at +0x28, 0x18-byte users from +0x2C) and the response layout
  {
    uint8_t fw[0x2C + 2 * kFindUserInfoSize] = {};
    xe::store<uint32_t>(fw + 0x00, 0x429);
    xe::store<uint32_t>(fw + 0x28, 2);
    xe::store<uint64_t>(fw + 0x2C, 0x0009F1000000000Aull);                      // Bob (listed)
    xe::store<uint64_t>(fw + 0x2C + kFindUserInfoSize, 0x0009F100000000EEull);  // not listed
    std::vector<uint64_t> asked;
    bool fparsed = ParseFindUsersWire(fw, sizeof(fw), &asked);
    check(fparsed && asked.size() == 2 && asked[0] == 0x0009F1000000000Aull && asked[1] == 0x0009F100000000EEull,
          "find-users wire parsed");
    auto name_of = [&snap](uint64_t x) {
      for (const auto& q : snap) if (q.xuid == x) return q.gamertag;
      return std::string();
    };
    uint8_t res[8 + 2 * kFindUserInfoSize];
    int got = WriteFindUsersResponse(asked, name_of, 0x40001000, res, sizeof(res));
    check(got == 1 && xe::load_and_swap<uint32_t>(res) == 1 && xe::load_and_swap<uint32_t>(res + 4) == 0x40001008 &&
              xe::load_and_swap<uint64_t>(res + 8) == 0x0009F1000000000Aull && std::memcmp(res + 0x10, "Bob\0", 4) == 0,
          "find-users response: count, pointer, BE xuid, gamertag; unknown XUID left out");
    check(WriteFindUsersResponse(asked, name_of, 0x40001000, res, 8) == -1, "find-users response refused when cb is too small");
    xe::store<uint32_t>(fw + 0x28, 3);
    check(!ParseFindUsersWire(fw, sizeof(fw), &asked), "find-users wire longer than its length refused");
  }
  // the test list must not stay visible to the title: back to "no roster"; XDR_ROSTER_FILE is read again at the next enumerate
  {
    std::lock_guard<std::mutex> lock(S()->mu);
    S()->have = false;
    S()->players.clear();
    S()->version = 0;
    S()->file_mtime = -1;
  }
  XELOGI("XDR: roster selftest {} checks {}{}", checks, fails.empty() ? "PASS" : "FAIL: ", fails);
}

}  // namespace roster
}  // namespace xdr
}  // namespace xam
}  // namespace kernel
}  // namespace xe
