/**
 * XeniaDestiny: notice client (see xdr_notice.h). One background thread: connect to XDR_NOTICE, say hello
 * with the player's XUID, read JSON lines ("show", "cancel"), reconnect with backoff. It never blocks
 * emulation: the only shared state is the Notice under a mutex, and the overlay is told through on_change.
 */
#include "xenia/xdr_notice.h"

#include <algorithm>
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
#include "xenia/xdr_notice_player.h"  // XeniaDestiny (PT2-A follow-up): "where" and "teleport" requests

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

// Minimal parser for one flat JSON object: {"k": "text" | number | true | false | null, ...}. Nested values are skipped.
struct Value {
  bool is_string = false;
  std::string text;  // the decoded string, or the literal of a number / keyword
};

void SkipWs(const std::string& s, size_t* i) {
  while (*i < s.size() && (s[*i] == ' ' || s[*i] == '\t' || s[*i] == '\r' || s[*i] == '\n')) ++*i;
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
        case 'u': *i += std::min<size_t>(4, s.size() - *i); out->push_back('?'); break;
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

// XeniaDestiny (PT2-A follow-up): the server's "where" (the local player's position) and "teleport" (the local player to x, y, z),
// each answered with one "reply" line. Runs on the client thread; the game-side work is at the xcall safe point (xdr_notice_player.cc).
void HandlePlayerRequest(sock_t fd, const std::string& type, const std::map<std::string, Value>& m) {
  const long long req = static_cast<long long>(Num(m, "req", -1));
  if (type == "where") {
    WhereResult r = Where();
    std::string line;
    if (r.ok) {
      line = fmt::format("{{\"reply\":\"where\",\"req\":{},\"ok\":true,\"x\":{:.3f},\"y\":{:.3f},\"z\":{:.3f},\"datum\":\"0x{:08X}\",\"controller\":{}}}\n",
                         req, r.pos.x, r.pos.y, r.pos.z, r.datum, r.controller);
      Log(fmt::format("where req={} ok=true pos=({:.2f},{:.2f},{:.2f}) datum=0x{:08X}", req, r.pos.x, r.pos.y, r.pos.z, r.datum));
    } else {
      line = fmt::format("{{\"reply\":\"where\",\"req\":{},\"ok\":false,\"why\":\"{}\"}}\n", req, Esc(r.why));
      Log(fmt::format("where req={} ok=false why={}", req, r.why));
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
  // "hello" acknowledgements and unknown types are ignored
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
    int r = WSAPoll(&p, 1, 200);
#else
    pollfd p{};
    p.fd = fd;
    p.events = POLLIN;
    int r = poll(&p, 1, 200);
#endif
    if (r < 0) {
#if !XE_PLATFORM_WIN32
      if (errno == EINTR) continue;
#endif
      return;
    }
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
    std::string hello = fmt::format("{{\"hello\":{{\"player\":\"{:016X}\",\"app\":\"xenia\",\"v\":1}}}}\n", player);
    if (SendAll(fd, hello)) {
      Log(fmt::format("connected to {}:{}, hello player={:016X}", S()->host, S()->port, player));
      ReadLoop(fd);
    }
    CloseSock(fd);
    // A notice the server sent over a link that is gone is not shown any more.
    bool was_visible = false;
    {
      std::lock_guard<std::mutex> lock(S()->mu);
      was_visible = S()->notice.visible;
      if (was_visible) {
        S()->notice.visible = false;
        S()->notice.serial += 1;
      }
    }
    if (!S()->stop.load()) Log("link closed");
    if (was_visible) NotifyChange();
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

}  // namespace xdr_notice
}  // namespace xe
