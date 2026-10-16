/**
 ******************************************************************************
 * XeniaDestiny: network plumbing (see xdr_net.h).                            *
 ******************************************************************************
 */

#include "xenia/kernel/xam/xdr_net.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "xenia/base/logging.h"
#include "third_party/fmt/include/fmt/format.h"
#include "xenia/kernel/xam/sre_wire.h"
#include "xenia/kernel/xam/xdr_mp.h"

#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"
#include <WS2tcpip.h>
#include <WinSock2.h>
#include <cerrno>
#endif

#if XE_PLATFORM_LINUX
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace xe {
namespace kernel {
namespace xam {
namespace xdr {

namespace {

bool EnvFlag(const char* name, bool def) {
  const char* v = std::getenv(name);
  if (!v || !*v) return def;
  return !(v[0] == '0' || v[0] == 'n' || v[0] == 'N' || v[0] == 'f' ||
           v[0] == 'F');
}

uint32_t ParseIp(const std::string& s, uint32_t def) {
  in_addr a;
  if (inet_pton(AF_INET, s.c_str(), &a) == 1) return ntohl(a.s_addr);
  return def;
}

NetConfig LoadConfig() {
  NetConfig c;
  c.stub = EnvFlag("XDR_SRE_STUB", false);
  if (const char* v = std::getenv("XDR_STUB_ADDR"); v && *v) c.stub_addr = v;
  if (const char* v = std::getenv("XDR_STUB_TCP_PORT"); v && *v)
    c.tcp_port = static_cast<uint16_t>(std::atoi(v));
  c.udp_port = c.tcp_port;
  if (const char* v = std::getenv("XDR_STUB_UDP_PORT"); v && *v)
    c.udp_port = static_cast<uint16_t>(std::atoi(v));
  c.stub_ip = ParseIp(c.stub_addr, 0);
  c.redirect_loopback = EnvFlag("XDR_REDIRECT_LOOPBACK", false);
  c.link = EnvFlag("XDR_NET_LINK", false);
  c.live = EnvFlag("XDR_LIVE", false);
  c.xauth = EnvFlag("XDR_XAUTH", true);
  c.xhttp = EnvFlag("XDR_XHTTP", true);
  if (const char* v = std::getenv("XDR_XNADDR_IP"); v && *v)
    c.xnaddr_ip = ParseIp(v, c.xnaddr_ip);
  if (const char* v = std::getenv("XDR_GAMERTAG"); v && *v)
    c.gamertag = std::string(v).substr(0, 15);
  if (const char* v = std::getenv("XDR_POKE"); v && *v) c.pokes = v;
  // XeniaDestiny (PLAN_MP360): all inert when unset.
  if (const char* v = std::getenv("XDR_XUID"); v && *v) {
    char* end = nullptr;
    unsigned long long x = std::strtoull(v, &end, 16);
    if (end && *end == 0 && (x >> 48) == 0x0009) {
      c.xuid_set = true;
      c.xuid = x;
    } else {
      XELOGE("XDR: XDR_XUID '{}' ignored (want 16 hex digits starting 0009)", v);
    }
  }
  c.mp = c.xuid_set || EnvFlag("XDR_MP", false);
  if (const char* v = std::getenv("XDR_REDIRECT_ONLY"); v && *v) {
    if (!mp::ParseCidrs(v, &c.redirect_only)) {
      XELOGE("XDR: XDR_REDIRECT_ONLY '{}' has an item that was not understood", v);
    }
  }
  if (const char* v = std::getenv("XDR_PEER_CIDRS"); v && *v) {
    if (!mp::ParseCidrs(v, &c.peer_cidrs)) XELOGE("XDR: XDR_PEER_CIDRS '{}' has an item that was not understood", v);
  }
  if (const char* v = std::getenv("XDR_INVITE_FILE"); v && *v) c.invite_file = v;
  c.xlog = EnvFlag("XDR_XLOG", false);
  // XeniaDestiny (PLAN_LAUNCHER section 4): release mode is fail-closed.
  c.release = EnvFlag("XDR_RELEASE", false);
  if (c.release) {
    c.stub = true;
    c.redirect_loopback = true;
    c.redirect_only.clear();
    if (const char* v = std::getenv("XDR_UDP_PORT_BASE"); v && *v) {
      int b = std::atoi(v);
      if (b >= 0 && b <= 60000) c.udp_port_base = static_cast<uint16_t>(b);
    }
  }
  if (const char* v = std::getenv("XDR_NETLOG_MAX"); v && *v)
    c.netlog_max = static_cast<size_t>(std::atoi(v));
  std::string lsp = "198.18.1.1|ttl,usr,shr,upl,web,prs,std,dbg,bap,dwl";
  if (const char* v = std::getenv("XDR_LSP_SERVERS"); v) lsp = v;
  size_t pos = 0;
  while (pos < lsp.size()) {
    size_t end = lsp.find(';', pos);
    if (end == std::string::npos) end = lsp.size();
    std::string item = lsp.substr(pos, end - pos);
    size_t bar = item.find('|');
    if (bar != std::string::npos) {
      uint32_t ip = ParseIp(item.substr(0, bar), 0);
      if (ip) c.lsp.push_back({ip, item.substr(bar + 1, 199)});
    }
    pos = end + 1;
  }
  return c;
}

std::mutex g_table_mutex;
std::unordered_map<std::string, uint32_t> g_host_to_ip;
std::unordered_map<uint32_t, std::string> g_ip_to_host;
uint32_t g_next_fake = 1;

std::mutex g_log_mutex;
FILE* g_log = nullptr;
bool g_log_tried = false;
uint64_t g_log_lines = 0;
const auto g_t0 = std::chrono::steady_clock::now();

void JsonEscapeInto(std::string& out, std::string_view v) {
  for (unsigned char c : v) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20 || c >= 0x7f) {
          char b[8];
          std::snprintf(b, sizeof(b), "\\u%04x", c);
          out += b;
        } else {
          out += static_cast<char>(c);
        }
    }
  }
}

}  // namespace

const NetConfig& Config() {
  static const NetConfig c = [] {
    NetConfig v = LoadConfig();
    XELOGI(
        "XDR: net config stub={} stub_addr={}:{}/{} link={} live={} xauth={} "
        "xhttp={} xnaddr={} gamertag={} lsp_servers={}",
        v.stub, v.stub_addr, v.tcp_port, v.udp_port, v.link, v.live, v.xauth,
        v.xhttp, IpToString(v.xnaddr_ip), v.gamertag, v.lsp.size());
    if (v.release) {
      XELOGI("XDR: release mode: every guest socket through the funnel at {}:{}/{}, udp port base {}",
             v.stub_addr, v.tcp_port, v.udp_port, v.udp_port_base);
    }
    if (v.mp || !v.redirect_only.empty() || !v.invite_file.empty() || v.xlog) {
      XELOGI("XDR: mp config mp={} xuid={:016X} redirect_only={} invite_file={} xlog={}",
             v.mp, v.xuid, v.redirect_only.size(), v.invite_file, v.xlog);
    }
    for (auto& s : v.lsp) RegisterIpName(s.ip, "lsp");
    return v;
  }();
  return c;
}

std::string IpToString(uint32_t ip) {
  char b[20];
  std::snprintf(b, sizeof(b), "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 0xFF,
                (ip >> 8) & 0xFF, ip & 0xFF);
  return b;
}

uint32_t FakeIpForHost(const std::string& host) {
  in_addr a;
  if (inet_pton(AF_INET, host.c_str(), &a) == 1) return ntohl(a.s_addr);
  std::lock_guard<std::mutex> lock(g_table_mutex);
  auto it = g_host_to_ip.find(host);
  if (it != g_host_to_ip.end()) return it->second;
  uint32_t ip = (198u << 24) | (18u << 16) | (g_next_fake & 0xFF) |
                (((g_next_fake >> 8) & 0xFF) << 8);
  ++g_next_fake;
  g_host_to_ip[host] = ip;
  g_ip_to_host[ip] = host;
  Event("dns", "fakeip").Str("host", host).Str("ip", IpToString(ip)).Emit();
  return ip;
}

std::string HostForIp(uint32_t ip) {
  Config();
  std::lock_guard<std::mutex> lock(g_table_mutex);
  auto it = g_ip_to_host.find(ip);
  return it == g_ip_to_host.end() ? std::string() : it->second;
}

void RegisterIpName(uint32_t ip, const std::string& name) {
  std::lock_guard<std::mutex> lock(g_table_mutex);
  g_ip_to_host[ip] = name;
}

bool ShouldFunnel(uint32_t ip) {
  const auto& c = Config();
  if (c.release) return ip != 0;  // XeniaDestiny (PLAN_LAUNCHER): fail-closed
  if (!c.stub) return false;
  if ((ip >> 24) == 127 && !c.redirect_loopback) return false;
  if (ip == 0 || ip == 0xFFFFFFFFu) return false;
  if (!c.redirect_only.empty()) {  // XeniaDestiny (PLAN_MP360 G3)
    return mp::InCidrs(c.redirect_only, ip);
  }
  return true;
}

bool StubUdpAddr(void* out) {
  const auto& c = Config();
  if (!c.stub) return false;
  auto* sa = reinterpret_cast<sockaddr_in*>(out);
  std::memset(sa, 0, sizeof(*sa));
  sa->sin_family = AF_INET;
  sa->sin_port = htons(c.udp_port);
  sa->sin_addr.s_addr = htonl(ParseIp(c.stub_addr, 0x7F000001));
  return true;
}

bool ReleaseBindAddr(bool udp, uint16_t guest_port, void* out) {
  const auto& c = Config();
  if (!c.release) return false;
  auto* sa = reinterpret_cast<sockaddr_in*>(out);
  std::memset(sa, 0, sizeof(*sa));
  sa->sin_family = AF_INET;
  sa->sin_addr.s_addr = htonl(0x7F000001);
  uint16_t port = 0;
  if (udp && guest_port) {
    uint32_t p = uint32_t(c.udp_port_base) + guest_port;
    port = p <= 0xFFFF ? static_cast<uint16_t>(p) : 0;
  }
  sa->sin_port = htons(port);
  return true;
}

bool FromStub(const void* from) {
  const auto* f = reinterpret_cast<const sockaddr_in*>(from);
  sockaddr_in stub;
  if (!StubUdpAddr(&stub)) return false;
  return f->sin_addr.s_addr == stub.sin_addr.s_addr && f->sin_port == stub.sin_port;
}

#if XE_PLATFORM_WIN32
int SockErr() { return WSAGetLastError(); }
void SetSockErr(int e) { WSASetLastError(e); }
uint32_t LastWsaError(bool) { return static_cast<uint32_t>(WSAGetLastError()); }
bool SockErrInterrupted(int e) { return e == WSAEINTR; }
bool SockErrWouldBlock(int e) { return e == WSAEWOULDBLOCK; }
bool SockErrTimedOut(int e) { return e == WSAEWOULDBLOCK || e == WSAETIMEDOUT; }
int64_t SockSend(SockFd fd, const void* data, size_t len) {
  int n = send(static_cast<SOCKET>(fd), static_cast<const char*>(data),
               static_cast<int>(std::min<size_t>(len, 0x7FFFFFFF)), 0);
  return n == SOCKET_ERROR ? -1 : n;
}
int64_t SockRecv(SockFd fd, void* data, size_t len) {
  int n = recv(static_cast<SOCKET>(fd), static_cast<char*>(data),
               static_cast<int>(std::min<size_t>(len, 0x7FFFFFFF)), 0);
  return n == SOCKET_ERROR ? -1 : n;
}
int SockSetRecvTimeout(SockFd fd, int seconds) {
  DWORD ms = static_cast<DWORD>(seconds) * 1000;
  return setsockopt(static_cast<SOCKET>(fd), SOL_SOCKET, SO_RCVTIMEO,
                    reinterpret_cast<const char*>(&ms), sizeof(ms));
}
int SockClose(SockFd fd) { return closesocket(static_cast<SOCKET>(fd)); }

int FunnelTcpConnect(uint64_t fd64, bool nonblocking, uint32_t orig_ip,
                     uint16_t orig_port, const std::string& host, int sock_id) {
  const auto& c = Config();
  SOCKET fd = static_cast<SOCKET>(fd64);
  sockaddr_in sa;
  std::memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_port = htons(c.tcp_port);
  sa.sin_addr.s_addr = htonl(ParseIp(c.stub_addr, 0x7F000001));
  u_long mode = 0;
  if (nonblocking) ioctlsocket(fd, FIONBIO, &mode);
  int ret = connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
  int err = ret == SOCKET_ERROR ? WSAGetLastError() : 0;
  if (!err) {
    unsigned char ip[4] = {static_cast<unsigned char>(orig_ip >> 24),
                           static_cast<unsigned char>(orig_ip >> 16),
                           static_cast<unsigned char>(orig_ip >> 8),
                           static_cast<unsigned char>(orig_ip)};
    std::string pre =
        server_re::wire::tcp_preamble(ip, orig_port, host, sock_id);
    size_t off = 0;
    while (off < pre.size()) {
      int64_t n = SockSend(fd, pre.data() + off, pre.size() - off);
      if (n <= 0) {
        err = n < 0 ? WSAGetLastError() : WSAECONNRESET;
        break;
      }
      off += static_cast<size_t>(n);
    }
  }
  mode = 1;
  if (nonblocking) ioctlsocket(fd, FIONBIO, &mode);
  return err;
}

SockFd FunnelTcpOpen(uint32_t orig_ip, uint16_t orig_port,
                     const std::string& host, int id, int* err_out) {
  SOCKET fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd == INVALID_SOCKET) {
    if (err_out) *err_out = WSAGetLastError();
    return kNoSock;
  }
  BOOL one = TRUE;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one),
             sizeof(one));
  int err = FunnelTcpConnect(fd, false, orig_ip, orig_port, host, id);
  if (err) {
    closesocket(fd);
    if (err_out) *err_out = err;
    return kNoSock;
  }
  return static_cast<SockFd>(fd);
}
#else
int SockErr() { return errno; }
void SetSockErr(int e) { errno = e; }
uint32_t LastWsaError(bool in_connect) { return ErrnoToWsa(errno, in_connect); }
bool SockErrInterrupted(int e) { return e == EINTR; }
bool SockErrWouldBlock(int e) { return e == EAGAIN; }
bool SockErrTimedOut(int e) { return e == EAGAIN || e == ETIMEDOUT; }
int64_t SockSend(SockFd fd, const void* data, size_t len) {
  return send(fd, data, len, MSG_NOSIGNAL);
}
int64_t SockRecv(SockFd fd, void* data, size_t len) {
  return recv(fd, data, len, 0);
}
int SockSetRecvTimeout(SockFd fd, int seconds) {
  timeval tv{seconds, 0};
  return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}
int SockClose(SockFd fd) { return close(fd); }

int FunnelTcpConnect(uint64_t fd64, bool /*nonblocking*/, uint32_t orig_ip,
                     uint16_t orig_port, const std::string& host, int sock_id) {
  int fd = static_cast<int>(fd64);
  const auto& c = Config();
  sockaddr_in sa;
  std::memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_port = htons(c.tcp_port);
  sa.sin_addr.s_addr = htonl(ParseIp(c.stub_addr, 0x7F000001));
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0 && (flags & O_NONBLOCK)) fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
  int ret = connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
  int err = ret < 0 ? errno : 0;
  if (!err) {
    unsigned char ip[4] = {static_cast<unsigned char>(orig_ip >> 24),
                           static_cast<unsigned char>(orig_ip >> 16),
                           static_cast<unsigned char>(orig_ip >> 8),
                           static_cast<unsigned char>(orig_ip)};
    std::string pre =
        server_re::wire::tcp_preamble(ip, orig_port, host, sock_id);
    size_t off = 0;
    while (off < pre.size()) {
      ssize_t n = send(fd, pre.data() + off, pre.size() - off, MSG_NOSIGNAL);
      if (n <= 0) {
        err = n < 0 ? errno : EPIPE;
        break;
      }
      off += static_cast<size_t>(n);
    }
  }
  if (flags >= 0 && (flags & O_NONBLOCK)) fcntl(fd, F_SETFL, flags);
  return err;
}

SockFd FunnelTcpOpen(uint32_t orig_ip, uint16_t orig_port,
                     const std::string& host, int id, int* err_out) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    if (err_out) *err_out = errno;
    return kNoSock;
  }
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  int err = FunnelTcpConnect(fd, false, orig_ip, orig_port, host, id);
  if (err) {
    close(fd);
    if (err_out) *err_out = err;
    return kNoSock;
  }
  return fd;
}
#endif

void ApplyPokes(uint8_t* (*translate)(void* ctx, uint32_t addr), void* ctx) {
  const std::string& spec = Config().pokes;
  size_t pos = 0;
  while (pos < spec.size()) {
    size_t end = spec.find(',', pos);
    if (end == std::string::npos) end = spec.size();
    std::string item = spec.substr(pos, end - pos);
    pos = end + 1;
    uint32_t addr = 0, size = 0, expected = 0, value = 0;
    if (std::sscanf(item.c_str(), "%x:%x:%x:%x", &addr, &size, &expected, &value) != 4 ||
        !(size == 1 || size == 2 || size == 4)) {
      XELOGE("XDR: poke '{}' not understood (addr:size:expected:value, hex)", item);
      continue;
    }
    uint8_t* p = translate(ctx, addr);
    if (!p) {
      XELOGE("XDR: poke {:08X} refused: address not mapped", addr);
      continue;
    }
    uint32_t cur = 0;
    for (uint32_t i = 0; i < size; ++i) cur = (cur << 8) | p[i];
    bool ok = cur == expected;
    if (ok) {
      for (uint32_t i = 0; i < size; ++i) p[i] = static_cast<uint8_t>(value >> (8 * (size - 1 - i)));
    }
    XELOGI("XDR: poke {:08X} size {} expected {:X} found {:X} -> {}", addr, size,
           expected, cur, ok ? fmt::format("applied {:X}", value) : std::string("REFUSED"));
    Event("xnet", "poke").Hex("addr", addr).Num("size", size).Hex("expected", expected)
        .Hex("found", cur).Hex("value", value).Bool("applied", ok).Emit();
  }
}

uint32_t ErrnoToWsa(int e, bool in_connect) {
  switch (e) {
    case 0: return 0;
    case EAGAIN: return 10035;  // WSAEWOULDBLOCK (EWOULDBLOCK == EAGAIN)
    case EINPROGRESS: return in_connect ? 10035 : 10036;
    case EALREADY: return 10037;
    case ENOTSOCK: return 10038;
    case EDESTADDRREQ: return 10039;
    case EMSGSIZE: return 10040;
    case ENOPROTOOPT: return 10042;
    case EOPNOTSUPP: return 10045;
    case EAFNOSUPPORT: return 10047;
    case EADDRINUSE: return 10048;
    case EADDRNOTAVAIL: return 10049;
    case ENETDOWN: return 10050;
    case ENETUNREACH: return 10051;
    case ECONNABORTED: return 10053;
    case ECONNRESET: return 10054;
    case EPIPE: return 10054;
    case ENOBUFS: return 10055;
    case EISCONN: return 10056;
    case ENOTCONN: return 10057;
#ifdef ESHUTDOWN
    case ESHUTDOWN: return 10058;
#endif
    case ETIMEDOUT: return 10060;
    case ECONNREFUSED: return 10061;
    case EHOSTUNREACH: return 10065;
    case EBADF: return 10009;
    case EFAULT: return 10014;
    case EINVAL: return 10022;
    case EMFILE: return 10024;
    case EINTR: return 10004;
    default: return 10022;
  }
}

bool NetlogEnabled() {
  std::lock_guard<std::mutex> lock(g_log_mutex);
  if (!g_log_tried) {
    g_log_tried = true;
    const char* p = std::getenv("XDR_NETLOG");
    if (p && *p) {
      g_log = std::fopen(p, "a");
      if (!g_log) XELOGW("XDR: cannot open netlog {}", p);
    }
  }
  return g_log != nullptr;
}

Event::Event(const char* type, const char* op) : on_(NetlogEnabled()) {
  if (!on_) return;
  double t = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                           g_t0)
                 .count();
  char b[64];
  std::snprintf(b, sizeof(b), "{\"t\":%.3f", t);
  s_ = b;
  Str("type", type);
  Str("op", op);
}

Event& Event::Str(const char* key, std::string_view v) {
  if (!on_) return *this;
  s_ += ",\"";
  s_ += key;
  s_ += "\":\"";
  JsonEscapeInto(s_, v);
  s_ += "\"";
  return *this;
}

Event& Event::Num(const char* key, int64_t v) {
  if (!on_) return *this;
  s_ += ",\"";
  s_ += key;
  s_ += "\":";
  s_ += std::to_string(v);
  return *this;
}

Event& Event::Hex(const char* key, uint64_t v) {
  if (!on_) return *this;
  char b[32];
  std::snprintf(b, sizeof(b), "0x%llX", static_cast<unsigned long long>(v));
  return Str(key, b);
}

Event& Event::Bool(const char* key, bool v) {
  if (!on_) return *this;
  s_ += ",\"";
  s_ += key;
  s_ += v ? "\":true" : "\":false";
  return *this;
}

Event& Event::DataKey(const char* key, const void* p, size_t n) {
  if (!on_ || !p) return *this;
  size_t cap = std::min(n, Config().netlog_max);
  std::string h;
  h.reserve(cap * 2);
  static const char* d = "0123456789abcdef";
  auto* b = static_cast<const uint8_t*>(p);
  for (size_t i = 0; i < cap; ++i) {
    h += d[b[i] >> 4];
    h += d[b[i] & 15];
  }
  return Str(key, h);
}

Event& Event::Data(const void* p, size_t n) {
  if (!on_) return *this;
  Num("len", static_cast<int64_t>(n));
  return DataKey("data_hex", p, n);
}

void Event::Emit() {
  if (!on_) return;
  s_ += "}\n";
  std::lock_guard<std::mutex> lock(g_log_mutex);
  if (!g_log || g_log_lines > 2000000) return;
  ++g_log_lines;
  std::fwrite(s_.data(), 1, s_.size(), g_log);
  std::fflush(g_log);
}

}  // namespace xdr
}  // namespace xam
}  // namespace kernel
}  // namespace xe
