/**
 ******************************************************************************
 * XeniaDestiny: network plumbing for the Destiny localhost-server effort.    *
 ******************************************************************************
 * Everything here is driven by environment variables and is inert unless    *
 * they are set (upstream behaviour is kept otherwise):                       *
 *   XDR_SRE_STUB=1        funnel every non-loopback TCP connect / UDP        *
 *                         datagram to the local server (SRE1/SRU1 wire       *
 *                         format, sre_wire.h = rpcs3/Emu/NP/ServerRE copy)   *
 *   XDR_STUB_ADDR, XDR_STUB_TCP_PORT, XDR_STUB_UDP_PORT (127.0.0.1, 18080)   *
 *   XDR_REDIRECT_LOOPBACK=1  also funnel 127/8 destinations                  *
 *   XDR_NETLOG=<file>     JSONL event log (ServerRE event keys)              *
 *   XDR_NETLOG_MAX=<n>    data_hex cap in bytes (512)                        *
 *   XDR_NET_LINK=1        Ethernet link up, XNADDR static/gateway/dns        *
 *   XDR_LIVE=1            signed in to Live: online XUID, privileges, Gold,  *
 *                         XAuth, Live hive, title servers (LSP)              *
 *   XDR_XNADDR_IP=a.b.c.d console IP in XNADDR (10.77.88.2)                  *
 *   XDR_GAMERTAG=<name>   gamertag of user 0 (XDRGuardian)                   *
 *   XDR_XAUTH=0           XampXAuthStartup fails (no-token fallback test)    *
 *   XDR_LSP_SERVERS=ip|info;ip|info  title servers (default 198.18.1.1 with  *
 *                         ttl,usr,shr,upl,web,prs,std,dbg,bap,dwl)           *
 *   XDR_XHTTP=0           leave XHttp unimplemented (undefined externs)      *
 * Multiplayer (PLAN_MP360; all unset = unchanged behaviour):                 *
 *   XDR_XUID=<16 hex>     user 0's XUID (0009...); also switches on the      *
 *                         per-console identity derived from XDR_XNADDR_IP    *
 *                         (MAC, abOnline, XNKID/key from the XUID) and the   *
 *                         peer / QoS exports. XDR_MP=1 switches them on      *
 *                         without an XUID.                                   *
 *   XDR_REDIRECT_ONLY=<CIDR,...>  stub mode funnels only these ranges        *
 *   XDR_PEER_CIDRS=<CIDR,...>  only these addresses count as peers (default any)*
 *   XDR_INVITE_FILE=<path>  one 0x54-byte XINVITE_INFO answered once to      *
 *                         XLiveBase 0x58023 (then renamed <path>.done)       *
 *   XDR_XLOG=1            info-level log of XGI / XLiveBase / XAM messages   *
 * Release mode (PLAN_LAUNCHER section 4; the launcher sets it):               *
 *   XDR_RELEASE=1         fail-closed: stub on, every destination but 0.0.0.0 *
 *                         through the funnel (127/8 too, XDR_REDIRECT_ONLY    *
 *                         ignored), guest sockets bound on 127.0.0.1 only,    *
 *                         QoS over the funnel, datagrams from anything but    *
 *                         the stub dropped                                    *
 *   XDR_UDP_PORT_BASE=<n> release: a guest UDP bind to port X binds the host  *
 *                         socket to 127.0.0.1:(n + X) (0: X itself)           *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_XDR_NET_H_
#define XENIA_KERNEL_XAM_XDR_NET_H_

#include <cstddef>
#include <cstdint>
#include <string>

#include "xenia/base/platform.h"
#include <string_view>
#include <utility>
#include <vector>

namespace xe {
namespace kernel {
namespace xam {
namespace xdr {

struct LspServer {
  uint32_t ip;  // host order
  std::string info;
};

struct NetConfig {
  bool stub = false;
  std::string stub_addr = "127.0.0.1";
  uint16_t tcp_port = 18080;
  uint16_t udp_port = 18080;
  bool redirect_loopback = false;
  bool link = false;
  bool live = false;
  bool xauth = true;
  bool xhttp = true;
  uint32_t xnaddr_ip = 0x0A4D5802;  // 10.77.88.2, host order
  std::string gamertag = "XDRGuardian";
  std::string pokes;
  std::vector<LspServer> lsp;
  size_t netlog_max = 512;
  // XeniaDestiny (PLAN_MP360):
  bool xuid_set = false;
  uint64_t xuid = 0;
  bool mp = false;  // per-console identity + peer / QoS exports
  std::vector<std::pair<uint32_t, uint32_t>> redirect_only;  // (net, mask), host order
  std::string invite_file;
  std::vector<std::pair<uint32_t, uint32_t>> peer_cidrs;  // XDR_PEER_CIDRS (empty = any real address)
  bool xlog = false;
  uint32_t stub_ip = 0;  // stub_addr as host-order IP (0 when unset)
  // XeniaDestiny (PLAN_LAUNCHER): release mode.
  bool release = false;
  uint16_t udp_port_base = 0;
};

const NetConfig& Config();

// Fake-IP table (host order). Host names given to Xenia (XHttpConnect) get 198.18.0.N;
// LSP title servers are registered under their ip with the name "lsp".
uint32_t FakeIpForHost(const std::string& host);
std::string HostForIp(uint32_t ip);
void RegisterIpName(uint32_t ip, const std::string& name);
std::string IpToString(uint32_t ip);

bool ShouldFunnel(uint32_t ip);
// Host sockets on both platforms (Windows port, PLAN_RELEASE R1): a Linux fd or a Winsock SOCKET. The
// helpers read and set errno on Linux and the thread's WSA error on Windows, so callers need no
// platform branches.
#if XE_PLATFORM_WIN32
using SockFd = std::uintptr_t;  // SOCKET
#else
using SockFd = int;
#endif
inline constexpr SockFd kNoSock = static_cast<SockFd>(-1);  // -1 / INVALID_SOCKET
int SockErr();                                   // errno / WSAGetLastError()
void SetSockErr(int e);                          // errno = e / WSASetLastError(e)
uint32_t LastWsaError(bool in_connect = false);  // the guest's WSA code for SockErr()
bool SockErrInterrupted(int e);                  // EINTR / WSAEINTR
bool SockErrWouldBlock(int e);                   // EAGAIN / WSAEWOULDBLOCK
bool SockErrTimedOut(int e);  // EAGAIN, ETIMEDOUT / WSAEWOULDBLOCK, WSAETIMEDOUT
int64_t SockSend(SockFd fd, const void* data, size_t len);  // never raises SIGPIPE
int64_t SockRecv(SockFd fd, void* data, size_t len);
int SockSetRecvTimeout(SockFd fd, int seconds);
int SockClose(SockFd fd);

// Connects fd to the stub's TCP port with the fd temporarily in blocking mode and writes the SRE1
// preamble; the fd's mode is restored. nonblocking: its mode now (XSocket::nonblocking_; Windows
// cannot read it back, Linux reads the flags). Returns 0 or an error (errno / WSA code).
int FunnelTcpConnect(uint64_t fd, bool nonblocking, uint32_t orig_ip, uint16_t orig_port,
                     const std::string& host, int sock_id);
// New blocking TCP socket to the stub with the preamble written, or kNoSock (the error in *err).
SockFd FunnelTcpOpen(uint32_t orig_ip, uint16_t orig_port, const std::string& host, int id,
                     int* err = nullptr);
// Fills a sockaddr_in for the stub's UDP port (returns false when stub mode is off).
bool StubUdpAddr(void* sockaddr_in_out);
// Release mode: the host address a guest bind maps to (127.0.0.1, port XDR_UDP_PORT_BASE + guest port for
// UDP with a port, else 0). Fills a sockaddr_in; returns false when release mode is off.
bool ReleaseBindAddr(bool udp, uint16_t guest_port, void* sockaddr_in_out);
// Release mode: true when a datagram's host source is the stub (anything else is dropped).
bool FromStub(const void* sockaddr_in_from);

// XDR_POKE=addr:size:expected:value[,...] (hex; size 1, 2 or 4; big-endian guest values): guest
// data/code writes applied once when the title module is launched, each only if the current value
// equals <expected> (otherwise refused and logged). translate maps a guest address to host memory.
void ApplyPokes(uint8_t* (*translate)(void* ctx, uint32_t addr), void* ctx);

// errno -> Winsock error (WSAEWOULDBLOCK 10035 ...). in_connect maps EINPROGRESS to 10035.
uint32_t ErrnoToWsa(int e, bool in_connect = false);

// JSONL netlog. Inert unless XDR_NETLOG is set.
bool NetlogEnabled();
class Event {
 public:
  Event(const char* type, const char* op);
  Event& Str(const char* key, std::string_view v);
  Event& Num(const char* key, int64_t v);
  Event& Hex(const char* key, uint64_t v);
  Event& Bool(const char* key, bool v);
  Event& Data(const void* p, size_t n);  // "len" + capped "data_hex"
  Event& DataKey(const char* key, const void* p, size_t n);  // capped hex under <key>
  void Emit();

 private:
  std::string s_;
  bool on_;
};

}  // namespace xdr
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_XDR_NET_H_
