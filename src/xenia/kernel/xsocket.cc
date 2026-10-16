/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "src/xenia/kernel/xsocket.h"

#include <cstring>

#include "xenia/base/platform.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/sre_wire.h"  // XeniaDestiny
#include "xenia/kernel/xam/xdr_mp.h"
#include "xenia/kernel/xam/xdr_net.h"   // XeniaDestiny
// #include "xenia/kernel/xnet.h"

#ifdef XE_PLATFORM_WIN32
// clang-format off
#include "xenia/base/platform_win.h"
#include <WS2tcpip.h>
#include <WinSock2.h>
// clang-format on
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0  // XeniaDestiny: Winsock never raises SIGPIPE
#endif
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <vector>

namespace xe {
namespace kernel {

namespace {
// XeniaDestiny (PLAN_LAUNCHER): the errors release mode reports for refused / dropped traffic.
#if XE_PLATFORM_WIN32
constexpr int kNetUnreachable = WSAENETUNREACH;
constexpr int kWouldBlock = WSAEWOULDBLOCK;
#else
constexpr int kNetUnreachable = ENETUNREACH;
constexpr int kWouldBlock = EAGAIN;
#endif
}  // namespace

XSocket::XSocket(KernelState* kernel_state)
    : XObject(kernel_state, kObjectType) {}

XSocket::XSocket(KernelState* kernel_state, uint64_t native_handle)
    : XObject(kernel_state, kObjectType), native_handle_(native_handle) {}

XSocket::~XSocket() { Close(); }

X_STATUS XSocket::Initialize(AddressFamily af, Type type, Protocol proto) {
  af_ = af;
  type_ = type;
  proto_ = proto;

  if (proto == Protocol::IPPROTO_VDP) {
    // VDP is a layer on top of UDP.
    proto = Protocol::IPPROTO_UDP;
  }

  native_handle_ = socket(af, type, proto);
  // XeniaDestiny: netlog.
  xam::xdr::Event("socket", "create")
      .Num("sock_id", handle())
      .Str("protocol", proto_ == IPPROTO_VDP ? "vdp"
                       : type == SOCK_STREAM  ? "tcp"
                                              : "udp")
      .Num("native_fd", static_cast<int64_t>(native_handle_))
      .Emit();
  if (native_handle_ == -1) {
    return X_STATUS_UNSUCCESSFUL;
  }

  return X_STATUS_SUCCESS;
}

X_STATUS XSocket::Close() {
#if XE_PLATFORM_WIN32
  int ret = closesocket(native_handle_);
#elif XE_PLATFORM_LINUX
  int ret = close(native_handle_);
#endif

  if (ret != 0) {
    return X_STATUS_UNSUCCESSFUL;
  }

  return X_STATUS_SUCCESS;
}

X_STATUS XSocket::SetOption(uint32_t level, uint32_t optname, void* optval_ptr,
                            uint32_t optlen) {
  if (level == 0xFFFF && (optname == 0x5801 || optname == 0x5802)) {
    // Disable socket encryption
    secure_ = false;
    return X_STATUS_SUCCESS;
  }

#if XE_PLATFORM_WIN32
  // XeniaDestiny (Windows port): the guest's Winsock levels and option names
  // are the host's; its values are big-endian (upstream passed them as-is).
  // 4-byte values are swapped; SO_LINGER is two 16-bit fields.
  auto* p = static_cast<const uint8_t*>(optval_ptr);
  std::vector<uint8_t> hv(p ? p : nullptr, p ? p + optlen : nullptr);
  uint32_t v32 = 0;
  if (p && optlen == 4) {
    v32 = xe::load_and_swap<uint32_t>(p);
    if (level == 0xFFFF && optname == 0x0080) {  // SO_LINGER
      uint16_t on = xe::load_and_swap<uint16_t>(p);
      uint16_t secs = xe::load_and_swap<uint16_t>(p + 2);
      std::memcpy(hv.data(), &on, 2);
      std::memcpy(hv.data() + 2, &secs, 2);
    } else {
      std::memcpy(hv.data(), &v32, 4);
    }
  }
  int ret = setsockopt(native_handle_, static_cast<int>(level),
                       static_cast<int>(optname),
                       p ? reinterpret_cast<const char*>(hv.data()) : nullptr,
                       static_cast<int>(optlen));
  int e = xam::xdr::SockErr();
  xam::xdr::Event("socket", "setsockopt")
      .Num("sock_id", handle())
      .Hex("level", level)
      .Hex("optname", optname)
      .Hex("value", v32)
      .Num("ret", ret)
      .Emit();
  xam::xdr::SetSockErr(e);
  if (ret == SOCKET_ERROR) {
    return X_STATUS_UNSUCCESSFUL;
  }
#else
  // XeniaDestiny (Linux): Winsock levels / option names and big-endian guest
  // values translated to the host's (upstream passed them through as-is).
  auto* p = static_cast<uint8_t*>(optval_ptr);
  uint32_t v32 = 0;
  if (p && optlen >= 4) {
    v32 = xe::load_and_swap<uint32_t>(p);
  } else if (p && optlen >= 1) {
    v32 = p[0];
  }
  int nlevel = -1, nopt = -1, iv = v32 != 0;
  const void* val = &iv;
  socklen_t len = sizeof(iv);
  timeval tv;
  linger lg;
  if (level == 0xFFFF) {
    nlevel = SOL_SOCKET;
    switch (optname) {
      case 0x0004: nopt = SO_REUSEADDR; break;
      case 0x0008: nopt = SO_KEEPALIVE; break;
      case 0x0020: nopt = SO_BROADCAST; break;
      case 0x0080:
        nopt = SO_LINGER;
        lg.l_onoff = p && optlen >= 4 ? xe::load_and_swap<uint16_t>(p) : 0;
        lg.l_linger = p && optlen >= 4 ? xe::load_and_swap<uint16_t>(p + 2) : 0;
        val = &lg;
        len = sizeof(lg);
        break;
      case 0xFF7F:  // SO_DONTLINGER
        nopt = SO_LINGER;
        lg.l_onoff = v32 ? 0 : 1;
        lg.l_linger = 0;
        val = &lg;
        len = sizeof(lg);
        break;
      case 0x1001: nopt = SO_SNDBUF; iv = static_cast<int>(v32); break;
      case 0x1002: nopt = SO_RCVBUF; iv = static_cast<int>(v32); break;
      case 0x1005:
      case 0x1006:
        nopt = optname == 0x1005 ? SO_SNDTIMEO : SO_RCVTIMEO;
        tv.tv_sec = v32 / 1000;
        tv.tv_usec = (v32 % 1000) * 1000;
        val = &tv;
        len = sizeof(tv);
        break;
      default: break;
    }
  } else if (level == 6 && optname == 1) {
    nlevel = IPPROTO_TCP;
    nopt = TCP_NODELAY;
  }
  if (nopt < 0) {
    // SO_EXCLUSIVEADDRUSE, IP-level and other options with no host meaning:
    // accepted, logged.
    xam::xdr::Event("socket", "setsockopt")
        .Num("sock_id", handle())
        .Hex("level", level)
        .Hex("optname", optname)
        .Hex("value", v32)
        .Str("result", "ignored")
        .Emit();
    return X_STATUS_SUCCESS;
  }
  int ret = setsockopt(native_handle_, nlevel, nopt, val, len);
  int e = xam::xdr::SockErr();
  xam::xdr::Event("socket", "setsockopt")
      .Num("sock_id", handle())
      .Hex("level", level)
      .Hex("optname", optname)
      .Hex("value", v32)
      .Num("ret", ret)
      .Emit();
  xam::xdr::SetSockErr(e);
  if (ret < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }
#endif

  // SO_BROADCAST
  if (level == 0xFFFF && optname == 0x0020) {
    broadcast_socket_ = true;
  }

  return X_STATUS_SUCCESS;
}

X_STATUS XSocket::IOControl(uint32_t cmd, uint8_t* arg_ptr) {
#ifdef XE_PLATFORM_WIN32
  // XeniaDestiny (Windows port): FIONBIO / FIONREAD with the guest's big-endian
  // values, and the mode kept in nonblocking_ (Winsock cannot report it).
  switch (cmd) {
    case 0x8004667E: {  // FIONBIO
      u_long v = arg_ptr ? xe::load_and_swap<uint32_t>(arg_ptr) : 0;
      if (ioctlsocket(native_handle_, FIONBIO, &v) != 0) {
        return X_STATUS_UNSUCCESSFUL;
      }
      nonblocking_ = v != 0;
      return X_STATUS_SUCCESS;
    }
    case 0x4004667F: {  // FIONREAD
      u_long n = 0;
      if (ioctlsocket(native_handle_, FIONREAD, &n) != 0) {
        return X_STATUS_UNSUCCESSFUL;
      }
      if (arg_ptr) {
        xe::store_and_swap<uint32_t>(arg_ptr, static_cast<uint32_t>(n));
      }
      return X_STATUS_SUCCESS;
    }
    default: {
      int ret = ioctlsocket(native_handle_, cmd, (u_long*)arg_ptr);
      if (ret < 0) {
        return X_STATUS_UNSUCCESSFUL;
      }
      return X_STATUS_SUCCESS;
    }
  }
#elif XE_PLATFORM_LINUX
  // XeniaDestiny (Linux): FIONBIO / FIONREAD (upstream always failed here, so
  // FIONBIO was never applied).
  int fd = static_cast<int>(native_handle_);
  switch (cmd) {
    case 0x8004667E: {  // FIONBIO
      uint32_t v = arg_ptr ? xe::load_and_swap<uint32_t>(arg_ptr) : 0;
      int fl = fcntl(fd, F_GETFL, 0);
      if (fl < 0 ||
          fcntl(fd, F_SETFL, v ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK)) < 0) {
        return X_STATUS_UNSUCCESSFUL;
      }
      nonblocking_ = v != 0;
      return X_STATUS_SUCCESS;
    }
    case 0x4004667F: {  // FIONREAD
      int n = 0;
      if (ioctl(fd, FIONREAD, &n) < 0) {
        return X_STATUS_UNSUCCESSFUL;
      }
      if (arg_ptr) {
        xe::store_and_swap<uint32_t>(arg_ptr, static_cast<uint32_t>(n));
      }
      return X_STATUS_SUCCESS;
    }
    default:
      xam::xdr::Event("socket", "ioctl")
          .Num("sock_id", handle())
          .Hex("cmd", cmd)
          .Str("result", "unsupported")
          .Emit();
      errno = EINVAL;
      return X_STATUS_UNSUCCESSFUL;
  }
#endif
}

X_STATUS XSocket::Connect(N_XSOCKADDR* name, int name_len) {
  // XeniaDestiny: sa_data holds the port and address in network order.
  auto* sd = reinterpret_cast<const uint8_t*>(name->sa_data);
  remote_port_ = static_cast<uint16_t>((sd[0] << 8) | sd[1]);
  remote_ip_ = (uint32_t(sd[2]) << 24) | (uint32_t(sd[3]) << 16) |
               (uint32_t(sd[4]) << 8) | sd[5];
  if (xam::xdr::Config().mp) {  // XeniaDestiny (PLAN_MP360): secure -> real peer address
    remote_ip_ = xam::xdr::mp::MapOutgoing(remote_ip_);
  }
  std::string host = xam::xdr::HostForIp(remote_ip_);
  if (name->address_family == AF_INET && xam::xdr::ShouldFunnel(remote_ip_)) {
    int err = 0;
    if (type_ == SOCK_STREAM) {
      err = xam::xdr::FunnelTcpConnect(native_handle_, nonblocking_,
                                       remote_ip_, remote_port_, host,
                                       static_cast<int>(handle()));
    } else {
      sockaddr_in sa;
      xam::xdr::StubUdpAddr(&sa);
      err = connect(native_handle_, reinterpret_cast<sockaddr*>(&sa),
                    sizeof(sa)) < 0
                ? xam::xdr::SockErr()
                : 0;
      udp_funnel_peer_ = !err;
    }
    xam::xdr::Event("socket", "connect")
        .Num("sock_id", handle())
        .Str("protocol", type_ == SOCK_STREAM ? "tcp" : "udp")
        .Str("remote_ip", xam::xdr::IpToString(remote_ip_))
        .Num("remote_port", remote_port_)
        .Str("host", host)
        .Bool("redirected", true)
        .Num("ret", err ? -1 : 0)
        .Num("errno", err)
        .Emit();
    if (err) {
      xam::xdr::SetSockErr(err);
      return X_STATUS_UNSUCCESSFUL;
    }
    return X_STATUS_SUCCESS;
  }
  if (xam::xdr::Config().release) {  // XeniaDestiny (PLAN_LAUNCHER): fail-closed, nothing goes direct
    xam::xdr::Event("socket", "connect")
        .Num("sock_id", handle())
        .Str("remote_ip", xam::xdr::IpToString(remote_ip_))
        .Num("remote_port", remote_port_)
        .Bool("refused", true)
        .Emit();
    xam::xdr::SetSockErr(kNetUnreachable);
    return X_STATUS_UNSUCCESSFUL;
  }
  int ret = connect(native_handle_, (sockaddr*)name, name_len);
  int e = ret < 0 ? xam::xdr::SockErr() : 0;
  xam::xdr::Event("socket", "connect")
      .Num("sock_id", handle())
      .Str("protocol", type_ == SOCK_STREAM ? "tcp" : "udp")
      .Str("remote_ip", xam::xdr::IpToString(remote_ip_))
      .Num("remote_port", remote_port_)
      .Str("host", host)
      .Bool("redirected", false)
      .Num("ret", ret)
      .Num("errno", e)
      .Emit();
  xam::xdr::SetSockErr(e);
  if (ret < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }

  return X_STATUS_SUCCESS;
}

X_STATUS XSocket::Bind(N_XSOCKADDR_IN* name, int name_len) {
  // XeniaDestiny (PLAN_LAUNCHER): release mode binds every guest socket on 127.0.0.1 only; a UDP port X
  // becomes XDR_UDP_PORT_BASE + X (the launcher's edge maps it back), TCP and port 0 get an ephemeral port.
  sockaddr_in rel;
  int ret = xam::xdr::ReleaseBindAddr(type_ != SOCK_STREAM, name->sin_port, &rel)
                ? bind(native_handle_, reinterpret_cast<sockaddr*>(&rel), sizeof(rel))
                : bind(native_handle_, (sockaddr*)name, name_len);
  int e = ret < 0 ? xam::xdr::SockErr() : 0;
  xam::xdr::Event("socket", "bind")  // XeniaDestiny: netlog
      .Num("sock_id", handle())
      .Str("local_ip", xam::xdr::IpToString(name->sin_addr))
      .Num("local_port", name->sin_port)
      .Num("ret", ret)
      .Num("errno", e)
      .Emit();
  xam::xdr::SetSockErr(e);
  if (ret < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }

  bound_ = true;
  bound_port_ = name->sin_port;

  return X_STATUS_SUCCESS;
}

X_STATUS XSocket::Listen(int backlog) {
  int ret = listen(native_handle_, backlog);
  if (ret < 0) {
    return X_STATUS_UNSUCCESSFUL;
  }

  return X_STATUS_SUCCESS;
}

object_ref<XSocket> XSocket::Accept(N_XSOCKADDR* name, int* name_len) {
  sockaddr n_sockaddr;
  socklen_t n_name_len = sizeof(sockaddr);
  uintptr_t ret = accept(native_handle_, &n_sockaddr, &n_name_len);
  if (ret == -1) {
    std::memset(name, 0, *name_len);
    *name_len = 0;
    return nullptr;
  }

  std::memcpy(name, &n_sockaddr, n_name_len);
  *name_len = n_name_len;

  // Create a kernel object to represent the new socket, and copy parameters
  // over.
  auto socket = object_ref<XSocket>(new XSocket(kernel_state_, ret));
  socket->af_ = af_;
  socket->type_ = type_;
  socket->proto_ = proto_;

  return socket;
}

int XSocket::Shutdown(int how) { return shutdown(native_handle_, how); }

// XeniaDestiny: logs data, MSG_NOSIGNAL on send, SRU1 framing for funnelled
// UDP, and the byte-order fixes in SendTo/RecvFrom (upstream wrote host-order
// ports/addresses into the native sockaddr, and reported the source port
// byte-swapped).
int XSocket::Recv(uint8_t* buf, uint32_t buf_len, uint32_t flags) {
  if (udp_funnel_peer_) {
    std::vector<uint8_t> tmp(buf_len + server_re::wire::udp_max_header);
    int ret = recv(native_handle_, reinterpret_cast<char*>(tmp.data()),
                   static_cast<int>(tmp.size()), flags);
    if (ret <= 0) return ret;
    unsigned char ip[4];
    uint16_t port;
    size_t off = server_re::wire::udp_decap(tmp.data(), ret, ip, port);
    size_t n = std::min<size_t>(ret - off, buf_len);
    std::memcpy(buf, tmp.data() + off, n);
    xam::xdr::Event("socket", "recv")
        .Num("sock_id", handle())
        .Str("protocol", "udp")
        .Data(buf, n)
        .Emit();
    return static_cast<int>(n);
  }
  int ret = recv(native_handle_, reinterpret_cast<char*>(buf), buf_len, flags);
  int e = xam::xdr::SockErr();
  if (ret > 0 || (ret < 0 && !xam::xdr::SockErrWouldBlock(e))) {
    xam::xdr::Event ev("socket", "recv");
    ev.Num("sock_id", handle()).Num("ret", ret);
    if (ret > 0) ev.Data(buf, ret); else ev.Num("errno", e);
    ev.Emit();
  } else if (ret == 0) {
    xam::xdr::Event("socket", "recv").Num("sock_id", handle()).Num("ret", 0).Emit();
  }
  xam::xdr::SetSockErr(e);
  return ret;
}

int XSocket::RecvFrom(uint8_t* buf, uint32_t buf_len, uint32_t flags,
                      N_XSOCKADDR_IN* from, uint32_t* from_len) {
  // Pop from secure packets first
  // TODO(DrChat): Enable when I commit XNet
  /*
  {
    std::lock_guard<std::mutex> lock(incoming_packet_mutex_);
    if (incoming_packets_.size()) {
      packet* pkt = (packet*)incoming_packets_.front();
      int data_len = pkt->data_len;
      std::memcpy(buf, pkt->data, std::min((uint32_t)pkt->data_len, buf_len));

      from->sin_family = 2;
      from->sin_addr = pkt->src_ip;
      from->sin_port = pkt->src_port;

      incoming_packets_.pop();
      uint8_t* pkt_ui8 = (uint8_t*)pkt;
      delete[] pkt_ui8;

      return data_len;
    }
  }
  */

  sockaddr_in nfrom;
  std::memset(&nfrom, 0, sizeof(nfrom));
  socklen_t nfromlen = sizeof(sockaddr_in);
  const bool stub = xam::xdr::Config().stub;
  std::vector<uint8_t> tmp;
  uint8_t* rbuf = buf;
  size_t rlen = buf_len;
  if (stub) {
    tmp.resize(buf_len + server_re::wire::udp_max_header);
    rbuf = tmp.data();
    rlen = tmp.size();
  }
  int ret;
  int e;
  for (;;) {
    nfromlen = sizeof(sockaddr_in);
    ret = recvfrom(native_handle_, reinterpret_cast<char*>(rbuf), static_cast<int>(rlen), flags,
                   (sockaddr*)&nfrom, &nfromlen);
    e = xam::xdr::SockErr();
    // XeniaDestiny (PLAN_LAUNCHER): release mode takes datagrams from the stub (the launcher's edge) only.
    if (ret >= 0 && xam::xdr::Config().release && !xam::xdr::FromStub(&nfrom)) {
      if (nonblocking_) {
        ret = -1;
        e = kWouldBlock;
        break;
      }
      continue;
    }
    break;
  }
  uint32_t src_ip = ntohl(nfrom.sin_addr.s_addr);
  uint16_t src_port = ntohs(nfrom.sin_port);
  if (stub && ret > 0) {
    sockaddr_in stub_sa;
    xam::xdr::StubUdpAddr(&stub_sa);
    size_t off = 0;
    unsigned char ip[4];
    uint16_t port = 0;
    if (nfrom.sin_addr.s_addr == stub_sa.sin_addr.s_addr &&
        nfrom.sin_port == stub_sa.sin_port) {
      off = server_re::wire::udp_decap(rbuf, ret, ip, port);
    }
    if (off) {
      src_ip = (uint32_t(ip[0]) << 24) | (uint32_t(ip[1]) << 16) |
               (uint32_t(ip[2]) << 8) | ip[3];
      src_port = port;
    }
    size_t n = std::min<size_t>(ret - off, buf_len);
    std::memcpy(buf, rbuf + off, n);
    ret = static_cast<int>(n);
  }
  if (ret >= 0 || !xam::xdr::SockErrWouldBlock(e)) {
    xam::xdr::Event ev("socket", "recvfrom");
    ev.Num("sock_id", handle())
        .Str("remote_ip", xam::xdr::IpToString(src_ip))
        .Num("remote_port", src_port)
        .Num("ret", ret);
    if (ret > 0) ev.Data(buf, ret); else ev.Num("errno", e);
    ev.Emit();
  }
  if (from) {
    if (ret > 0 && xam::xdr::Config().mp) {  // XeniaDestiny (PLAN_MP360): real peer -> secure address
      src_ip = xam::xdr::mp::MapIncoming(src_ip);
    }
    from->sin_family = AF_INET;
    from->sin_addr = src_ip;
    from->sin_port = src_port;
    std::memset(from->x_sin_zero, 0, sizeof(from->x_sin_zero));
  }

  if (from_len) {
    *from_len = nfromlen;
  }

  xam::xdr::SetSockErr(e);
  return ret;
}

int XSocket::Send(const uint8_t* buf, uint32_t buf_len, uint32_t flags) {
  if (udp_funnel_peer_) {
    unsigned char ip[4] = {static_cast<unsigned char>(remote_ip_ >> 24),
                           static_cast<unsigned char>(remote_ip_ >> 16),
                           static_cast<unsigned char>(remote_ip_ >> 8),
                           static_cast<unsigned char>(remote_ip_)};
    std::vector<uint8_t> pkt;
    server_re::wire::udp_encap(pkt, ip, remote_port_,
                               static_cast<uint16_t>(handle()),
                               xam::xdr::HostForIp(remote_ip_), buf, buf_len);
    int ret = send(native_handle_, reinterpret_cast<const char*>(pkt.data()),
                   static_cast<int>(pkt.size()), flags | MSG_NOSIGNAL);
    xam::xdr::Event("socket", "send")
        .Num("sock_id", handle())
        .Str("protocol", "udp")
        .Num("ret", ret)
        .Data(buf, buf_len)
        .Emit();
    return ret < 0 ? ret : static_cast<int>(buf_len);
  }
  int ret = send(native_handle_, reinterpret_cast<const char*>(buf), buf_len,
                 flags | MSG_NOSIGNAL);
  int e = xam::xdr::SockErr();
  xam::xdr::Event ev("socket", "send");
  ev.Num("sock_id", handle()).Num("ret", ret).Data(buf, buf_len);
  if (ret < 0) ev.Num("errno", e);
  ev.Emit();
  xam::xdr::SetSockErr(e);
  return ret;
}

int XSocket::SendTo(uint8_t* buf, uint32_t buf_len, uint32_t flags,
                    N_XSOCKADDR_IN* to, uint32_t to_len) {
  // Send 2 copies of the packet: One to XNet (for network security) and an
  // unencrypted copy for other Xenia hosts.
  // TODO(DrChat): Enable when I commit XNet.
  /*
  auto xam = kernel_state()->GetKernelModule<xam::XamModule>("xam.xex");
  auto xnet = xam->xnet();
  if (xnet) {
    xnet->SendPacket(this, to, buf, buf_len);
  }
  */

  if (!to && udp_funnel_peer_) {
    return Send(buf, buf_len, flags);
  }
  sockaddr_in nto;
  std::memset(&nto, 0, sizeof(nto));
  uint32_t ip = 0;
  uint16_t port = 0;
  if (to) {
    ip = to->sin_addr;
    port = to->sin_port;
    if (xam::xdr::Config().mp) {  // XeniaDestiny (PLAN_MP360): secure -> real peer address
      ip = xam::xdr::mp::MapOutgoing(ip);
    }
    nto.sin_addr.s_addr = htonl(ip);
    nto.sin_family = AF_INET;
    nto.sin_port = htons(port);
  }
  std::string host = xam::xdr::HostForIp(ip);
  int ret;
  bool redirected = false;
  if (to && xam::xdr::ShouldFunnel(ip)) {
    unsigned char ipb[4] = {static_cast<unsigned char>(ip >> 24),
                            static_cast<unsigned char>(ip >> 16),
                            static_cast<unsigned char>(ip >> 8),
                            static_cast<unsigned char>(ip)};
    std::vector<uint8_t> pkt;
    server_re::wire::udp_encap(pkt, ipb, port, static_cast<uint16_t>(handle()),
                               host, buf, buf_len);
    sockaddr_in sa;
    xam::xdr::StubUdpAddr(&sa);
    ret = sendto(native_handle_, reinterpret_cast<char*>(pkt.data()),
                 static_cast<int>(pkt.size()), flags | MSG_NOSIGNAL, (sockaddr*)&sa, sizeof(sa));
    if (ret >= 0) ret = static_cast<int>(buf_len);
    redirected = true;
  } else if (xam::xdr::Config().release) {  // XeniaDestiny (PLAN_LAUNCHER): fail-closed
    ret = -1;
    xam::xdr::SetSockErr(kNetUnreachable);
  } else {
    ret = sendto(native_handle_, reinterpret_cast<char*>(buf), buf_len,
                 flags | MSG_NOSIGNAL, to ? (sockaddr*)&nto : nullptr,
                 to ? sizeof(nto) : 0);
  }
  int e = xam::xdr::SockErr();
  xam::xdr::Event ev("socket", "sendto");
  ev.Num("sock_id", handle())
      .Str("protocol", proto_ == IPPROTO_VDP ? "vdp" : "udp")
      .Str("remote_ip", xam::xdr::IpToString(ip))
      .Num("remote_port", port)
      .Str("host", host)
      .Bool("redirected", redirected)
      .Num("ret", ret)
      .Data(buf, buf_len);
  if (ret < 0) ev.Num("errno", e);
  ev.Emit();
  xam::xdr::SetSockErr(e);
  return ret;
}

bool XSocket::QueuePacket(uint32_t src_ip, uint16_t src_port,
                          const uint8_t* buf, size_t len) {
  packet* pkt = reinterpret_cast<packet*>(new uint8_t[sizeof(packet) + len]);
  pkt->src_ip = src_ip;
  pkt->src_port = src_port;

  pkt->data_len = (uint16_t)len;
  std::memcpy(pkt->data, buf, len);

  std::lock_guard<std::mutex> lock(incoming_packet_mutex_);
  incoming_packets_.push((uint8_t*)pkt);

  // TODO: Limit on number of incoming packets?
  return true;
}

}  // namespace kernel
}  // namespace xe