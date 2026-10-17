/**
 ******************************************************************************
 * XeniaDestiny: multiplayer plumbing (see xdr_mp.h).                         *
 ******************************************************************************
 */

#include "xenia/kernel/xam/xdr_mp.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "xenia/base/byte_order.h"
#include "xenia/base/memory.h"
#include "xenia/base/logging.h"
#include "xenia/kernel/xam/xdr_net.h"

#include "xenia/kernel/xam/sre_wire.h"  // XeniaDestiny (PLAN_LAUNCHER): QoS over the funnel

#if XE_PLATFORM_WIN32
// clang-format off
#include "xenia/base/platform_win.h"
#include <WS2tcpip.h>
#include <WinSock2.h>
// clang-format on
#endif

#if XE_PLATFORM_LINUX
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace xe {
namespace kernel {
namespace xam {
namespace xdr {
namespace mp {

void DeriveIdentity(uint32_t ip, uint8_t abEnet[6], uint8_t abOnline[20]) {
  uint8_t b[4] = {uint8_t(ip >> 24), uint8_t(ip >> 16), uint8_t(ip >> 8),
                  uint8_t(ip)};
  abEnet[0] = 0x02;
  abEnet[1] = 0x00;
  std::memcpy(abEnet + 2, b, 4);
  for (int i = 0; i < 20; ++i) {
    abOnline[i] = uint8_t((0x58 + i + b[i % 4]) & 0xFF);
  }
}

void BuildXnAddr(uint32_t ip, uint8_t out[36]) {
  std::memset(out, 0, 36);
  for (int i = 0; i < 4; ++i) {
    out[i] = out[4 + i] = uint8_t(ip >> (24 - 8 * i));
  }
  out[8] = 3074 >> 8;
  out[9] = 3074 & 0xFF;
  DeriveIdentity(ip, out + 10, out + 16);
}

uint64_t MachineId(const uint8_t xnaddr[36]) {
  uint64_t id = 0;
  for (int i = 0; i < 8; ++i) {
    id = (id << 8) | uint8_t(xnaddr[16 + i] ^ xnaddr[10 + (i % 6)]);
  }
  return id;
}

bool IsFakeOrLocal(uint32_t ip) {
  return ip == 0 || ip == 0xFFFFFFFFu || (ip >> 24) == 127 ||
         (ip & 0xFFFE0000u) == 0xC6120000u;  // 198.18.0.0/15 (also 198.19/16)
}

namespace {
struct Peer {
  uint8_t xnaddr[36];
  uint64_t xnkid;
};
std::mutex g_peer_mutex;
std::map<uint32_t, Peer> g_peers;
}  // namespace

void RegisterPeer(uint32_t ip, const uint8_t xnaddr[36], uint64_t xnkid) {
  std::lock_guard<std::mutex> lock(g_peer_mutex);
  Peer p;
  std::memcpy(p.xnaddr, xnaddr, 36);
  p.xnkid = xnkid;
  g_peers[ip] = p;
}

bool LookupPeer(uint32_t ip, uint8_t xnaddr[36], uint64_t* xnkid) {
  std::lock_guard<std::mutex> lock(g_peer_mutex);
  auto it = g_peers.find(ip);
  if (it == g_peers.end()) return false;
  std::memcpy(xnaddr, it->second.xnaddr, 36);
  if (xnkid) *xnkid = it->second.xnkid;
  return true;
}

void UnregisterPeer(uint32_t ip) {
  std::lock_guard<std::mutex> lock(g_peer_mutex);
  g_peers.erase(ip);
}

namespace {
std::map<uint32_t, uint32_t> g_real_to_secure, g_secure_to_real;
}  // namespace

uint32_t SecureFor(uint32_t real_ip) {
  std::lock_guard<std::mutex> lock(g_peer_mutex);
  auto it = g_real_to_secure.find(real_ip);
  if (it != g_real_to_secure.end()) return it->second;
  uint32_t s = real_ip & 0x00FFFFFF;
  if (s == 0) s = 1;
  while (g_secure_to_real.count(s)) s = (s + 1) & 0x00FFFFFF ? (s + 1) & 0x00FFFFFF : 1;
  g_real_to_secure[real_ip] = s;
  g_secure_to_real[s] = real_ip;
  XELOGI("XDR: secure address {} -> {}", s, real_ip);
  return s;
}

bool RealForSecure(uint32_t secure, uint32_t* real_ip) {
  std::lock_guard<std::mutex> lock(g_peer_mutex);
  auto it = g_secure_to_real.find(secure);
  if (it == g_secure_to_real.end()) return false;
  if (real_ip) *real_ip = it->second;
  return true;
}

uint32_t MapOutgoing(uint32_t addr) {
  if ((addr >> 24) != 0) return addr;
  uint32_t real;
  return RealForSecure(addr, &real) ? real : addr;
}

uint32_t MapIncoming(uint32_t real_ip) {
  if (!IsPeerAddr(real_ip)) return real_ip;
  const auto& c = Config();
  if (c.stub && real_ip == c.stub_ip) return real_ip;  // the server itself
  uint32_t s = SecureFor(real_ip);
  uint8_t x[36];
  if (!LookupPeer(s, x, nullptr)) {
    BuildXnAddr(real_ip, x);
    RegisterPeer(s, x, 0);
  }
  return s;
}

// ---- QoS ----------------------------------------------------------------
namespace {
const char kProbeMagic[8] = {'X', 'D', 'R', 'Q', 'O', 'S', '0', '1'};
const char kReplyMagic[8] = {'X', 'D', 'R', 'Q', 'O', 'S', '0', '2'};
struct Listen {
  bool enabled = false;
  std::vector<uint8_t> data;
  uint32_t probes = 0, data_requests = 0, replies = 0, reply_bytes = 0;
};
std::mutex g_qos_mutex;
std::map<uint64_t, Listen> g_listen;
std::atomic<bool> g_responder_started{false};

// XeniaDestiny: the responder and the probes run on both platforms (Windows port, PLAN_LAUNCHER section 4).
// Direct mode: UDP 3074 on every address, probes straight to the peer. Release mode (XDR_RELEASE=1): the
// responder sits on 127.0.0.1:(XDR_UDP_PORT_BASE + 3074) and both directions travel SRU1-framed through
// the stub (the launcher's edge relays them to the peer), so nothing leaves the machine but the edge.
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

bool WaitReadable(SockFd fd, int ms) {
#if XE_PLATFORM_WIN32
  WSAPOLLFD p{static_cast<SOCKET>(fd), POLLRDNORM, 0};
  return WSAPoll(&p, 1, ms) > 0 && (p.revents & POLLRDNORM);
#else
  pollfd p{fd, POLLIN, 0};
  return poll(&p, 1, ms) > 0 && (p.revents & POLLIN);
#endif
}

SockFd UdpSocket() {
  return static_cast<SockFd>(socket(AF_INET, SOCK_DGRAM, 0));
}

// One datagram: host source in *from. Returns the byte count or -1.
int RecvDatagram(SockFd fd, uint8_t* buf, size_t len, sockaddr_in* from) {
  socklen_t fl = sizeof(*from);
  return static_cast<int>(recvfrom(fd, reinterpret_cast<char*>(buf), static_cast<int>(len), 0,
                                   reinterpret_cast<sockaddr*>(from), &fl));
}

// Sends payload to ip:port (host order): directly, or SRU1-framed to the stub in release mode.
void SendQos(SockFd fd, uint32_t ip, uint16_t port, const uint8_t* data, size_t len) {
  sockaddr_in to{};
  if (Config().release) {
    unsigned char ipb[4] = {uint8_t(ip >> 24), uint8_t(ip >> 16), uint8_t(ip >> 8), uint8_t(ip)};
    std::vector<uint8_t> pkt;
    server_re::wire::udp_encap(pkt, ipb, port, 0, std::string(), data, len);
    if (!StubUdpAddr(&to)) return;
    sendto(fd, reinterpret_cast<const char*>(pkt.data()), static_cast<int>(pkt.size()), MSG_NOSIGNAL,
           reinterpret_cast<sockaddr*>(&to), sizeof(to));
    return;
  }
  to.sin_family = AF_INET;
  to.sin_port = htons(port);
  to.sin_addr.s_addr = htonl(ip);
  sendto(fd, reinterpret_cast<const char*>(data), static_cast<int>(len), MSG_NOSIGNAL,
         reinterpret_cast<sockaddr*>(&to), sizeof(to));
}

// The datagram's payload and its sender (host order): the host source directly, the SRU1 header's
// address in release mode (datagrams not from the stub are dropped there). nullptr when dropped.
const uint8_t* Unframe(const uint8_t* buf, int n, const sockaddr_in& from, uint32_t* src_ip,
                       uint16_t* src_port, int* payload_len) {
  if (n <= 0) return nullptr;
  if (!Config().release) {
    *src_ip = ntohl(from.sin_addr.s_addr);
    *src_port = ntohs(from.sin_port);
    *payload_len = n;
    return buf;
  }
  if (!FromStub(&from)) return nullptr;
  unsigned char ip[4];
  uint16_t port = 0;
  size_t off = server_re::wire::udp_decap(buf, size_t(n), ip, port);
  if (!off) return nullptr;
  *src_ip = (uint32_t(ip[0]) << 24) | (uint32_t(ip[1]) << 16) | (uint32_t(ip[2]) << 8) | ip[3];
  *src_port = port;
  *payload_len = n - int(off);
  return buf + off;
}

void ResponderMain(SockFd fd) {
  uint8_t buf[64 + server_re::wire::udp_max_header];
  while (true) {
    if (!WaitReadable(fd, 500)) continue;
    sockaddr_in from{};
    int n = RecvDatagram(fd, buf, sizeof(buf), &from);
    uint32_t src_ip = 0;
    uint16_t src_port = 0;
    int plen = 0;
    const uint8_t* p = Unframe(buf, n, from, &src_ip, &src_port, &plen);
    if (!p || plen != 16 || std::memcmp(p, kProbeMagic, 8) != 0) continue;
    uint64_t id = 0;
    for (int i = 0; i < 8; ++i) id = (id << 8) | p[8 + i];
    uint8_t reply[8 + 512];
    size_t len = 0;
    {
      std::lock_guard<std::mutex> lock(g_qos_mutex);
      auto it = g_listen.find(id);
      if (it == g_listen.end() || !it->second.enabled) continue;
      auto& l = it->second;
      ++l.probes;
      ++l.data_requests;
      std::memcpy(reply, kReplyMagic, 8);
      len = std::min<size_t>(l.data.size(), 512);
      std::memcpy(reply + 8, l.data.data(), len);
      ++l.replies;
      l.reply_bytes += uint32_t(len);
    }
    SendQos(fd, src_ip, src_port, reply, 8 + len);
  }
}

void StartResponder() {
  bool exp = false;
  if (!g_responder_started.compare_exchange_strong(exp, true)) return;
  SockFd fd = UdpSocket();
  sockaddr_in sa{};
  if (!ReleaseBindAddr(true, 3074, &sa)) {
#if !XE_PLATFORM_WIN32
    int one = 1;  // (on Windows SO_REUSEADDR would let another program take the port)
    if (fd != kNoSock) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif
    sa.sin_family = AF_INET;
    sa.sin_port = htons(3074);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
  }
  if (fd == kNoSock || bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0) {
    XELOGE("XDR: qos responder cannot bind UDP {} (error {})", ntohs(sa.sin_port), SockErr());
    if (fd != kNoSock) SockClose(fd);
    return;
  }
  XELOGI("XDR: qos responder listening on UDP {}{}", ntohs(sa.sin_port),
         Config().release ? " (127.0.0.1, through the funnel)" : "");
  std::thread(ResponderMain, fd).detach();
}
}  // namespace

void QosListen(uint64_t xnkid, const uint8_t* data, uint32_t size, uint32_t flags) {
  std::lock_guard<std::mutex> lock(g_qos_mutex);
  auto& l = g_listen[xnkid];
  if (flags & 0x10) {
    g_listen.erase(xnkid);
    return;
  }
  if (flags & 0x04) {
    l.data.assign(data, data + std::min<uint32_t>(size, 512));
  }
  if (flags & 0x01) l.enabled = true;
  if (flags & 0x02) l.enabled = false;
  if (l.enabled) StartResponder();
}

bool QosListenStats(uint64_t xnkid, uint32_t out[7]) {
  std::lock_guard<std::mutex> lock(g_qos_mutex);
  auto it = g_listen.find(xnkid);
  if (it == g_listen.end()) return false;
  const auto& l = it->second;
  out[0] = 28;
  out[1] = l.data_requests;
  out[2] = l.probes;
  out[3] = 0;
  out[4] = l.replies;
  out[5] = l.reply_bytes;
  out[6] = l.replies;
  return true;
}

void QosProbe(uint32_t ip, uint64_t xnkid, int probes, QosProbeResult* out) {
  probes = std::max(1, std::min(probes, 4));
  SockFd fd = UdpSocket();
  if (fd == kNoSock) return;
  sockaddr_in local{};
  if (ReleaseBindAddr(true, 0, &local)) {  // release mode: 127.0.0.1, an ephemeral port
    bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local));
  }
  uint8_t pkt[16];
  std::memcpy(pkt, kProbeMagic, 8);
  for (int i = 0; i < 8; ++i) pkt[8 + i] = uint8_t(xnkid >> (56 - 8 * i));
  using Clock = std::chrono::steady_clock;
  std::vector<int> rtts;
  Clock::time_point sent[4];
  auto start = Clock::now();
  int sent_n = 0;
  while (Clock::now() - start < std::chrono::milliseconds(1500)) {
    if (sent_n < probes &&
        Clock::now() - start >= std::chrono::milliseconds(300 * sent_n)) {
      sent[sent_n++] = Clock::now();
      SendQos(fd, ip, 3074, pkt, sizeof(pkt));
      ++out->xmit;
    }
    if (WaitReadable(fd, 20)) {
      uint8_t buf[8 + 512 + server_re::wire::udp_max_header];
      sockaddr_in from{};
      int n = RecvDatagram(fd, buf, sizeof(buf), &from);
      uint32_t src_ip = 0;
      uint16_t src_port = 0;
      int plen = 0;
      const uint8_t* p = Unframe(buf, n, from, &src_ip, &src_port, &plen);
      if (p && plen >= 8 && std::memcmp(p, kReplyMagic, 8) == 0 && src_ip == ip) {
        auto now = Clock::now();
        int idx = std::max(0, std::min(sent_n - 1, int(out->recv)));
        rtts.push_back(int(std::chrono::duration_cast<std::chrono::milliseconds>(
                               now - sent[idx]).count()));
        ++out->recv;
        out->contacted = true;
        out->data_len = uint32_t(std::min(plen - 8, 512));
        std::memcpy(out->data, p + 8, out->data_len);
        if (out->recv >= probes) break;
      }
    }
  }
  SockClose(fd);
  if (!rtts.empty()) {
    std::sort(rtts.begin(), rtts.end());
    out->rtt_min = uint16_t(rtts.front());
    out->rtt_med = uint16_t(rtts[rtts.size() / 2]);
  }
}

// ---- invite ----------------------------------------------------------------
namespace {
std::mutex g_offer_mutex;
bool g_offered = false;
uint8_t g_offer[0x54];
}  // namespace

void OfferInvite(const uint8_t bytes[0x54]) {
  std::lock_guard<std::mutex> lock(g_offer_mutex);
  std::memcpy(g_offer, bytes, sizeof(g_offer));
  g_offered = true;
}

bool HasOfferedInvite() {
  std::lock_guard<std::mutex> lock(g_offer_mutex);
  return g_offered;
}

bool TakeInvite(uint8_t out[0x54]) {
  {
    std::lock_guard<std::mutex> lock(g_offer_mutex);
    if (g_offered) {
      std::memcpy(out, g_offer, sizeof(g_offer));
      g_offered = false;
      XELOGI("XDR: invite taken from the notice link (inviter {:016X})", xe::load_and_swap<uint64_t>(out));
      return true;
    }
  }
  return TakeInviteFrom(Config().invite_file, out);
}

bool TakeInviteFrom(const std::string& path, uint8_t out[0x54]) {
  if (path.empty()) return false;
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  uint8_t buf[0x60];
  size_t n = std::fread(buf, 1, sizeof(buf), f);
  std::fclose(f);
  std::string target = path + (n == 0x54 ? ".done" : ".bad");
  // XeniaDestiny (Windows port): rename does not replace an existing file on Windows, so a second invite in one session
  // would stay in place and be taken again at every poll; the previous .done / .bad goes first.
  std::remove(target.c_str());
  if (std::rename(path.c_str(), target.c_str()) != 0) std::remove(path.c_str());
  if (n != 0x54) {
    XELOGE("XDR: invite file {} has {} bytes (want 84): ignored", path, n);
    return false;
  }
  std::memcpy(out, buf, 0x54);
  XELOGI("XDR: invite taken from {} (renamed {})", path, target);
  return true;
}

struct InviteWatcher::Impl {
  std::string path;
  std::function<void()> post;
  std::mutex m;
  std::condition_variable cv;
  bool stop = false;
  std::thread th;
  void Run() {
    namespace fs = std::filesystem;
    std::string last_key;
    std::unique_lock<std::mutex> lock(m);
    while (!stop) {
      std::error_code ec;
      if (HasOfferedInvite()) {  // PLAN_ROSTER X3: keep announcing until the title takes it
        lock.unlock();
        post();
        lock.lock();
        cv.wait_for(lock, std::chrono::seconds(1), [this] { return stop; });
        continue;
      }
      if (path.empty()) {
        cv.wait_for(lock, std::chrono::seconds(1), [this] { return stop; });
        continue;
      }
      auto sz = fs::file_size(path, ec);
      if (!ec && sz == 0x54) {
        auto mt = fs::last_write_time(path, ec);
        std::string key = std::to_string(sz) + ":" +
                          std::to_string(ec ? 0 : mt.time_since_epoch().count());
        if (key != last_key) {
          last_key = key;
          XELOGI("XDR: invite notify posted ({})", path);
        }
        lock.unlock();
        post();
        lock.lock();
      } else if (ec) {
        last_key.clear();  // consumed or absent: re-arm for the next file
      }
      cv.wait_for(lock, std::chrono::seconds(1), [this] { return stop; });
    }
  }
};

InviteWatcher::InviteWatcher(const std::string& path, std::function<void()> post)
    : impl_(new Impl) {
  impl_->path = path;
  impl_->post = std::move(post);
  impl_->th = std::thread([this] { impl_->Run(); });
}

InviteWatcher::~InviteWatcher() {
  {
    std::lock_guard<std::mutex> lock(impl_->m);
    impl_->stop = true;
  }
  impl_->cv.notify_all();
  if (impl_->th.joinable()) impl_->th.join();
  delete impl_;
}

bool ParseCidrs(const std::string& s, std::vector<std::pair<uint32_t, uint32_t>>* out) {
  bool ok = true;
  size_t p = 0;
  while (p < s.size()) {
    size_t e = s.find(',', p);
    if (e == std::string::npos) e = s.size();
    std::string item = s.substr(p, e - p);
    p = e + 1;
    size_t slash = item.find('/');
    int bits = slash == std::string::npos ? 32 : std::atoi(item.c_str() + slash + 1);
    uint32_t net = 0;
    in_addr a;  // XeniaDestiny: inet_pton is in Winsock too (WS2tcpip.h)
    if (inet_pton(AF_INET, item.substr(0, slash).c_str(), &a) == 1) net = ntohl(a.s_addr);
    if (!net || bits < 0 || bits > 32) {
      ok = false;
      continue;
    }
    uint32_t mask = bits == 0 ? 0 : (0xFFFFFFFFu << (32 - bits));
    out->push_back({net & mask, mask});
  }
  return ok;
}

bool InCidrs(const std::vector<std::pair<uint32_t, uint32_t>>& cidrs, uint32_t ip) {
  for (const auto& r : cidrs) {
    if ((ip & r.second) == r.first) return true;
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
  // G1 / G4: identity (same numbers as tools/mp360/invite_x360.py xnaddr_from_ip)
  uint8_t x[36];
  BuildXnAddr(0x0A4D6E0B, x);  // 10.77.110.11
  check(x[0] == 10 && x[3] == 11 && x[4] == 10 && x[8] == 0x0C && x[9] == 0x02, "xnaddr ip / port");
  check(x[10] == 2 && x[11] == 0 && x[12] == 10 && x[15] == 11, "abEnet = 02:00:ip");
  check(x[16] == uint8_t(0x58 + 10) && x[17] == uint8_t(0x59 + 77) && x[35] == uint8_t(0x58 + 19 + 11), "abOnline fill");
  uint8_t y[36];
  BuildXnAddr(0x0A4D6E0C, y);
  check(MachineId(x) != MachineId(y) && MachineId(x) == MachineId(x), "machine ids differ per ip");
  // G4 peer table
  uint8_t out[36];
  uint64_t id = 0;
  RegisterPeer(0x64400102, y, 0x1122334455667788ull);
  check(LookupPeer(0x64400102, out, &id) && id == 0x1122334455667788ull && std::memcmp(out, y, 36) == 0, "peer table");
  UnregisterPeer(0x64400102);
  check(!LookupPeer(0x64400102, out, &id), "peer unregistered");
  check(IsFakeOrLocal(0xC6120001) && IsFakeOrLocal(0xC6130002) && !IsFakeOrLocal(0x0A4D6E0B) && IsFakeOrLocal(0x7F000001), "fake / local ranges");
  check(IsPeerAddr(0x0A4D6E0B) && IsPeerAddr(0x64400102) && IsPeerAddr(0x0A420C0C) && !IsPeerAddr(0xC6120101) && !IsPeerAddr(0x7F000001) && !IsPeerAddr(0), "private / tailnet addresses are peers, fake / loopback / 0 are not");
  // secure addresses: mapping round trip
  {
    uint32_t real = 0x0A4D6E0B, s = SecureFor(real);
    uint32_t back = 0;
    check(s == 0x004D6E0B && RealForSecure(s, &back) && back == real, "secure address = ip & 0x00FFFFFF, reverse map");
    uint32_t s2 = SecureFor(0x0B4D6E0B);  // same low 24 bits: collision
    check(s2 != s && s2 != 0 && (s2 >> 24) == 0 && SecureFor(0x0B4D6E0B) == s2, "secure collision gets a distinct stable value");
    check(MapOutgoing(MapIncoming(real)) == real && MapIncoming(real) == s, "incoming real -> secure -> outgoing real round trip");
    check(MapIncoming(0xC6120001) == 0xC6120001 && MapOutgoing(0x0A4D6E0B) == 0x0A4D6E0B && MapOutgoing(0x00123456) == 0x00123456, "non-peers and unknown secure addresses unchanged");
    uint32_t fresh = MapIncoming(0x0A420C0C);  // unseen peer registers on the fly
    uint8_t xa[36];
    check((fresh >> 24) == 0 && LookupPeer(fresh, xa, nullptr) && xa[0] == 10 && xa[3] == 12, "unseen peer registered with a rebuilt XNADDR");
  }
  // G3
  std::vector<std::pair<uint32_t, uint32_t>> r;
  check(ParseCidrs("198.18.0.0/15,198.19.0.0/16", &r) && r.size() == 2, "cidr parse");
  check(InCidrs(r, 0xC6120005) && InCidrs(r, 0xC6130001) && !InCidrs(r, 0xC6140001) && !InCidrs(r, 0x0A4D6E0B), "cidr membership");
  // G8 / G14
  {
    std::string path = "/tmp/xdr_mp_selftest_invite.bin";
    uint8_t in[0x54];
    for (int i = 0; i < 0x54; ++i) in[i] = uint8_t(i * 3);
    FILE* f = std::fopen(path.c_str(), "wb");
    if (f) { std::fwrite(in, 1, sizeof(in), f); std::fclose(f); }
    uint8_t got[0x54] = {0};
    bool first = TakeInviteFrom(path, got);
    check(first && std::memcmp(in, got, sizeof(in)) == 0, "invite taken, bytes intact");
    check(!TakeInviteFrom(path, got), "invite is one-shot");
    std::remove((path + ".done").c_str());
  }
  // G6: responder and probe over loopback
  {
    uint8_t payload[4] = {1, 2, 3, 4};
    QosListen(0xABCDEF0123456789ull, payload, 4, 0x01 | 0x04);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    QosProbeResult pr;
    QosProbe(0x7F000001, 0xABCDEF0123456789ull, 2, &pr);
    check(pr.contacted && pr.recv >= 1 && pr.data_len == 4 && pr.data[3] == 4, "qos probe answered with the payload");
    QosProbeResult pn;
    QosProbe(0x7F000001, 0x1111ull, 1, &pn);
    check(!pn.contacted && pn.xmit >= 1, "qos probe of an unknown key unanswered");
    uint32_t st[7];
    check(QosListenStats(0xABCDEF0123456789ull, st) && st[0] == 28 && st[2] >= 1, "qos listen stats");
    QosListen(0xABCDEF0123456789ull, nullptr, 0, 0x10);
  }
  // G17: the watcher posts while the file exists, stops when it is consumed, re-arms for a new one
  {
    std::string path = "/tmp/xdr_mp_selftest_watch.bin";
    std::remove(path.c_str());
    std::atomic<int> posts{0};
    {
      InviteWatcher w(path, [&posts] { ++posts; });
      std::this_thread::sleep_for(std::chrono::milliseconds(1200));
      check(posts == 0, "watcher silent without a file");
      FILE* f = std::fopen(path.c_str(), "wb");
      uint8_t z[0x54] = {0};
      if (f) { std::fwrite(z, 1, sizeof(z), f); std::fclose(f); }
      std::this_thread::sleep_for(std::chrono::milliseconds(1300));
      check(posts >= 1, "watcher posts when the 0x54-byte file appears");
      std::remove(path.c_str());
      std::this_thread::sleep_for(std::chrono::milliseconds(1100));
      int after = posts;
      std::this_thread::sleep_for(std::chrono::milliseconds(1100));
      check(posts == after, "watcher stops posting once the file is gone");
    }
  }
  if (fails.empty()) {
    XELOGI("XDR: mp selftest {} checks PASS", checks);
  } else {
    XELOGE("XDR: mp selftest FAIL ({} checks): {}", checks, fails);
  }
}

// ---- XDR_XLOG ---------------------------------------------------------------
void XnetLog(const char* fn, const std::string& args, uint32_t ret) {
  static std::mutex m;
  static std::map<std::string, uint64_t> counts;
  std::lock_guard<std::mutex> lock(m);
  uint64_t n = ++counts[fn];
  if (n <= 50 || n == 100 || n == 1000 || n == 10000 || n == 100000) {
    XELOGI("XDR: xnet {} #{} {} ret={:08X}", fn, n, args, ret);
  }
}

bool IsPeerAddr(uint32_t ip) {
  if (IsFakeOrLocal(ip) || (ip >> 24) == 0) return false;  // first octet 0 = a secure address
  const auto& pc = Config().peer_cidrs;
  return pc.empty() || InCidrs(pc, ip);
}

void LogMessage(uint32_t app, uint32_t msg, uint32_t len, uint32_t ret) {
  static std::mutex m;
  static std::map<std::pair<uint32_t, uint32_t>, uint64_t> counts;
  static std::map<std::pair<uint32_t, uint32_t>, uint64_t> last_reported;
  static auto last_flush = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> lock(m);
  auto key = std::make_pair(app, msg);
  uint64_t n = ++counts[key];
  if (n == 1) {
    XELOGI("XDR: xmsg app={:08X} msg={:08X} len={:08X} ret={:08X}", app, msg,
           len, ret);
  }
  auto now = std::chrono::steady_clock::now();
  if (now - last_flush >= std::chrono::seconds(10)) {
    last_flush = now;
    for (auto& kv : counts) {
      uint64_t prev = last_reported[kv.first];
      if (kv.second != prev && kv.second > 1) {
        XELOGI("XDR: xmsg count app={:08X} msg={:08X} total {} (+{})",
               kv.first.first, kv.first.second, kv.second, kv.second - prev);
      }
      last_reported[kv.first] = kv.second;
    }
  }
}

}  // namespace mp
}  // namespace xdr
}  // namespace xam
}  // namespace kernel
}  // namespace xe
