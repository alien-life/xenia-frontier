/**
 * XeniaDestiny: notice client (see xdr_notice.h). One background thread: connect to XDR_NOTICE, say hello
 * with the player's XUID, read JSON lines ("show", "cancel"), reconnect with backoff. It never blocks
 * emulation: the only shared state is the Notice under a mutex, and the overlay is told through on_change.
 */
#include "xenia/xdr_notice.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/logging.h"
#include "xenia/base/platform.h"
#include "xenia/xdr_fireteam.h"  // XeniaDestiny (SA2): the "fireteam" op (promote, state, watch)
#include "xenia/xdr_netops.h"  // XeniaDestiny (NETOPS-1): "kill_player", "unit_watch", "unit_unwatch"
#include "xenia/xdr_notice_player.h"  // XeniaDestiny (PT2-A follow-up): "where" and "teleport" requests; PT5-E1b: "ghost_light"

#if XE_PLATFORM_WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#endif

namespace xe {
namespace xdr_notice {
namespace {

#if XE_PLATFORM_WIN32
using sock_t = SOCKET;
const sock_t kBadSock = INVALID_SOCKET;
void CloseSock(sock_t s) { closesocket(s); }
#else
using sock_t = int;
const sock_t kBadSock = -1;
void CloseSock(sock_t s) { close(s); }
#endif

constexpr int kLogCap = 400;  // "XDR: notice" lines per process, all kinds together
constexpr double kMarkerTtlDefault = 3.0;
constexpr double kMarkerTtlMax = 30.0;
constexpr size_t kMarkerMax = 32;

struct State {
  std::mutex mu;
  Notice notice;
  std::function<void()> on_change;
  std::atomic<uint64_t> player{0};
  std::atomic<bool> stop{false};
  std::thread thread;
  bool running = false;
  std::string host;
  uint16_t port = 0;
  std::atomic<int> log_lines{0};
  // XeniaDestiny (PT5-E1b): the live link (for SendLine), the marker set, the prompt
  sock_t fd = kBadSock;
  std::vector<Marker> markers;
  double markers_until = 0;   // Now() after which the set has expired
  std::string markers_key;    // the ids and labels of the last set (the log line is written when it changes)
  Prompt prompt;
  std::string prompt_key;     // id, enabled and text of the last prompt (the log line is written when it changes)
  // XeniaDestiny (PLAN_ROSTER): the app-wired handler for the kernel's line types and its hello caps
  std::function<bool(const std::string&, const std::string&)> extra_handler;
  std::vector<std::string> extra_caps;
};

State* S() {
  static State* s = new State();  // never destroyed: the thread may outlive static destructors in a crash
  return s;
}

std::chrono::steady_clock::time_point Epoch() {
  static const auto t0 = std::chrono::steady_clock::now();
  return t0;
}

void Log(const std::string& text) {
  if (S()->log_lines.fetch_add(1) < kLogCap) {
    XELOGI("XDR: notice {}", text);
  }
}

bool ParseEnv(std::string* host, uint16_t* port) {
  const char* v = std::getenv("XDR_NOTICE");
  if (!v || !*v) return false;
  std::string s(v);
  size_t colon = s.rfind(':');
  if (colon == std::string::npos || colon == 0 || colon + 1 >= s.size()) return false;
  unsigned long p = std::strtoul(s.c_str() + colon + 1, nullptr, 10);
  if (p == 0 || p > 65535) return false;
  *host = s.substr(0, colon);
  *port = static_cast<uint16_t>(p);
  return true;
}

// XeniaDestiny (PT5-E1b): a full JSON value (the "markers" items and the "ghost_light" boxes are arrays of objects). Depth-limited.
// XeniaDestiny (CHAT-C): the struct is xdr_notice::JsonValue (xdr_notice.h), so the chat handler can parse with it too.
using JVal = ::xe::xdr_notice::JsonValue;

bool ParseString(const std::string& s, size_t* i, std::string* out);
void SkipWs(const std::string& s, size_t* i);

bool JParseValue(const std::string& s, size_t* i, JVal* out, int depth) {
  if (depth > 12) return false;
  SkipWs(s, i);
  if (*i >= s.size()) return false;
  const char c = s[*i];
  if (c == '{' || c == '[') {
    const bool obj = c == '{';
    const char close = obj ? '}' : ']';
    out->kind = obj ? JVal::kObj : JVal::kArr;
    ++*i;
    SkipWs(s, i);
    if (*i < s.size() && s[*i] == close) {
      ++*i;
      return true;
    }
    while (true) {
      SkipWs(s, i);
      std::string key;
      if (obj) {
        if (!ParseString(s, i, &key)) return false;
        SkipWs(s, i);
        if (*i >= s.size() || s[*i] != ':') return false;
        ++*i;
      }
      JVal v;
      if (!JParseValue(s, i, &v, depth + 1)) return false;
      if (obj) out->keys.push_back(key);
      out->vals.push_back(std::move(v));
      SkipWs(s, i);
      if (*i < s.size() && s[*i] == ',') {
        ++*i;
        continue;
      }
      if (*i < s.size() && s[*i] == close) {
        ++*i;
        return true;
      }
      return false;
    }
  }
  if (c == '"') {
    out->kind = JVal::kStr;
    return ParseString(s, i, &out->s);
  }
  if (s.compare(*i, 4, "true") == 0) {
    out->kind = JVal::kBool;
    out->b = true;
    *i += 4;
    return true;
  }
  if (s.compare(*i, 5, "false") == 0) {
    out->kind = JVal::kBool;
    out->b = false;
    *i += 5;
    return true;
  }
  if (s.compare(*i, 4, "null") == 0) {
    out->kind = JVal::kNull;
    *i += 4;
    return true;
  }
  const size_t start = *i;
  while (*i < s.size() && (std::isdigit(static_cast<unsigned char>(s[*i])) || s[*i] == '-' || s[*i] == '+' || s[*i] == '.' ||
                           s[*i] == 'e' || s[*i] == 'E')) {
    ++*i;
  }
  if (*i == start) return false;
  char* end = nullptr;
  const std::string lit = s.substr(start, *i - start);
  out->n = std::strtod(lit.c_str(), &end);
  if (!end || end == lit.c_str()) return false;
  out->kind = JVal::kNum;
  return true;
}

// The whole line as one value; false when it is not JSON.
bool JParse(const std::string& line, JVal* out) {
  size_t i = 0;
  return JParseValue(line, &i, out, 0) && out->kind == JVal::kObj;
}

std::string JStr(const JVal* v) { return (v && v->kind == JVal::kStr) ? v->s : std::string(); }
double JNum(const JVal* v, double dflt) {
  return (v && v->kind == JVal::kNum && std::isfinite(v->n)) ? v->n : dflt;
}
bool JBool(const JVal* v, bool dflt) { return (v && v->kind == JVal::kBool) ? v->b : dflt; }

// Minimal parser for one flat JSON object: {"k": "text" | number | true | false | null, ...}. Nested values are skipped.
struct Value {
  bool is_string = false;
  std::string text;  // the decoded string, or the literal of a number / keyword
};

void SkipWs(const std::string& s, size_t* i) {
  while (*i < s.size() && (s[*i] == ' ' || s[*i] == '\t' || s[*i] == '\r' || s[*i] == '\n')) ++*i;
}

// XeniaDestiny (CHAT-C): four hex digits at s[i..i+3]; false when they are not.
bool Hex4(const std::string& s, size_t i, uint32_t* out) {
  if (i + 4 > s.size()) return false;
  uint32_t v = 0;
  for (size_t k = 0; k < 4; ++k) {
    const char c = s[i + k];
    v <<= 4;
    if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
    else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
    else return false;
  }
  *out = v;
  return true;
}

// XeniaDestiny (CHAT-C): one code point as UTF-8 (U+0000, surrogates and values above U+10FFFF as U+FFFD).
void AppendUtf8(std::string* out, uint32_t cp) {
  if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
  if (cp < 0x80) {
    out->push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

bool ParseString(const std::string& s, size_t* i, std::string* out) {
  if (*i >= s.size() || s[*i] != '"') return false;
  ++*i;
  out->clear();
  while (*i < s.size()) {
    char c = s[(*i)++];
    if (c == '"') return true;
    if (c == '\\' && *i < s.size()) {
      char e = s[(*i)++];
      switch (e) {
        case 'n': out->push_back('\n'); break;
        case 't': out->push_back('\t'); break;
        // XeniaDestiny (CHAT-C, PLAN_CHAT C-5): \uXXXX is decoded to UTF-8 (a surrogate pair to one code point; a lone
        // surrogate to U+FFFD) instead of '?'; \b \f \r are the control characters they name.
        case 'u': {
          uint32_t cp = 0;
          if (!Hex4(s, *i, &cp)) {
            *i += std::min<size_t>(4, s.size() - *i);
            out->push_back('?');
            break;
          }
          *i += 4;
          if (cp >= 0xD800 && cp <= 0xDBFF) {
            uint32_t lo = 0;
            if (*i + 1 < s.size() && s[*i] == '\\' && s[*i + 1] == 'u' && Hex4(s, *i + 2, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
              *i += 6;
            } else {
              cp = 0xFFFD;
            }
          }
          AppendUtf8(out, cp);
        } break;
        case 'b': out->push_back('\b'); break;
        case 'f': out->push_back('\f'); break;
        case 'r': out->push_back('\r'); break;
        default: out->push_back(e); break;
      }
    } else {
      out->push_back(c);
    }
  }
  return false;
}

bool ParseFlat(const std::string& s, std::map<std::string, Value>* out) {
  size_t i = 0;
  SkipWs(s, &i);
  if (i >= s.size() || s[i] != '{') return false;
  ++i;
  while (true) {
    SkipWs(s, &i);
    if (i < s.size() && s[i] == '}') return true;
    std::string key;
    if (!ParseString(s, &i, &key)) return false;
    SkipWs(s, &i);
    if (i >= s.size() || s[i] != ':') return false;
    ++i;
    SkipWs(s, &i);
    Value v;
    if (i < s.size() && s[i] == '"') {
      v.is_string = true;
      if (!ParseString(s, &i, &v.text)) return false;
    } else if (i < s.size() && (s[i] == '{' || s[i] == '[')) {
      int depth = 0;  // skip a nested value
      bool in_str = false;
      for (; i < s.size(); ++i) {
        char c = s[i];
        if (in_str) {
          if (c == '\\') ++i;
          else if (c == '"') in_str = false;
          continue;
        }
        if (c == '"') in_str = true;
        else if (c == '{' || c == '[') ++depth;
        else if (c == '}' || c == ']') {
          if (--depth == 0) { ++i; break; }
        }
      }
    } else {
      size_t start = i;
      while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ' ' && s[i] != '\t' && s[i] != '\r') ++i;
      v.text = s.substr(start, i - start);
    }
    (*out)[key] = v;
    SkipWs(s, &i);
    if (i < s.size() && s[i] == ',') { ++i; continue; }
    if (i < s.size() && s[i] == '}') return true;
    return false;
  }
}

std::string Str(const std::map<std::string, Value>& m, const char* k) {
  auto it = m.find(k);
  return it == m.end() ? std::string() : it->second.text;
}

double Num(const std::map<std::string, Value>& m, const char* k, double dflt) {
  auto it = m.find(k);
  if (it == m.end() || it->second.is_string || it->second.text.empty()) return dflt;
  char* end = nullptr;
  double d = std::strtod(it->second.text.c_str(), &end);
  return (end && end != it->second.text.c_str()) ? d : dflt;
}

void NotifyChange() {
  std::function<void()> fn;
  {
    std::lock_guard<std::mutex> lock(S()->mu);
    fn = S()->on_change;
  }
  if (fn) fn();
}

bool SendAll(sock_t fd, const std::string& data);

std::string Esc(const std::string& s) {
  std::string out;
  for (char c : s) out.push_back(c == '"' || c == '\\' ? '\'' : (c == '\n' || c == '\r' ? ' ' : c));
  return out;
}

// XeniaDestiny (PT5-F): what the "where" log has already said (see HandlePlayerRequest). Client thread only.
struct WhereLogState {
  bool have_ok = false;
  double x = 0, y = 0, z = 0;
  std::string check;
  long long ok_n = 0;
  long long fail_n = 0;
  std::string fail_why;
};

// XeniaDestiny (PT2-A follow-up): the server's "where" (the local player's position) and "teleport" (the local player to x, y, z),
// each answered with one "reply" line. Runs on the client thread; the game-side work is at the xcall safe point (xdr_notice_player.cc).
void HandlePlayerRequest(sock_t fd, const std::string& type, const std::map<std::string, Value>& m) {
  const long long req = static_cast<long long>(Num(m, "req", -1));
  if (type == "where") {
    WhereResult r = Where();
    std::string line;
    // XeniaDestiny (PT5-F): the server polls "where" every 0.4 s, so the log says what changed, not every reply: the first reply, a
    // change of the failure text or of the camera check, a move of more than 1 m, and every 50th success / 20th failure.
    static WhereLogState wl;
    if (r.ok) {
      line = fmt::format("{{\"reply\":\"where\",\"req\":{},\"ok\":true,\"x\":{:.3f},\"y\":{:.3f},\"z\":{:.3f},\"datum\":\"0x{:08X}\",\"controller\":{},\"check\":\"{}\"}}\n",
                         req, r.pos.x, r.pos.y, r.pos.z, r.datum, r.controller, r.check);
      const bool moved = !wl.have_ok || std::hypot(r.pos.x - wl.x, r.pos.y - wl.y) > 1.0 || std::fabs(r.pos.z - wl.z) > 1.0;
      ++wl.ok_n;
      wl.fail_n = 0;
      wl.fail_why.clear();
      if (moved || r.check != wl.check || wl.ok_n % 50 == 0) {
        Log(fmt::format("where req={} ok=true pos=({:.2f},{:.2f},{:.2f}) datum=0x{:08X} check={} n={}", req, r.pos.x, r.pos.y, r.pos.z, r.datum,
                        r.check, wl.ok_n));
      }
      wl.have_ok = true;
      wl.x = r.pos.x;
      wl.y = r.pos.y;
      wl.z = r.pos.z;
      wl.check = r.check;
    } else {
      line = fmt::format("{{\"reply\":\"where\",\"req\":{},\"ok\":false,\"why\":\"{}\"}}\n", req, Esc(r.why));
      ++wl.fail_n;
      if (r.why != wl.fail_why || wl.fail_n % 20 == 1) {
        Log(fmt::format("where req={} ok=false why={} (failures in a row: {})", req, r.why, wl.fail_n));
      }
      wl.fail_why = r.why;
    }
    SendAll(fd, line);
    return;
  }
  Vec3 t;
  t.x = Num(m, "x", NAN);
  t.y = Num(m, "y", NAN);
  t.z = Num(m, "z", NAN);
  // the server may ask for a shorter limit, never a longer one than xops tp's 500 m
  TeleportResult r = Teleport(t, std::min(500.0, Num(m, "max_m", 500.0)));
  auto vec = [](const Vec3& v) { return fmt::format("[{:.3f},{:.3f},{:.3f}]", v.x, v.y, v.z); };
  std::string line = fmt::format("{{\"reply\":\"teleport\",\"req\":{},\"ok\":{},\"why\":\"{}\",\"before\":{},\"after\":{},\"distance\":{:.3f},\"tries\":{},\"rc\":{}}}\n",
                                 req, r.ok ? "true" : "false", Esc(r.why), vec(r.before), vec(r.after), r.distance, r.tries, r.rc);
  Log(fmt::format("teleport req={} ok={} target=({:.2f},{:.2f},{:.2f}) before={} after={} distance={:.2f} tries={} why={}", req,
                  r.ok ? "true" : "false", t.x, t.y, t.z, vec(r.before), vec(r.after), r.distance, r.tries, r.why));
  SendAll(fd, line);
}

// XeniaDestiny (PT5-E1b): "markers": the set replaces the last one; each marker's pos is [x, y, z] (world). Expires after ttl_s.
void HandleMarkers(const JVal& root) {
  const JVal* items = root.Get("items");
  double ttl = JNum(root.Get("ttl_s"), kMarkerTtlDefault);
  if (!(ttl > 0)) ttl = kMarkerTtlDefault;
  ttl = std::min(ttl, kMarkerTtlMax);
  std::vector<Marker> out;
  if (items && items->kind == JVal::kArr) {
    for (const JVal& it : items->vals) {
      if (it.kind != JVal::kObj || out.size() >= kMarkerMax) continue;
      Marker mk;
      mk.id = JStr(it.Get("id"));
      mk.label = JStr(it.Get("label"));
      mk.sub = JStr(it.Get("sub"));
      mk.kind = JStr(it.Get("kind"));
      const JVal* pos = it.Get("pos");
      if (!pos || pos->kind != JVal::kArr || pos->vals.size() < 3) continue;
      bool finite = true;
      for (int k = 0; k < 3; ++k) {
        mk.pos[k] = JNum(&pos->vals[k], NAN);
        finite = finite && std::isfinite(mk.pos[k]);
      }
      if (finite) out.push_back(mk);
    }
  }
  std::string key;
  for (const Marker& mk : out) key += mk.id + "|" + mk.label + ";";
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(S()->mu);
    S()->markers = out;
    S()->markers_until = Now() + ttl;
    changed = key != S()->markers_key;
    S()->markers_key = key;
  }
  if (changed) {
    std::string names;
    for (const Marker& mk : out) names += fmt::format(" [{} {} @{:.1f},{:.1f},{:.1f}]", mk.id, mk.label, mk.pos[0], mk.pos[1], mk.pos[2]);
    Log(fmt::format("markers n={} ttl_s={:.1f}{}", out.size(), ttl, names));
  }
  NotifyChange();
}

// XeniaDestiny (PT5-E1b): "prompt": shows (or replaces) the prompt; "enabled": false draws it greyed and takes no hold.
void HandlePrompt(const JVal& root) {
  Prompt p;
  p.visible = true;
  p.id = JStr(root.Get("id"));
  p.text = JStr(root.Get("text"));
  p.sub = JStr(root.Get("sub"));
  p.enabled = JBool(root.Get("enabled"), true);
  p.hold_ms = std::min(10000.0, std::max(100.0, JNum(root.Get("hold_ms"), 1000.0)));
  const double ttl = JNum(root.Get("ttl_s"), 0.0);
  p.shown_at = Now();
  p.expires_at = ttl > 0 ? p.shown_at + ttl : 0;
  const std::string key = fmt::format("{}|{}|{}", p.id, p.enabled ? 1 : 0, p.text);
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(S()->mu);
    p.serial = S()->prompt.serial + 1;
    S()->prompt = p;
    changed = key != S()->prompt_key;
    S()->prompt_key = key;
  }
  if (changed) {
    Log(fmt::format("prompt id={} enabled={} hold_ms={:.0f} ttl_s={:.1f} text=\"{}\" sub=\"{}\"", p.id, p.enabled ? "true" : "false",
                    p.hold_ms, ttl, Esc(p.text), Esc(p.sub)));
  }
  NotifyChange();
}

void HandlePromptClear() {
  bool was = false;
  {
    std::lock_guard<std::mutex> lock(S()->mu);
    was = S()->prompt.visible;
    S()->prompt.visible = false;
    S()->prompt.serial += 1;
    S()->prompt_key.clear();
  }
  if (was) Log("prompt_clear");
  NotifyChange();
}

// XeniaDestiny (PT5-E1b): "ghost_light" request: the box table at the xcall safe point (xdr_notice_player.cc). The reply is one line.
void HandleGhostRequest(sock_t fd, const JVal& root) {
  const long long req = static_cast<long long>(JNum(root.Get("req"), -1));
  std::vector<std::array<double, 6>> boxes;
  std::string bad;
  const JVal* list = root.Get("boxes");
  if (!list || list->kind != JVal::kArr) {
    bad = "boxes must be a list";
  } else if (list->vals.size() > kGhostLightMaxBoxes) {
    bad = fmt::format("{} boxes: the table holds {}", list->vals.size(), kGhostLightMaxBoxes);
  } else {
    for (const JVal& b : list->vals) {
      if (b.kind != JVal::kArr || b.vals.size() != 6) {
        bad = "a box needs six numbers";
        break;
      }
      std::array<double, 6> bx{};
      for (int k = 0; k < 6; ++k) bx[k] = JNum(&b.vals[k], NAN);
      boxes.push_back(bx);
    }
  }
  const uint32_t addr = static_cast<uint32_t>(JNum(root.Get("addr"), static_cast<double>(kGhostLightTab)));
  GhostResult r;
  if (bad.empty()) {
    r = SetGhostBoxes(boxes, addr);
  } else {
    r.why = bad;
  }
  std::string line;
  if (r.ok) {
    line = fmt::format("{{\"reply\":\"ghost_light\",\"req\":{},\"ok\":true,\"count\":{},\"verified\":{}}}\n", req, r.count,
                       r.verified ? "true" : "false");
    Log(fmt::format("ghost_light req={} ok=true count={} verified={}", req, r.count, r.verified ? "true" : "false"));
  } else {
    line = fmt::format("{{\"reply\":\"ghost_light\",\"req\":{},\"ok\":false,\"why\":\"{}\"}}\n", req, Esc(r.why));
    Log(fmt::format("ghost_light req={} ok=false why={}", req, r.why));
  }
  SendAll(fd, line);
}

// XeniaDestiny (NETOPS-1): the typed combat ops (xdr_netops.cc). One reply line each; the watch's events follow from NetopsTick.
void HandleNetops(sock_t fd, const std::string& type, const std::string& line) {
  JVal root;
  if (!JParse(line, &root)) {
    Log(fmt::format("bad {} line ignored ({} bytes)", type, line.size()));
    return;
  }
  const long long req = static_cast<long long>(JNum(root.Get("req"), -1));
  std::string reply;
  // XeniaDestiny (NETOPS-2): the target of a unit op (a squad by its wire key, or node handles)
  auto target = [&root](bool* by_squad, uint32_t* bundle, int* typ, int* index, std::vector<uint32_t>* nodes) {
    const JVal* sq = root.Get("squad");
    if (sq && sq->kind == JVal::kArr && sq->vals.size() == 3 && sq->vals[0].kind == JVal::kStr) {
      *by_squad = true;
      *bundle = static_cast<uint32_t>(std::strtoul(sq->vals[0].s.c_str(), nullptr, 16));
      *typ = static_cast<int>(JNum(&sq->vals[1], -1));
      *index = static_cast<int>(JNum(&sq->vals[2], -1));
    }
    const JVal* nl = root.Get("nodes");
    if (nl && nl->kind == JVal::kArr) {
      for (const JVal& n : nl->vals) {
        if (n.kind == JVal::kStr) nodes->push_back(static_cast<uint32_t>(std::strtoul(n.s.c_str(), nullptr, 16)));
        if (nodes->size() > 64) break;
      }
    }
  };
  if (type == "kill_player") {
    reply = NetopsKillPlayer(req, JStr(root.Get("source")));
  } else if (type == "unit_set") {
    UnitSetSpec u;
    target(&u.by_squad, &u.bundle, &u.type, &u.index, &u.nodes);
    const JVal* im = root.Get("immune");
    if (im) u.immune = JBool(im, false) ? 1 : 0;
    const JVal* ex = root.Get("except");
    if (ex && ex->kind == JVal::kArr) {
      for (const JVal& t : ex->vals) {
        u.except_types.push_back(static_cast<int>(JNum(&t, -1)));
        if (u.except_types.size() > 16) break;
      }
    }
    const JVal* kd = root.Get("kinds");
    if (kd && kd->kind == JVal::kArr) {
      for (const JVal& t : kd->vals) {
        u.kinds.push_back(static_cast<int>(JNum(&t, -1)));
        if (u.kinds.size() > 16) break;
      }
    }
    u.health_scale = root.Get("health_scale") ? JNum(root.Get("health_scale"), NAN) : NAN;
    u.health = root.Get("health") ? JNum(root.Get("health"), NAN) : NAN;
    u.shield = root.Get("shield") ? JNum(root.Get("shield"), NAN) : NAN;
    u.stagger = JBool(root.Get("stagger"), false);
    const std::string sr = JStr(root.Get("stagger_row"));
    if (!sr.empty()) u.stagger_row = static_cast<uint32_t>(std::strtoul(sr.c_str(), nullptr, 16));
    u.restore = JBool(root.Get("restore"), false);
    reply = NetopsUnitSet(req, u);
  } else if (type == "unit_unwatch") {
    reply = NetopsUnwatch(req, JStr(root.Get("id")));
  } else {
    WatchSpec w;
    w.id = JStr(root.Get("id"));
    target(&w.by_squad, &w.bundle, &w.type, &w.index, &w.nodes);
    const JVal* th = root.Get("thresholds");
    if (th && th->kind == JVal::kArr) {
      for (const JVal& t : th->vals) w.thresholds.push_back(JNum(&t, NAN));
    }
    w.shield = JBool(root.Get("shield"), false);
    w.ttl_s = JNum(root.Get("ttl_s"), 600.0);
    w.poll_ms = static_cast<int>(JNum(root.Get("poll_ms"), 200.0));
    w.hits = JBool(root.Get("hits"), false);            // XeniaDestiny (NETOPS-2)
    w.hits_only = JBool(root.Get("hits_only"), false);
    if (w.hits_only) w.hits = true;
    reply = NetopsWatch(req, w);
  }
  SendAll(fd, reply);
}

void ApplyLine(sock_t fd, const std::string& line) {
  std::map<std::string, Value> m;
  if (!ParseFlat(line, &m)) {
    Log(fmt::format("bad line ignored ({} bytes)", line.size()));
    return;
  }
  std::string type = Str(m, "type");
  if (type == "where" || type == "teleport") {
    HandlePlayerRequest(fd, type, m);
    return;
  }
  if (type == "kill_player" || type == "unit_watch" || type == "unit_unwatch" || type == "unit_set") {  // XeniaDestiny (NETOPS-2): + unit_set
    HandleNetops(fd, type, line);
    return;
  }
  if (type == "fireteam") {
    // XeniaDestiny (SA2): the admin layer's fireteam op; one reply line (the work is at the xcall safe point, xdr_fireteam.cc)
    const std::string on = Str(m, "on");
    std::string reply = FireteamRequest(Str(m, "op"), Str(m, "xuid"), static_cast<long long>(Num(m, "req", -1)), on != "false" && on != "0");
    const bool sent = SendAll(fd, reply);
    Log(fmt::format("fireteam reply sent={} {}", sent ? "true" : "false", reply.substr(0, reply.size() - 1)));  // capped (kLogCap)
    return;
  }
  if (type == "markers" || type == "prompt" || type == "prompt_clear" || type == "ghost_light") {
    // PT5-E1b: the messages with nested values (arrays of objects); one full parse
    JVal root;
    if (!JParse(line, &root)) {
      Log(fmt::format("bad {} line ignored ({} bytes)", type, line.size()));
      return;
    }
    if (type == "markers") HandleMarkers(root);
    else if (type == "prompt") HandlePrompt(root);
    else if (type == "prompt_clear") HandlePromptClear();
    else HandleGhostRequest(fd, root);
    return;
  }
  if (type == "show") {
    Notice n;
    n.visible = true;
    n.id = Str(m, "id");
    n.title = Str(m, "title");
    n.sub = Str(m, "sub");
    n.style = Str(m, "style");
    n.countdown_s = Num(m, "countdown_s", -1);
    n.ttl_s = Num(m, "ttl_s", 0);
    n.shown_at = Now();
    {
      std::lock_guard<std::mutex> lock(S()->mu);
      n.serial = S()->notice.serial + 1;
      S()->notice = n;
    }
    Log(fmt::format("show id={} title=\"{}\" sub=\"{}\" countdown_s={:.1f} ttl_s={:.1f} style={}", n.id, n.title, n.sub,
                    n.countdown_s, n.ttl_s, n.style));
    NotifyChange();
    return;
  }
  if (type == "cancel") {
    std::string id = Str(m, "id");
    bool applied = false;
    {
      std::lock_guard<std::mutex> lock(S()->mu);
      Notice& cur = S()->notice;
      if (cur.visible && cur.cancelled_at < 0 && (id.empty() || id == cur.id)) {
        cur.cancelled_at = Now();
        cur.serial += 1;
        applied = true;
      }
    }
    Log(fmt::format("cancel id={} {}", id, applied ? "applied" : "ignored (nothing of that id is shown)"));
    if (applied) NotifyChange();
    return;
  }
  // PLAN_ROSTER: the kernel's roster takes "roster" / "invite"; "hello" acknowledgements and unknown types are ignored
  std::function<bool(const std::string&, const std::string&)> extra;
  {
    std::lock_guard<std::mutex> lock(S()->mu);
    extra = S()->extra_handler;
  }
  if (extra && !type.empty()) extra(type, line);
}

// Connects to host:port (IPv4 / name). Returns kBadSock on failure.
sock_t Connect(const std::string& host, uint16_t port) {
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  std::string service = std::to_string(port);
  if (getaddrinfo(host.c_str(), service.c_str(), &hints, &res) != 0 || !res) return kBadSock;
  sock_t fd = kBadSock;
  for (addrinfo* ai = res; ai; ai = ai->ai_next) {
    fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd == kBadSock) continue;
    if (connect(fd, ai->ai_addr, static_cast<int>(ai->ai_addrlen)) == 0) break;
    CloseSock(fd);
    fd = kBadSock;
  }
  freeaddrinfo(res);
  if (fd != kBadSock) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
  }
  return fd;
}

bool SendAll(sock_t fd, const std::string& data) {
  // XeniaDestiny (PT5-E): the UI thread (prompt_done) and the client thread (replies) both send; one line at a time.
  static std::mutex send_mu;
  std::lock_guard<std::mutex> send_lock(send_mu);
  size_t off = 0;
  while (off < data.size()) {
#if defined(MSG_NOSIGNAL)
    const int flags = MSG_NOSIGNAL;  // a closed peer is an error return, not SIGPIPE
#else
    const int flags = 0;
#endif
    auto n = send(fd, data.data() + off, static_cast<int>(data.size() - off), flags);
    if (n <= 0) return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

// Reads lines until the connection ends or Stop() is called.
void ReadLoop(sock_t fd) {
  std::string buf;
  char chunk[4096];
  while (!S()->stop.load()) {
#if XE_PLATFORM_WIN32
    WSAPOLLFD p{};
    p.fd = fd;
    p.events = POLLRDNORM;
    int r = WSAPoll(&p, 1, NetopsWatching() ? 100 : 200);
#else
    pollfd p{};
    p.fd = fd;
    p.events = POLLIN;
    int r = poll(&p, 1, NetopsWatching() ? 100 : 200);  // XeniaDestiny (NETOPS-1): a finer tick while a unit watch is armed
#endif
    if (r < 0) {
#if !XE_PLATFORM_WIN32
      if (errno == EINTR) continue;
#endif
      return;
    }
    // XeniaDestiny (SA2): only after the server asked for fireteam events (one relaxed load otherwise)
    if (FireteamWatching()) FireteamTick([fd](const std::string& l) { return SendAll(fd, l); });
    // XeniaDestiny (NETOPS-1): the unit watches' polls (one relaxed load when none is armed)
    if (NetopsWatching()) NetopsTick([fd](const std::string& l) { return SendAll(fd, l); });
    if (r == 0) continue;
    auto n = recv(fd, chunk, sizeof(chunk), 0);
    if (n <= 0) return;
    buf.append(chunk, static_cast<size_t>(n));
    size_t nl;
    while ((nl = buf.find('\n')) != std::string::npos) {
      std::string line = buf.substr(0, nl);
      buf.erase(0, nl + 1);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (!line.empty()) ApplyLine(fd, line);
    }
    if (buf.size() > 65536) buf.clear();
  }
}

void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

void ClientLoop() {
  double backoff = 0.5;
  bool failed_before = false;
  while (!S()->stop.load()) {
    uint64_t player = S()->player.load();
    if (player == 0) {
      SleepMs(200);
      continue;
    }
    sock_t fd = Connect(S()->host, S()->port);
    if (fd == kBadSock) {
      if (!failed_before) Log(fmt::format("connect {}:{} failed, retrying (backoff up to 5 s)", S()->host, S()->port));
      failed_before = true;
      for (int ms = 0; ms < static_cast<int>(backoff * 1000) && !S()->stop.load(); ms += 100) SleepMs(100);
      backoff = std::min(backoff * 2.0, 5.0);
      continue;
    }
    if (failed_before) Log(fmt::format("connect {}:{} reached again", S()->host, S()->port));
    failed_before = false;
    backoff = 0.5;
    std::string extra_caps;
    {
      std::lock_guard<std::mutex> lock(S()->mu);
      for (const auto& c : S()->extra_caps) extra_caps += ",\"" + c + "\"";
    }
    std::string hello = fmt::format(
        "{{\"hello\":{{\"player\":\"{:016X}\",\"app\":\"xenia\",\"v\":2,\"caps\":[\"markers\",\"prompt\",\"ghost_light\",\"fireteam\",{}{}]}}}}\n", player,
        kNetopsCaps, extra_caps);  // XeniaDestiny (NETOPS-1): + kill_player, unit_watch (NETOPS-2: + unit_set, unit_hits)
    if (SendAll(fd, hello)) {
      Log(fmt::format("connected to {}:{}, hello player={:016X}", S()->host, S()->port, player));
      {
        std::lock_guard<std::mutex> lock(S()->mu);
        S()->fd = fd;  // PT5-E1b: SendLine's socket while the link is up
      }
      ReadLoop(fd);
    }
    {
      std::lock_guard<std::mutex> lock(S()->mu);
      S()->fd = kBadSock;
    }
    CloseSock(fd);
    // A notice the server sent over a link that is gone is not shown any more.
    bool was_visible = false;
    bool had_prompt = false;
    {
      std::lock_guard<std::mutex> lock(S()->mu);
      was_visible = S()->notice.visible;
      if (was_visible) {
        S()->notice.visible = false;
        S()->notice.serial += 1;
      }
      // PT5-E1b: the markers and the prompt come from the server over this link too
      had_prompt = S()->prompt.visible;
      S()->prompt.visible = false;
      S()->prompt.serial += 1;
      S()->markers.clear();
      S()->markers_until = 0;
    }
    FireteamReset();  // XeniaDestiny (SA2): fireteam events stop with the link
    NetopsReset();    // XeniaDestiny (NETOPS-1): unit watches end with the link (the server re-arms them on the next hello)
    if (!S()->stop.load()) Log("link closed");
    if (was_visible || had_prompt) NotifyChange();
  }
}

}  // namespace

bool Enabled() {
  static const bool enabled = [] {
    std::string host;
    uint16_t port = 0;
    bool ok = ParseEnv(&host, &port);
    if (!ok && std::getenv("XDR_NOTICE") && *std::getenv("XDR_NOTICE")) {
      XELOGE("XDR: notice XDR_NOTICE '{}' is not host:port; the notice overlay is off", std::getenv("XDR_NOTICE"));
    }
    return ok;
  }();
  return enabled;
}

double Now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - Epoch()).count();
}

void Start() {
  if (!Enabled()) return;
  State* s = S();
  std::lock_guard<std::mutex> lock(s->mu);
  if (s->running) return;
  ParseEnv(&s->host, &s->port);
#if XE_PLATFORM_WIN32
  static bool wsa_started = [] {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  if (!wsa_started) return;
#endif
  Epoch();
  s->stop = false;
  s->running = true;
  s->thread = std::thread(ClientLoop);
  Log(fmt::format("client started for {}:{} (waits for the player id)", s->host, s->port));
}

void Stop() {
  State* s = S();
  {
    std::lock_guard<std::mutex> lock(s->mu);
    if (!s->running) return;
    s->running = false;
  }
  s->stop = true;
  if (s->thread.joinable()) s->thread.join();
  std::lock_guard<std::mutex> lock(s->mu);
  s->on_change = nullptr;
}

void SetPlayer(uint64_t xuid) { S()->player.store(xuid); }

void SetExtraHandler(std::function<bool(const std::string& type, const std::string& line)> fn, std::vector<std::string> caps) {
  std::lock_guard<std::mutex> lock(S()->mu);
  S()->extra_handler = std::move(fn);
  S()->extra_caps = std::move(caps);
}

void SetOnChange(std::function<void()> fn) {
  std::lock_guard<std::mutex> lock(S()->mu);
  S()->on_change = std::move(fn);
}

bool Snapshot(Notice* out) {
  std::lock_guard<std::mutex> lock(S()->mu);
  if (!S()->notice.visible) return false;
  *out = S()->notice;
  return true;
}

bool SnapshotMarkers(std::vector<Marker>* out) {
  std::lock_guard<std::mutex> lock(S()->mu);
  out->clear();
  if (S()->markers.empty() || Now() >= S()->markers_until) return false;
  *out = S()->markers;
  return true;
}

bool SnapshotPrompt(Prompt* out) {
  std::lock_guard<std::mutex> lock(S()->mu);
  const Prompt& p = S()->prompt;
  if (!p.visible) return false;
  if (p.expires_at > 0 && Now() >= p.expires_at) return false;
  *out = p;
  return true;
}

bool SendLine(const std::string& line) {
  std::lock_guard<std::mutex> lock(S()->mu);
  if (S()->fd == kBadSock) return false;
  return SendAll(S()->fd, line);
}

// XeniaDestiny (CHAT-C)
bool ParseJson(const std::string& line, JsonValue* out) { return JParse(line, out); }

bool LinkUp() {
  std::lock_guard<std::mutex> lock(S()->mu);
  return S()->fd != kBadSock;
}

}  // namespace xdr_notice
}  // namespace xe
