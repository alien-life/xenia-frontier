/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <cstring>
#include <algorithm>  // XeniaDestiny (XNetRandom)
#include <atomic>     // XeniaDestiny
#include <cstdlib>    // XeniaDestiny
#include <mutex>      // XeniaDestiny
#include <random>     // XeniaDestiny

#include "xenia/base/clock.h"
#include "xenia/base/logging.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xam/xdr_net.h"  // XeniaDestiny
#include "xenia/kernel/xboxkrnl/xboxkrnl_error.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_threading.h"
#include "xenia/kernel/xevent.h"
#include "xenia/kernel/xsocket.h"
#include "xenia/kernel/xthread.h"
#include "xenia/xbox.h"
#include "xenia/kernel/xam/xdr_mp.h"  // XeniaDestiny (PLAN_MP360)
#include "third_party/fmt/include/fmt/format.h"
#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#ifdef XE_PLATFORM_WIN32
// NOTE: must be included last as it expects windows.h to already be included.
#define _WINSOCK_DEPRECATED_NO_WARNINGS  // inet_addr
#include <winsock2.h>                    // NOLINT(build/include_order)
#elif XE_PLATFORM_LINUX
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <sys/socket.h>
#include <errno.h>  // XeniaDestiny
#endif

namespace xe {
namespace kernel {
namespace xam {

// https://github.com/G91/TitanOffLine/blob/1e692d9bb9dfac386d08045ccdadf4ae3227bb5e/xkelib/xam/xamNet.h
enum {
  XNCALLER_INVALID = 0x0,
  XNCALLER_TITLE = 0x1,
  XNCALLER_SYSAPP = 0x2,
  XNCALLER_XBDM = 0x3,
  XNCALLER_TEST = 0x4,
  NUM_XNCALLER_TYPES = 0x4,
};

// https://github.com/pmrowla/hl2sdk-csgo/blob/master/common/xbox/xboxstubs.h
typedef struct {
  // FYI: IN_ADDR should be in network-byte order.
  in_addr ina;                   // IP address (zero if not static/DHCP)
  in_addr inaOnline;             // Online IP address (zero if not online)
  xe::be<uint16_t> wPortOnline;  // Online port
  uint8_t abEnet[6];             // Ethernet MAC address
  uint8_t abOnline[20];          // Online identification
} XNADDR;

typedef struct {
  xe::be<int32_t> status;
  xe::be<uint32_t> cina;
  in_addr aina[8];
} XNDNS;

typedef struct {
  uint8_t flags;
  uint8_t reserved;
  xe::be<uint16_t> probes_xmit;
  xe::be<uint16_t> probes_recv;
  xe::be<uint16_t> data_len;
  xe::be<uint32_t> data_ptr;
  xe::be<uint16_t> rtt_min_in_msecs;
  xe::be<uint16_t> rtt_med_in_msecs;
  xe::be<uint32_t> up_bits_per_sec;
  xe::be<uint32_t> down_bits_per_sec;
} XNQOSINFO;

typedef struct {
  xe::be<uint32_t> count;
  xe::be<uint32_t> count_pending;
  XNQOSINFO info[1];
} XNQOS;

struct Xsockaddr_t {
  xe::be<uint16_t> sa_family;
  char sa_data[14];
};

struct X_WSADATA {
  xe::be<uint16_t> version;
  xe::be<uint16_t> version_high;
  char description[256 + 1];
  char system_status[128 + 1];
  xe::be<uint16_t> max_sockets;
  xe::be<uint16_t> max_udpdg;
  xe::be<uint32_t> vendor_info_ptr;
};

struct XWSABUF {
  xe::be<uint32_t> len;
  xe::be<uint32_t> buf_ptr;
};

struct XWSAOVERLAPPED {
  xe::be<uint32_t> internal;
  xe::be<uint32_t> internal_high;
  union {
    struct {
      xe::be<uint32_t> low;
      xe::be<uint32_t> high;
    } offset;  // must be named to avoid GCC error
    xe::be<uint32_t> pointer;
  };
  xe::be<uint32_t> event_handle;
};

void LoadSockaddr(const uint8_t* ptr, sockaddr* out_addr) {
  out_addr->sa_family = xe::load_and_swap<uint16_t>(ptr + 0);
  switch (out_addr->sa_family) {
    case AF_INET: {
      auto in_addr = reinterpret_cast<sockaddr_in*>(out_addr);
      in_addr->sin_port = xe::load_and_swap<uint16_t>(ptr + 2);
      // Maybe? Depends on type.
      in_addr->sin_addr.s_addr = *(uint32_t*)(ptr + 4);
      break;
    }
    default:
      assert_unhandled_case(out_addr->sa_family);
      break;
  }
}

void StoreSockaddr(const sockaddr& addr, uint8_t* ptr) {
  switch (addr.sa_family) {
    case AF_UNSPEC:
      std::memset(ptr, 0, sizeof(addr));
      break;
    case AF_INET: {
      auto& in_addr = reinterpret_cast<const sockaddr_in&>(addr);
      xe::store_and_swap<uint16_t>(ptr + 0, in_addr.sin_family);
      xe::store_and_swap<uint16_t>(ptr + 2, in_addr.sin_port);
      // Maybe? Depends on type.
      xe::store_and_swap<uint32_t>(ptr + 4, in_addr.sin_addr.s_addr);
      break;
    }
    default:
      assert_unhandled_case(addr.sa_family);
      break;
  }
}

// https://github.com/joolswills/mameox/blob/master/MAMEoX/Sources/xbox_Network.cpp#L136
struct XNetStartupParams {
  uint8_t cfgSizeOfStruct;
  uint8_t cfgFlags;
  uint8_t cfgSockMaxDgramSockets;
  uint8_t cfgSockMaxStreamSockets;
  uint8_t cfgSockDefaultRecvBufsizeInK;
  uint8_t cfgSockDefaultSendBufsizeInK;
  uint8_t cfgKeyRegMax;
  uint8_t cfgSecRegMax;
  uint8_t cfgQosDataLimitDiv4;
  uint8_t cfgQosProbeTimeoutInSeconds;
  uint8_t cfgQosProbeRetries;
  uint8_t cfgQosSrvMaxSimultaneousResponses;
  uint8_t cfgQosPairWaitTimeInSeconds;
};

XNetStartupParams xnet_startup_params = {0};

dword_result_t NetDll_XNetStartup_entry(dword_t caller,
                                        pointer_t<XNetStartupParams> params) {
  if (params) {
    assert_true(params->cfgSizeOfStruct == sizeof(XNetStartupParams));
    std::memcpy(&xnet_startup_params, params, sizeof(XNetStartupParams));
  }

  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");

  /*
  if (!xam->xnet()) {
    auto xnet = new XNet(kernel_state());
    xnet->Initialize();

    xam->set_xnet(xnet);
  }
  */

  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetStartup, kNetworking, kImplemented);

dword_result_t NetDll_XNetCleanup_entry(dword_t caller, lpvoid_t params) {
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  // auto xnet = xam->xnet();
  // xam->set_xnet(nullptr);

  // TODO: Shut down and delete.
  // delete xnet;

  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetCleanup, kNetworking, kImplemented);

dword_result_t NetDll_XNetGetOpt_entry(dword_t one, dword_t option_id,
                                       lpvoid_t buffer_ptr,
                                       lpdword_t buffer_size) {
  assert_true(one == 1);
  switch (option_id) {
    case 1:
      if (*buffer_size < sizeof(XNetStartupParams)) {
        *buffer_size = sizeof(XNetStartupParams);
        return 0x2738;  // WSAEMSGSIZE
      }
      std::memcpy(buffer_ptr, &xnet_startup_params, sizeof(XNetStartupParams));
      return 0;
    default:
      XELOGE("NetDll_XNetGetOpt: option {} unimplemented", option_id);
      return 0x2726;  // WSAEINVAL
  }
}
DECLARE_XAM_EXPORT1(NetDll_XNetGetOpt, kNetworking, kSketchy);

dword_result_t NetDll_XNetRandom_entry(dword_t caller, lpvoid_t buffer_ptr,
                                       dword_t length) {
  // XeniaDestiny: real random bytes. Upstream filled 0xBB, so every game start got the same random seed
  // (game options +4, 0x8333CF98 = 0xBBBBBBBB): Destiny's data arrays re-initialised their handle salts to the
  // same values, a stale presentation handle from character creation resolved again in the world load, and
  // connect state 0x22 (physics_join) never ended (FINDINGS X86/X87). XDR_XNETRANDOM_CONST=1 restores upstream.
  static const bool const_fill = [] {
    const char* v = std::getenv("XDR_XNETRANDOM_CONST");
    return v && v[0] == '1';
  }();
  if (const_fill) {
    std::memset(buffer_ptr, 0xBB, length);
    return 0;
  }
  static std::mutex rng_mutex;
  static std::mt19937_64 rng{[] {
    std::random_device rd;
    return (uint64_t(rd()) << 32) ^ rd();
  }()};
  uint8_t* out = buffer_ptr.as<uint8_t*>();
  {
    std::lock_guard<std::mutex> lock(rng_mutex);
    for (uint32_t i = 0; i < length; i += 8) {
      uint64_t r = rng();
      std::memcpy(out + i, &r, std::min<uint32_t>(8, length - i));
    }
  }
  static std::atomic<int> logged{0};
  if (xdr::NetlogEnabled() && logged.fetch_add(1) < 50) {
    xdr::Event("xnet", "XNetRandom").Num("len", length).Emit();
  }
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetRandom, kNetworking, kStub);

dword_result_t NetDll_WSAStartup_entry(dword_t caller, word_t version,
                                       pointer_t<X_WSADATA> data_ptr) {
// TODO(benvanik): abstraction layer needed.
#ifdef XE_PLATFORM_WIN32
  WSADATA wsaData;
  ZeroMemory(&wsaData, sizeof(WSADATA));
  int ret = WSAStartup(version, &wsaData);

  auto data_out = kernel_state()->memory()->TranslateVirtual(data_ptr);

  if (data_ptr) {
    data_ptr->version = wsaData.wVersion;
    data_ptr->version_high = wsaData.wHighVersion;
    std::memcpy(&data_ptr->description, wsaData.szDescription, 0x100);
    std::memcpy(&data_ptr->system_status, wsaData.szSystemStatus, 0x80);
    data_ptr->max_sockets = wsaData.iMaxSockets;
    data_ptr->max_udpdg = wsaData.iMaxUdpDg;

    // Some games (5841099F) want this value round-tripped - they'll compare if
    // it changes and bugcheck if it does.
    uint32_t vendor_ptr = xe::load_and_swap<uint32_t>(data_out + 0x190);
    xe::store_and_swap<uint32_t>(data_out + 0x190, vendor_ptr);
  }
#else
  int ret = 0;
  if (data_ptr) {
    // Guess these values!
    data_ptr->version = version.value();
    data_ptr->description[0] = '\0';
    data_ptr->system_status[0] = '\0';
    data_ptr->max_sockets = 100;
    data_ptr->max_udpdg = 1024;
  }
#endif

  // DEBUG
  /*
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  if (!xam->xnet()) {
    auto xnet = new XNet(kernel_state());
    xnet->Initialize();

    xam->set_xnet(xnet);
  }
  */

  return ret;
}
DECLARE_XAM_EXPORT1(NetDll_WSAStartup, kNetworking, kImplemented);

dword_result_t NetDll_WSACleanup_entry(dword_t caller) {
  // This does nothing. Xenia needs WSA running.
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_WSACleanup, kNetworking, kImplemented);

dword_result_t NetDll_WSAGetLastError_entry() {
  return XThread::GetLastError();
}
DECLARE_XAM_EXPORT1(NetDll_WSAGetLastError, kNetworking, kImplemented);

dword_result_t NetDll_WSARecvFrom_entry(
    dword_t caller, dword_t socket, pointer_t<XWSABUF> buffers_ptr,
    dword_t buffer_count, lpdword_t num_bytes_recv, lpdword_t flags_ptr,
    pointer_t<XSOCKADDR_IN> from_addr, pointer_t<XWSAOVERLAPPED> overlapped_ptr,
    lpvoid_t completion_routine_ptr) {
  if (overlapped_ptr) {
    // auto evt = kernel_state()->object_table()->LookupObject<XEvent>(
    //    overlapped_ptr->event_handle);

    // if (evt) {
    //  //evt->Set(0, false);
    //}
  }

  // we're not going to be receiving packets any time soon
  // return error so we don't wait on that - Cancerous
  return -1;
}
DECLARE_XAM_EXPORT2(NetDll_WSARecvFrom, kNetworking, kStub, kHighFrequency);

// If the socket is a VDP socket, buffer 0 is the game data length, and buffer 1
// is the unencrypted game data.
dword_result_t NetDll_WSASendTo_entry(
    dword_t caller, dword_t socket_handle, pointer_t<XWSABUF> buffers,
    dword_t num_buffers, lpdword_t num_bytes_sent, dword_t flags,
    pointer_t<XSOCKADDR_IN> to_ptr, dword_t to_len,
    pointer_t<XWSAOVERLAPPED> overlapped, lpvoid_t completion_routine) {
  assert(!overlapped);
  assert(!completion_routine);

  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  // Our sockets implementation doesn't support multiple buffers, so we need
  // to combine the buffers the game has given us!
  std::vector<uint8_t> combined_buffer_mem;
  uint32_t combined_buffer_size = 0;
  uint32_t combined_buffer_offset = 0;
  for (uint32_t i = 0; i < num_buffers; i++) {
    combined_buffer_size += buffers[i].len;
    combined_buffer_mem.resize(combined_buffer_size);
    uint8_t* combined_buffer = combined_buffer_mem.data();

    std::memcpy(combined_buffer + combined_buffer_offset,
                kernel_memory()->TranslateVirtual(buffers[i].buf_ptr),
                buffers[i].len);
    combined_buffer_offset += buffers[i].len;
  }

  N_XSOCKADDR_IN native_to(to_ptr);
  socket->SendTo(combined_buffer_mem.data(), combined_buffer_size, flags,
                 &native_to, to_len);

  // TODO: Instantly complete overlapped

  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_WSASendTo, kNetworking, kImplemented);

dword_result_t NetDll_WSAWaitForMultipleEvents_entry(dword_t num_events,
                                                     lpdword_t events,
                                                     dword_t wait_all,
                                                     dword_t timeout,
                                                     dword_t alertable) {
  if (num_events > 64) {
    XThread::SetLastError(87);  // ERROR_INVALID_PARAMETER
    return ~0u;
  }

  uint64_t timeout_wait = (uint64_t)timeout;

  X_STATUS result = 0;
  do {
    result = xboxkrnl::xeNtWaitForMultipleObjectsEx(
        num_events, events, wait_all, 1, alertable,
        timeout != -1 ? &timeout_wait : nullptr);
  } while (result == X_STATUS_ALERTED);

  if (XFAILED(result)) {
    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return ~0u;
  }
  return 0;
}
DECLARE_XAM_EXPORT2(NetDll_WSAWaitForMultipleEvents, kNetworking, kImplemented,
                    kBlocking);

dword_result_t NetDll_WSACreateEvent_entry() {
  XEvent* ev = new XEvent(kernel_state());
  ev->Initialize(true, false);
  return ev->handle();
}
DECLARE_XAM_EXPORT1(NetDll_WSACreateEvent, kNetworking, kImplemented);

dword_result_t NetDll_WSACloseEvent_entry(dword_t event_handle) {
  X_STATUS result = kernel_state()->object_table()->ReleaseHandle(event_handle);
  if (XFAILED(result)) {
    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return 0;
  }
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_WSACloseEvent, kNetworking, kImplemented);

dword_result_t NetDll_WSAResetEvent_entry(dword_t event_handle) {
  X_STATUS result = xboxkrnl::xeNtClearEvent(event_handle);
  if (XFAILED(result)) {
    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return 0;
  }
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_WSAResetEvent, kNetworking, kImplemented);

dword_result_t NetDll_WSASetEvent_entry(dword_t event_handle) {
  X_STATUS result = xboxkrnl::xeNtSetEvent(event_handle, nullptr);
  if (XFAILED(result)) {
    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return 0;
  }
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_WSASetEvent, kNetworking, kImplemented);

struct XnAddrStatus {
  // Address acquisition is not yet complete
  static const uint32_t XNET_GET_XNADDR_PENDING = 0x00000000;
  // XNet is uninitialized or no debugger found
  static const uint32_t XNET_GET_XNADDR_NONE = 0x00000001;
  // Host has ethernet address (no IP address)
  static const uint32_t XNET_GET_XNADDR_ETHERNET = 0x00000002;
  // Host has statically assigned IP address
  static const uint32_t XNET_GET_XNADDR_STATIC = 0x00000004;
  // Host has DHCP assigned IP address
  static const uint32_t XNET_GET_XNADDR_DHCP = 0x00000008;
  // Host has PPPoE assigned IP address
  static const uint32_t XNET_GET_XNADDR_PPPOE = 0x00000010;
  // Host has one or more gateways configured
  static const uint32_t XNET_GET_XNADDR_GATEWAY = 0x00000020;
  // Host has one or more DNS servers configured
  static const uint32_t XNET_GET_XNADDR_DNS = 0x00000040;
  // Host is currently connected to online service
  static const uint32_t XNET_GET_XNADDR_ONLINE = 0x00000080;
  // Network configuration requires troubleshooting
  static const uint32_t XNET_GET_XNADDR_TROUBLESHOOT = 0x00008000;
};

dword_result_t NetDll_XNetGetTitleXnAddr_impl(dword_t caller,
                                               pointer_t<XNADDR> addr_ptr) {
  // XeniaDestiny: XDR_NET_LINK=1 reports a static address with gateway and DNS
  // (plus ONLINE under XDR_LIVE=1), the namespace's address and a stable MAC.
  const auto& xc = xdr::Config();
  if (xc.link) {
    addr_ptr.Zero();
    addr_ptr->ina.s_addr = htonl(xc.xnaddr_ip);
    addr_ptr->inaOnline.s_addr = xc.live ? htonl(xc.xnaddr_ip) : 0;
    addr_ptr->wPortOnline = xc.live ? 3074 : 0;
    const uint8_t mac[6] = {0x00, 0x22, 0x48, 0x58, 0x44, 0x52};
    std::memcpy(addr_ptr->abEnet, mac, 6);
    for (int i = 0; i < 20; ++i) {
      addr_ptr->abOnline[i] = static_cast<uint8_t>(0x58 + i);
    }
    if (xc.mp) {  // XeniaDestiny (PLAN_MP360 G1): per-console identity from the IP
      xdr::mp::DeriveIdentity(xc.xnaddr_ip, addr_ptr->abEnet, addr_ptr->abOnline);
    }
    uint32_t status = XnAddrStatus::XNET_GET_XNADDR_ETHERNET |
                      XnAddrStatus::XNET_GET_XNADDR_STATIC |
                      XnAddrStatus::XNET_GET_XNADDR_GATEWAY |
                      XnAddrStatus::XNET_GET_XNADDR_DNS;
    if (xc.live) status |= XnAddrStatus::XNET_GET_XNADDR_ONLINE;
    static bool logged = false;
    if (!logged) {
      logged = true;
      xdr::Event("xnet", "XNetGetTitleXnAddr").Hex("ret", status).Emit();
    }
    return status;
  }
  // Just return a loopback address atm.
  addr_ptr->ina.s_addr = htonl(INADDR_LOOPBACK);
  addr_ptr->inaOnline.s_addr = 0;
  addr_ptr->wPortOnline = 0;

  // TODO(gibbed): A proper mac address.
  // RakNet's 360 version appears to depend on abEnet to create "random" 64-bit
  // numbers. A zero value will cause RakPeer::Startup to fail. This causes
  // 58411436 to crash on startup.
  // The 360-specific code is scrubbed from the RakNet repo, but there's still
  // traces of what it's doing which match the game code.
  // https://github.com/facebookarchive/RakNet/blob/master/Source/RakPeer.cpp#L382
  // https://github.com/facebookarchive/RakNet/blob/master/Source/RakPeer.cpp#L4527
  // https://github.com/facebookarchive/RakNet/blob/master/Source/RakPeer.cpp#L4467
  // "Mac address is a poor solution because you can't have multiple connections
  // from the same system"
  std::memset(addr_ptr->abEnet, 0xCC, 6);

  std::memset(addr_ptr->abOnline, 0, 20);

  return XnAddrStatus::XNET_GET_XNADDR_STATIC;
}
dword_result_t NetDll_XNetGetTitleXnAddr_entry(dword_t caller, pointer_t<XNADDR> addr_ptr) {
  dword_result_t r = NetDll_XNetGetTitleXnAddr_impl(caller, addr_ptr);
  if (xdr::Config().xlog) {  // XeniaDestiny (PLAN_MP360 G19)
    xdr::mp::XnetLog("XNetGetTitleXnAddr", fmt::format("addr={:08X}", addr_ptr.guest_address()) + fmt::format(" -> ina={:08X} online={:08X} port={}", uint32_t(addr_ptr->ina.s_addr), uint32_t(addr_ptr->inaOnline.s_addr), uint16_t(addr_ptr->wPortOnline)), uint32_t(r));
  }
  return r;
}
DECLARE_XAM_EXPORT1(NetDll_XNetGetTitleXnAddr, kNetworking, kStub);

dword_result_t NetDll_XNetGetDebugXnAddr_entry(dword_t caller,
                                               pointer_t<XNADDR> addr_ptr) {
  addr_ptr.Zero();

  // XNET_GET_XNADDR_NONE causes caller to gracefully return.
  return XnAddrStatus::XNET_GET_XNADDR_NONE;
}
DECLARE_XAM_EXPORT1(NetDll_XNetGetDebugXnAddr, kNetworking, kStub);

dword_result_t NetDll_XNetXnAddrToMachineId_impl(dword_t caller,
                                                  pointer_t<XNADDR> addr_ptr,
                                                  lpdword_t id_ptr) {
  // XeniaDestiny (PLAN_MP360 G4): a machine id derived from the XNADDR.
  if (xdr::Config().mp && addr_ptr && id_ptr) {
    uint64_t id = xdr::mp::MachineId(reinterpret_cast<const uint8_t*>(addr_ptr.host_address()));
    xe::store_and_swap<uint64_t>(kernel_memory()->TranslateVirtual(id_ptr.guest_address()), id);
    return 0;
  }
  // Tell the caller we're not signed in to live (non-zero ret)
  return 1;
}
dword_result_t NetDll_XNetXnAddrToMachineId_entry(dword_t caller, pointer_t<XNADDR> addr_ptr, lpdword_t id_ptr) {
  dword_result_t r = NetDll_XNetXnAddrToMachineId_impl(caller, addr_ptr, id_ptr);
  if (xdr::Config().xlog) {  // XeniaDestiny (PLAN_MP360 G19)
    xdr::mp::XnetLog("XNetXnAddrToMachineId", fmt::format("xnaddr={:08X} out={:08X}", addr_ptr.guest_address(), id_ptr.guest_address()) , uint32_t(r));
  }
  return r;
}
DECLARE_XAM_EXPORT1(NetDll_XNetXnAddrToMachineId, kNetworking, kStub);

void NetDll_XNetInAddrToString_entry(dword_t caller, dword_t in_addr,
                                     lpstring_t string_out,
                                     dword_t string_size) {
  strncpy(string_out, "666.666.666.666", string_size);
}
DECLARE_XAM_EXPORT1(NetDll_XNetInAddrToString, kNetworking, kStub);

// This converts a XNet address to an IN_ADDR. The IN_ADDR is used for
// subsequent socket calls (like a handle to a XNet address)
dword_result_t NetDll_XNetXnAddrToInAddr_impl(dword_t caller,
                                               pointer_t<XNADDR> xn_addr,
                                               lpvoid_t xid, lpvoid_t in_addr) {
  // XeniaDestiny (PLAN_MP360 G4): the peer's real IP (inaOnline, else ina).
  if (xdr::Config().mp && xn_addr && in_addr) {
    uint32_t ip = ntohl(xn_addr->inaOnline.s_addr ? xn_addr->inaOnline.s_addr
                                                  : xn_addr->ina.s_addr);
    if (xdr::mp::IsPeerAddr(ip)) {
      uint64_t id = xid ? xe::load_and_swap<uint64_t>(
                              kernel_memory()->TranslateVirtual(xid.guest_address()))
                        : 0;
      uint32_t secure = xdr::mp::SecureFor(ip);  // the title only connects first-octet-0 addresses
      xdr::mp::RegisterPeer(secure, reinterpret_cast<const uint8_t*>(xn_addr.host_address()), id);
      xe::store_and_swap<uint32_t>(kernel_memory()->TranslateVirtual(in_addr.guest_address()), secure);
      xdr::Event("xnet", "XNetXnAddrToInAddr").Str("ip", xdr::IpToString(ip)).Str("secure", xdr::IpToString(secure)).Num("ret", 0).Emit();
      return 0;
    }
  }
  return 1;
}
dword_result_t NetDll_XNetXnAddrToInAddr_entry(dword_t caller, pointer_t<XNADDR> xn_addr, lpvoid_t xid, lpvoid_t in_addr) {
  dword_result_t r = NetDll_XNetXnAddrToInAddr_impl(caller, xn_addr, xid, in_addr);
  if (xdr::Config().xlog) {  // XeniaDestiny (PLAN_MP360 G19)
    xdr::mp::XnetLog("XNetXnAddrToInAddr", fmt::format("xnaddr={:08X} xnkid={:08X} out={:08X} ina={} inaOnline={}", xn_addr.guest_address(), xid.guest_address(), in_addr.guest_address(), xn_addr ? xdr::IpToString(ntohl(xn_addr->ina.s_addr)) : "-", xn_addr ? xdr::IpToString(ntohl(xn_addr->inaOnline.s_addr)) : "-") , uint32_t(r));
  }
  return r;
}
DECLARE_XAM_EXPORT1(NetDll_XNetXnAddrToInAddr, kNetworking, kStub);

// Does the reverse of the above.
// FIXME: Arguments may not be correct.
dword_result_t NetDll_XNetInAddrToXnAddr_impl(dword_t caller, dword_t in_addr,
                                               pointer_t<XNADDR> xn_addr,
                                               lpvoid_t xid) {
  // XeniaDestiny (PLAN_MP360 G4): the registered entry, else rebuilt from the IP.
  if (xdr::Config().mp && xn_addr) {
    uint32_t ip = in_addr;
    const bool secure_known = (ip >> 24) == 0 && xdr::mp::RealForSecure(ip, nullptr);
    if (secure_known || xdr::mp::IsPeerAddr(ip)) {
      uint8_t buf[36];
      uint64_t id = 0;
      if (!xdr::mp::LookupPeer(ip, buf, &id)) xdr::mp::BuildXnAddr(ip, buf);
      std::memcpy(reinterpret_cast<void*>(xn_addr.host_address()), buf, 36);
      if (xid) {
        xe::store_and_swap<uint64_t>(kernel_memory()->TranslateVirtual(xid.guest_address()), id);
      }
      xdr::Event("xnet", "XNetInAddrToXnAddr").Str("ip", xdr::IpToString(ip)).Num("ret", 0).Emit();
      return 0;
    }
  }
  return 1;
}
dword_result_t NetDll_XNetInAddrToXnAddr_entry(dword_t caller, dword_t in_addr, pointer_t<XNADDR> xn_addr, lpvoid_t xid) {
  dword_result_t r = NetDll_XNetInAddrToXnAddr_impl(caller, in_addr, xn_addr, xid);
  if (xdr::Config().xlog) {  // XeniaDestiny (PLAN_MP360 G19)
    xdr::mp::XnetLog("XNetInAddrToXnAddr", fmt::format("ina={} out={:08X} xnkid={:08X}", xdr::IpToString(in_addr), xn_addr.guest_address(), xid.guest_address()) , uint32_t(r));
  }
  return r;
}
DECLARE_XAM_EXPORT1(NetDll_XNetInAddrToXnAddr, kNetworking, kStub);

// https://www.google.com/patents/WO2008112448A1?cl=en
// Reserves a port for use by system link
dword_result_t NetDll_XNetSetSystemLinkPort_entry(dword_t caller,
                                                  dword_t port) {
  return 1;
}
DECLARE_XAM_EXPORT1(NetDll_XNetSetSystemLinkPort, kNetworking, kStub);

// https://github.com/ILOVEPIE/Cxbx-Reloaded/blob/master/src/CxbxKrnl/EmuXOnline.h#L39
struct XEthernetStatus {
  static const uint32_t XNET_ETHERNET_LINK_ACTIVE = 0x01;
  static const uint32_t XNET_ETHERNET_LINK_100MBPS = 0x02;
  static const uint32_t XNET_ETHERNET_LINK_10MBPS = 0x04;
  static const uint32_t XNET_ETHERNET_LINK_FULL_DUPLEX = 0x08;
  static const uint32_t XNET_ETHERNET_LINK_HALF_DUPLEX = 0x10;
};

dword_result_t NetDll_XNetGetEthernetLinkStatus_entry(dword_t caller) {
  // XeniaDestiny: XDR_NET_LINK=1 -> ACTIVE | 100MBPS | FULL_DUPLEX (wired).
  uint32_t ret = xdr::Config().link
                     ? (XEthernetStatus::XNET_ETHERNET_LINK_ACTIVE |
                        XEthernetStatus::XNET_ETHERNET_LINK_100MBPS |
                        XEthernetStatus::XNET_ETHERNET_LINK_FULL_DUPLEX)
                     : 0;
  static int logged = 0;
  if (logged < 3) {
    ++logged;
    xdr::Event("xnet", "XNetGetEthernetLinkStatus").Hex("ret", ret).Emit();
  }
  return ret;
}
DECLARE_XAM_EXPORT1(NetDll_XNetGetEthernetLinkStatus, kNetworking, kStub);

dword_result_t NetDll_XNetDnsLookup_entry(dword_t caller, lpstring_t host,
                                          dword_t event_handle,
                                          lpdword_t pdns) {
  // TODO(gibbed): actually implement this
  if (pdns) {
    auto dns_guest = kernel_memory()->SystemHeapAlloc(sizeof(XNDNS));
    auto dns = kernel_memory()->TranslateVirtual<XNDNS*>(dns_guest);
    dns->status = 1;  // non-zero = error
    *pdns = dns_guest;
  }
  if (event_handle) {
    auto ev =
        kernel_state()->object_table()->LookupObject<XEvent>(event_handle);
    assert_not_null(ev);
    ev->Set(0, false);
  }
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetDnsLookup, kNetworking, kStub);

dword_result_t NetDll_XNetDnsRelease_entry(dword_t caller,
                                           pointer_t<XNDNS> dns) {
  if (!dns) {
    return X_STATUS_INVALID_PARAMETER;
  }
  kernel_memory()->SystemHeapFree(dns.guest_address());
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetDnsRelease, kNetworking, kStub);

dword_result_t NetDll_XNetQosServiceLookup_entry(dword_t caller, dword_t flags,
                                                 dword_t event_handle,
                                                 lpdword_t pqos) {
  // Set pqos as some games will try accessing it despite non-successful result
  if (pqos) {
    auto qos_guest = kernel_memory()->SystemHeapAlloc(sizeof(XNQOS));
    auto qos = kernel_memory()->TranslateVirtual<XNQOS*>(qos_guest);
    qos->count = qos->count_pending = 0;
    *pqos = qos_guest;
  }
  if (event_handle) {
    auto ev =
        kernel_state()->object_table()->LookupObject<XEvent>(event_handle);
    assert_not_null(ev);
    ev->Set(0, false);
  }
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetQosServiceLookup, kNetworking, kStub);

// XeniaDestiny (PLAN_MP360 G6): a QoS lookup runs on a worker thread that probes the
// peers' UDP 3074 responders (xdr_mp.cc) and fills the XNQOS block in guest memory.
// Layout (guest order): u32 count, u32 count_pending, then count x 24-byte XNQOSINFO
// {u8 flags, u8 rsv, u16 xmit, u16 recv, u16 cb, u32 pb, u16 rtt_min, u16 rtt_med, u32 up, u32 down}.
namespace {
struct QosLookupState {
  std::mutex mutex;
  bool done = false;
  bool released = false;
  uint32_t guest = 0;
  std::vector<uint32_t> data_blocks;
};
std::mutex g_qos_lookups_mutex;
std::map<uint32_t, std::shared_ptr<QosLookupState>> g_qos_lookups;

void QosFreeLocked(QosLookupState* st) {
  for (uint32_t b : st->data_blocks) {
    kernel_memory()->SystemHeapFree(b);
  }
  st->data_blocks.clear();
  kernel_memory()->SystemHeapFree(st->guest);
}
}  // namespace

dword_result_t NetDll_XNetQosLookup_impl(
    dword_t caller, dword_t cxna, lpdword_t apxna, lpdword_t apxnkid,
    lpdword_t apxnkey, dword_t cina, lpdword_t aina, lpdword_t axnkid,
    dword_t probes, dword_t bps, dword_t flags, dword_t event_handle,
    lpdword_t pqos) {
  // Unexported (undefined extern, returns the caller value) unless multiplayer is on.
  if (!xdr::Config().mp) {
    return uint32_t(caller);
  }
  uint32_t n = std::min<uint32_t>(cxna, 32);
  uint32_t guest = kernel_memory()->SystemHeapAlloc(8 + 24 * std::max<uint32_t>(n, 1));
  auto* g = kernel_memory()->TranslateVirtual<uint8_t*>(guest);
  xe::store_and_swap<uint32_t>(g + 0, n);
  xe::store_and_swap<uint32_t>(g + 4, n);
  if (pqos) {
    *pqos = guest;
  }
  struct Target {
    uint32_t ip;
    uint64_t xnkid;
  };
  std::vector<Target> targets;
  for (uint32_t i = 0; i < n; ++i) {
    Target t{0, 0};
    auto rd = [](lpdword_t& arr, uint32_t idx) -> uint32_t {
      return arr ? xe::load_and_swap<uint32_t>(
                       kernel_memory()->TranslateVirtual(arr.guest_address() + 4 * idx))
                 : 0;
    };
    uint32_t xp = rd(apxna, i);
    uint32_t kp = rd(apxnkid, i);
    if (xp) {
      auto* x = kernel_memory()->TranslateVirtual<XNADDR*>(xp);
      t.ip = ntohl(x->inaOnline.s_addr ? x->inaOnline.s_addr : x->ina.s_addr);
    }
    if (kp) {
      t.xnkid = xe::load_and_swap<uint64_t>(kernel_memory()->TranslateVirtual(kp));
    }
    targets.push_back(t);
  }
  auto st = std::make_shared<QosLookupState>();
  st->guest = guest;
  {
    std::lock_guard<std::mutex> lock(g_qos_lookups_mutex);
    g_qos_lookups[guest] = st;
  }
  xdr::Event("xnet", "XNetQosLookup").Num("count", n).Num("probes", probes).Emit();
  KernelState* ks = kernel_state();
  uint32_t ev_handle = event_handle;
  uint32_t nprobes = probes ? uint32_t(probes) : 2;
  std::thread([ks, st, targets, nprobes, ev_handle, guest]() {
    for (uint32_t i = 0; i < targets.size(); ++i) {
      xdr::mp::QosProbeResult r;
      if (xdr::mp::IsPeerAddr(targets[i].ip)) {
        xdr::mp::QosProbe(targets[i].ip, targets[i].xnkid, int(nprobes), &r);
      }
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->released) {
        continue;
      }
      auto* e = kernel_memory()->TranslateVirtual<uint8_t*>(guest + 8 + 24 * i);
      std::memset(e, 0, 24);
      e[0] = 0x01 | (r.contacted ? 0x02 : 0) | (r.data_len ? 0x08 : 0);
      xe::store_and_swap<uint16_t>(e + 2, r.xmit);
      xe::store_and_swap<uint16_t>(e + 4, r.recv);
      if (r.data_len) {
        uint32_t blk = kernel_memory()->SystemHeapAlloc(r.data_len);
        std::memcpy(kernel_memory()->TranslateVirtual<uint8_t*>(blk), r.data, r.data_len);
        st->data_blocks.push_back(blk);
        xe::store_and_swap<uint16_t>(e + 6, uint16_t(r.data_len));
        xe::store_and_swap<uint32_t>(e + 8, blk);
      }
      xe::store_and_swap<uint16_t>(e + 12, r.rtt_min);
      xe::store_and_swap<uint16_t>(e + 14, r.rtt_med);
      auto* g2 = kernel_memory()->TranslateVirtual<uint8_t*>(guest);
      xe::store_and_swap<uint32_t>(g2 + 4, uint32_t(targets.size() - i - 1));
      xdr::Event("xnet", "XNetQosResult").Str("ip", xdr::IpToString(targets[i].ip))
          .Bool("contacted", r.contacted).Num("recv", r.recv).Num("rtt_min", r.rtt_min).Emit();
    }
    bool free_now;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      st->done = true;
      free_now = st->released;
      if (free_now) QosFreeLocked(st.get());
    }
    if (ev_handle && !free_now) {
      auto ev = ks->object_table()->LookupObject<XEvent>(ev_handle);
      if (ev) ev->Set(0, false);
    }
  }).detach();
  return 0;
}
dword_result_t NetDll_XNetQosLookup_entry(dword_t caller, dword_t cxna, lpdword_t apxna, lpdword_t apxnkid, lpdword_t apxnkey, dword_t cina, lpdword_t aina, lpdword_t axnkid, dword_t probes, dword_t bps, dword_t flags, dword_t event_handle, lpdword_t pqos) {
  dword_result_t r = NetDll_XNetQosLookup_impl(caller, cxna, apxna, apxnkid, apxnkey, cina, aina, axnkid, probes, bps, flags, event_handle, pqos);
  if (xdr::Config().xlog) {  // XeniaDestiny (PLAN_MP360 G19)
    xdr::mp::XnetLog("XNetQosLookup", fmt::format("cxna={} cina={} probes={} bps={} flags={:X} event={:X}", uint32_t(cxna), uint32_t(cina), uint32_t(probes), uint32_t(bps), uint32_t(flags), uint32_t(event_handle)) , uint32_t(r));
  }
  return r;
}
DECLARE_XAM_EXPORT1(NetDll_XNetQosLookup, kNetworking, kStub);

dword_result_t NetDll_XNetQosRelease_entry(dword_t caller,
                                           pointer_t<XNQOS> qos) {
  if (!qos) {
    return X_STATUS_INVALID_PARAMETER;
  }
  if (xdr::Config().mp) {  // XeniaDestiny (G6): free after the worker is done
    std::shared_ptr<QosLookupState> st;
    {
      std::lock_guard<std::mutex> lock(g_qos_lookups_mutex);
      auto it = g_qos_lookups.find(qos.guest_address());
      if (it != g_qos_lookups.end()) {
        st = it->second;
        g_qos_lookups.erase(it);
      }
    }
    if (st) {
      std::lock_guard<std::mutex> lock(st->mutex);
      st->released = true;
      if (st->done) QosFreeLocked(st.get());
      return 0;
    }
  }
  kernel_memory()->SystemHeapFree(qos.guest_address());
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XNetQosRelease, kNetworking, kStub);

dword_result_t NetDll_XNetQosListen_impl(dword_t caller, lpvoid_t id,
                                          lpvoid_t data, dword_t data_size,
                                          dword_t r7, dword_t flags) {
  if (xdr::Config().mp && id) {  // XeniaDestiny (G6)
    uint64_t xnkid =
        xe::load_and_swap<uint64_t>(kernel_memory()->TranslateVirtual(id.guest_address()));
    std::vector<uint8_t> buf;
    if ((flags & 0x04) && data && data_size) {
      uint32_t n = std::min<uint32_t>(data_size, 512);
      buf.assign(kernel_memory()->TranslateVirtual<uint8_t*>(data.guest_address()),
                 kernel_memory()->TranslateVirtual<uint8_t*>(data.guest_address()) + n);
    }
    xdr::mp::QosListen(xnkid, buf.data(), uint32_t(buf.size()), flags);
    xdr::Event("xnet", "XNetQosListen").Hex("xnkid", xnkid).Hex("flags", flags)
        .Num("size", data_size).Emit();
    return 0;
  }
  return X_ERROR_FUNCTION_FAILED;
}
dword_result_t NetDll_XNetQosListen_entry(dword_t caller, lpvoid_t id, lpvoid_t data, dword_t data_size, dword_t r7, dword_t flags) {
  dword_result_t r = NetDll_XNetQosListen_impl(caller, id, data, data_size, r7, flags);
  if (xdr::Config().xlog) {  // XeniaDestiny (PLAN_MP360 G19)
    xdr::mp::XnetLog("XNetQosListen", fmt::format("id={:08X} size={} bps={} flags={:X}", id.guest_address(), uint32_t(data_size), uint32_t(r7), uint32_t(flags)) , uint32_t(r));
  }
  return r;
}
DECLARE_XAM_EXPORT1(NetDll_XNetQosListen, kNetworking, kStub);

dword_result_t NetDll_XNetQosGetListenStats_impl(dword_t caller, lpvoid_t id,
                                                  lpvoid_t stats) {
  if (!xdr::Config().mp) {
    return uint32_t(caller);  // undefined extern, as before
  }
  uint32_t v[7];
  if (!id || !stats ||
      !xdr::mp::QosListenStats(
          xe::load_and_swap<uint64_t>(kernel_memory()->TranslateVirtual(id.guest_address())), v)) {
    return X_ERROR_FUNCTION_FAILED;
  }
  auto* p = kernel_memory()->TranslateVirtual<uint8_t*>(stats.guest_address());
  for (int i = 0; i < 7; ++i) xe::store_and_swap<uint32_t>(p + 4 * i, v[i]);
  return 0;
}
dword_result_t NetDll_XNetQosGetListenStats_entry(dword_t caller, lpvoid_t id, lpvoid_t stats) {
  dword_result_t r = NetDll_XNetQosGetListenStats_impl(caller, id, stats);
  if (xdr::Config().xlog) {  // XeniaDestiny (PLAN_MP360 G19)
    xdr::mp::XnetLog("XNetQosGetListenStats", fmt::format("id={:08X}", id.guest_address()) , uint32_t(r));
  }
  return r;
}
DECLARE_XAM_EXPORT1(NetDll_XNetQosGetListenStats, kNetworking, kStub);

dword_result_t NetDll_inet_addr_entry(lpstring_t addr_ptr) {
  if (!addr_ptr) {
    return -1;
  }

  uint32_t addr = inet_addr(addr_ptr);
  // https://docs.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-inet_addr#return-value
  // Based on console research it seems like x360 uses old version of inet_addr
  // In case of empty string it return 0 instead of -1
  if (addr == -1 && !addr_ptr.value().length()) {
    return 0;
  }

  return xe::byte_swap(addr);
}
DECLARE_XAM_EXPORT1(NetDll_inet_addr, kNetworking, kImplemented);

dword_result_t NetDll_socket_entry(dword_t caller, dword_t af, dword_t type,
                                   dword_t protocol) {
  XSocket* socket = new XSocket(kernel_state());
  X_STATUS result = socket->Initialize(XSocket::AddressFamily((uint32_t)af),
                                       XSocket::Type((uint32_t)type),
                                       XSocket::Protocol((uint32_t)protocol));

  if (XFAILED(result)) {
    socket->Release();

    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return -1;
  }

  return socket->handle();
}
DECLARE_XAM_EXPORT1(NetDll_socket, kNetworking, kImplemented);

dword_result_t NetDll_closesocket_entry(dword_t caller, dword_t socket_handle) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  // TODO: Absolutely delete this object. It is no longer valid after calling
  // closesocket.
  socket->Close();
  socket->ReleaseHandle();
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_closesocket, kNetworking, kImplemented);

int_result_t NetDll_shutdown_entry(dword_t caller, dword_t socket_handle,
                                   int_t how) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  auto ret = socket->Shutdown(how);
  if (ret == -1) {
#ifdef XE_PLATFORM_WIN32
    uint32_t error_code = WSAGetLastError();
    XThread::SetLastError(error_code);
#else
    XThread::SetLastError(xdr::ErrnoToWsa(errno));  // XeniaDestiny
#endif
  }
  return ret;
}
DECLARE_XAM_EXPORT1(NetDll_shutdown, kNetworking, kImplemented);

dword_result_t NetDll_setsockopt_entry(dword_t caller, dword_t socket_handle,
                                       dword_t level, dword_t optname,
                                       lpvoid_t optval_ptr, dword_t optlen) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  X_STATUS status = socket->SetOption(level, optname, optval_ptr, optlen);
  if (XFAILED(status)) {
    XThread::SetLastError(xdr::ErrnoToWsa(errno));  // XeniaDestiny
  }
  return XSUCCEEDED(status) ? 0 : -1;
}
DECLARE_XAM_EXPORT1(NetDll_setsockopt, kNetworking, kImplemented);

dword_result_t NetDll_ioctlsocket_entry(dword_t caller, dword_t socket_handle,
                                        dword_t cmd, lpvoid_t arg_ptr) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  X_STATUS status = socket->IOControl(cmd, arg_ptr);
  if (XFAILED(status)) {
    XThread::SetLastError(xdr::ErrnoToWsa(errno));  // XeniaDestiny
    return -1;
  }

  // TODO
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_ioctlsocket, kNetworking, kImplemented);

dword_result_t NetDll_bind_entry(dword_t caller, dword_t socket_handle,
                                 pointer_t<XSOCKADDR_IN> name,
                                 dword_t namelen) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  N_XSOCKADDR_IN native_name(name);
  X_STATUS status = socket->Bind(&native_name, namelen);
  if (XFAILED(status)) {
    XThread::SetLastError(xdr::ErrnoToWsa(errno));  // XeniaDestiny
    return -1;
  }

  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_bind, kNetworking, kImplemented);

dword_result_t NetDll_connect_entry(dword_t caller, dword_t socket_handle,
                                    pointer_t<XSOCKADDR> name,
                                    dword_t namelen) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  N_XSOCKADDR native_name(name);
  X_STATUS status = socket->Connect(&native_name, namelen);
  if (XFAILED(status)) {
    // XeniaDestiny: WSAEWOULDBLOCK for a pending non-blocking connect, etc.
    XThread::SetLastError(xdr::ErrnoToWsa(errno, true));
    return -1;
  }

  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_connect, kNetworking, kImplemented);

dword_result_t NetDll_listen_entry(dword_t caller, dword_t socket_handle,
                                   int_t backlog) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  X_STATUS status = socket->Listen(backlog);
  if (XFAILED(status)) {
    XThread::SetLastError(xdr::ErrnoToWsa(errno));  // XeniaDestiny
    return -1;
  }

  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_listen, kNetworking, kImplemented);

dword_result_t NetDll_accept_entry(dword_t caller, dword_t socket_handle,
                                   pointer_t<XSOCKADDR> addr_ptr,
                                   lpdword_t addrlen_ptr) {
  if (!addr_ptr) {
    // WSAEFAULT
    XThread::SetLastError(0x271E);
    return -1;
  }

  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  N_XSOCKADDR native_addr(addr_ptr);
  int native_len = *addrlen_ptr;
  auto new_socket = socket->Accept(&native_addr, &native_len);
  if (new_socket) {
    addr_ptr->address_family = native_addr.address_family;
    std::memcpy(addr_ptr->sa_data, native_addr.sa_data, *addrlen_ptr - 2);
    *addrlen_ptr = native_len;

    return new_socket->handle();
  } else {
    XThread::SetLastError(xdr::ErrnoToWsa(errno));  // XeniaDestiny
    return -1;
  }
}
DECLARE_XAM_EXPORT1(NetDll_accept, kNetworking, kImplemented);

struct x_fd_set {
  xe::be<uint32_t> fd_count;
  xe::be<uint32_t> fd_array[64];
};

struct host_set {
  uint32_t count;
  object_ref<XSocket> sockets[64];

  void Load(const x_fd_set* guest_set) {
    assert_true(guest_set->fd_count < 64);
    this->count = std::min<uint32_t>(guest_set->fd_count, 64);  // XeniaDestiny
    for (uint32_t i = 0; i < this->count; ++i) {
      auto socket_handle = static_cast<X_HANDLE>(guest_set->fd_array[i]);
      if (socket_handle == -1) {
        this->count = i;
        break;
      }
      // Convert from Xenia -> native
      auto socket =
          kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
      assert_not_null(socket);
      if (!socket) {  // XeniaDestiny: a closed handle must not crash select
        this->count = i;
        break;
      }
      this->sockets[i] = socket;
    }
  }

  void Store(x_fd_set* guest_set) {
    guest_set->fd_count = 0;
    for (uint32_t i = 0; i < this->count; ++i) {
      auto socket = this->sockets[i];
      guest_set->fd_array[guest_set->fd_count++] = socket->handle();
    }
  }

  void Store(fd_set* native_set) {
    FD_ZERO(native_set);
    for (uint32_t i = 0; i < this->count; ++i) {
      FD_SET(this->sockets[i]->native_handle(), native_set);
    }
  }

  void UpdateFrom(fd_set* native_set) {
    uint32_t new_count = 0;
    for (uint32_t i = 0; i < this->count; ++i) {
      auto socket = this->sockets[i];
      if (FD_ISSET(socket->native_handle(), native_set)) {
        this->sockets[new_count++] = socket;
      }
    }
    this->count = new_count;
  }
};

int_result_t NetDll_select_entry(int_t caller, int_t nfds,
                                 pointer_t<x_fd_set> readfds,
                                 pointer_t<x_fd_set> writefds,
                                 pointer_t<x_fd_set> exceptfds,
                                 lpvoid_t timeout_ptr) {
  host_set host_readfds = {0};
  fd_set native_readfds = {0};
  if (readfds) {
    host_readfds.Load(readfds);
    host_readfds.Store(&native_readfds);
  }
  host_set host_writefds = {0};
  fd_set native_writefds = {0};
  if (writefds) {
    host_writefds.Load(writefds);
    host_writefds.Store(&native_writefds);
  }
  host_set host_exceptfds = {0};
  fd_set native_exceptfds = {0};
  if (exceptfds) {
    host_exceptfds.Load(exceptfds);
    host_exceptfds.Store(&native_exceptfds);
  }
  timeval* timeout_in = nullptr;
  timeval timeout;
  if (timeout_ptr) {
    timeout = {static_cast<int32_t>(timeout_ptr.as_array<int32_t>()[0]),
               static_cast<int32_t>(timeout_ptr.as_array<int32_t>()[1])};
    Clock::ScaleGuestDurationTimeval(
        reinterpret_cast<int32_t*>(&timeout.tv_sec),
        reinterpret_cast<int32_t*>(&timeout.tv_usec));
    timeout_in = &timeout;
  }
  // XeniaDestiny: the guest's nfds means nothing to the host; pass the highest
  // native fd + 1.
  int max_fd = -1;
  for (auto* hs : {&host_readfds, &host_writefds, &host_exceptfds}) {
    for (uint32_t i = 0; i < hs->count; ++i) {
      max_fd = std::max(max_fd, static_cast<int>(hs->sockets[i]->native_handle()));
    }
  }
  int ret = select(max_fd + 1, readfds ? &native_readfds : nullptr,
                   writefds ? &native_writefds : nullptr,
                   exceptfds ? &native_exceptfds : nullptr, timeout_in);
  if (readfds) {
    host_readfds.UpdateFrom(&native_readfds);
    host_readfds.Store(readfds);
  }
  if (writefds) {
    host_writefds.UpdateFrom(&native_writefds);
    host_writefds.Store(writefds);
  }
  if (exceptfds) {
    host_exceptfds.UpdateFrom(&native_exceptfds);
    host_exceptfds.Store(exceptfds);
  }

  // TODO(gibbed): modify ret to be what's actually copied to the guest fd_sets?
  if (ret < 0) {
    XThread::SetLastError(xdr::ErrnoToWsa(errno));  // XeniaDestiny
  }
  return ret;
}
DECLARE_XAM_EXPORT1(NetDll_select, kNetworking, kImplemented);

dword_result_t NetDll_recv_entry(dword_t caller, dword_t socket_handle,
                                 lpvoid_t buf_ptr, dword_t buf_len,
                                 dword_t flags) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  int ret = socket->Recv(buf_ptr, buf_len, flags);
  if (ret < 0) {
    XThread::SetLastError(xdr::ErrnoToWsa(errno));  // XeniaDestiny
  }
  return ret;
}
DECLARE_XAM_EXPORT1(NetDll_recv, kNetworking, kImplemented);

dword_result_t NetDll_recvfrom_entry(dword_t caller, dword_t socket_handle,
                                     lpvoid_t buf_ptr, dword_t buf_len,
                                     dword_t flags,
                                     pointer_t<XSOCKADDR_IN> from_ptr,
                                     lpdword_t fromlen_ptr) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  N_XSOCKADDR_IN native_from;
  if (from_ptr) {
    native_from = *from_ptr;
  }
  uint32_t native_fromlen = fromlen_ptr ? fromlen_ptr.value() : 0;
  int ret = socket->RecvFrom(buf_ptr, buf_len, flags, &native_from,
                             fromlen_ptr ? &native_fromlen : 0);

  if (from_ptr) {
    from_ptr->sin_family = native_from.sin_family;
    from_ptr->sin_port = native_from.sin_port;
    from_ptr->sin_addr = native_from.sin_addr;
    std::memset(from_ptr->x_sin_zero, 0, sizeof(from_ptr->x_sin_zero));
  }
  if (fromlen_ptr) {
    *fromlen_ptr = native_fromlen;
  }

  if (ret == -1) {
// TODO: Better way of getting the error code
#ifdef XE_PLATFORM_WIN32
    uint32_t error_code = WSAGetLastError();
    XThread::SetLastError(error_code);
#else
    XThread::SetLastError(xdr::ErrnoToWsa(errno));  // XeniaDestiny
#endif
  }

  return ret;
}
DECLARE_XAM_EXPORT1(NetDll_recvfrom, kNetworking, kImplemented);

dword_result_t NetDll_send_entry(dword_t caller, dword_t socket_handle,
                                 lpvoid_t buf_ptr, dword_t buf_len,
                                 dword_t flags) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  int ret = socket->Send(buf_ptr, buf_len, flags);
  if (ret < 0) {
    XThread::SetLastError(xdr::ErrnoToWsa(errno));  // XeniaDestiny
  }
  return ret;
}
DECLARE_XAM_EXPORT1(NetDll_send, kNetworking, kImplemented);

dword_result_t NetDll_sendto_entry(dword_t caller, dword_t socket_handle,
                                   lpvoid_t buf_ptr, dword_t buf_len,
                                   dword_t flags,
                                   pointer_t<XSOCKADDR_IN> to_ptr,
                                   dword_t to_len) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  // XeniaDestiny: a null destination (connected UDP socket) stays null.
  N_XSOCKADDR_IN native_to;
  if (to_ptr) {
    native_to = *to_ptr;
  }
  int ret = socket->SendTo(buf_ptr, buf_len, flags,
                           to_ptr ? &native_to : nullptr, to_len);
  if (ret < 0) {
    XThread::SetLastError(xdr::ErrnoToWsa(errno));
  }
  return ret;
}
DECLARE_XAM_EXPORT1(NetDll_sendto, kNetworking, kImplemented);

dword_result_t NetDll___WSAFDIsSet_entry(dword_t socket_handle,
                                         pointer_t<x_fd_set> fd_set) {
  const uint8_t max_fd_count =
      std::min((uint32_t)fd_set->fd_count, uint32_t(64));
  for (uint8_t i = 0; i < max_fd_count; i++) {
    if (fd_set->fd_array[i] == socket_handle) {
      return 1;
    }
  }
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll___WSAFDIsSet, kNetworking, kImplemented);

void NetDll_WSASetLastError_entry(dword_t error_code) {
  XThread::SetLastError(error_code);
}
DECLARE_XAM_EXPORT1(NetDll_WSASetLastError, kNetworking, kImplemented);

// ---------------------------------------------------------------------------
// XeniaDestiny: Xbox Live plumbing Destiny needs (gated by XDR_LIVE / XDR_*;
// see xdr_net.h). Without XDR_LIVE these report "not signed in / no service".
// ---------------------------------------------------------------------------

struct X_SGADDR {
  in_addr ina_security_gateway;
  xe::be<uint32_t> security_parameter_index;
  xe::be<uint64_t> xbox_id;
  uint8_t reserved[4];
};

dword_result_t NetDll_XnpLogonGetStatus_entry(dword_t caller,
                                              pointer_t<X_SGADDR> sgaddr_ptr,
                                              lpdword_t reason_ptr) {
  if (sgaddr_ptr) {
    sgaddr_ptr.Zero();
  }
  if (reason_ptr) {
    *reason_ptr = 0;
  }
  xdr::Event("xnet", "XnpLogonGetStatus").Num("ret", 0).Emit();
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_XnpLogonGetStatus, kNetworking, kStub);

dword_result_t XNetLogonGetTitleID_entry(dword_t caller, lpvoid_t params) {
  return kernel_state()->title_id();
}
DECLARE_XAM_EXPORT1(XNetLogonGetTitleID, kNetworking, kImplemented);

// Title servers (LSP): the address from the enumeration is used as-is.
dword_result_t NetDll_XNetServerToInAddr_entry(dword_t caller,
                                               dword_t server_addr,
                                               dword_t service_id,
                                               lpdword_t pina) {
  uint32_t ret = 0;
  if (!xdr::Config().live) {
    ret = 10050;  // WSAENETDOWN
  } else if (!server_addr || !pina) {
    ret = 10022;  // WSAEINVAL
  } else {
    // in_addr bytes in guest memory are network order = the BE value.
    *pina = server_addr.value();
  }
  xdr::Event("xnet", "XNetServerToInAddr")
      .Str("server", xdr::IpToString(server_addr))
      .Hex("service_id", service_id)
      .Num("ret", ret)
      .Emit();
  return ret;
}
DECLARE_XAM_EXPORT1(NetDll_XNetServerToInAddr, kNetworking, kImplemented);

dword_result_t NetDll_XNetConnect_impl(dword_t caller, dword_t addr) {
  xdr::Event("xnet", "XNetConnect")
      .Str("addr", xdr::IpToString(addr))
      .Num("ret", 0)
      .Emit();
  return 0;
}
dword_result_t NetDll_XNetConnect_entry(dword_t caller, dword_t addr) {
  dword_result_t r = NetDll_XNetConnect_impl(caller, addr);
  if (xdr::Config().xlog) {  // XeniaDestiny (PLAN_MP360 G19)
    xdr::mp::XnetLog("XNetConnect", fmt::format("addr={}", xdr::IpToString(addr)) , uint32_t(r));
  }
  return r;
}
DECLARE_XAM_EXPORT1(NetDll_XNetConnect, kNetworking, kStub);

dword_result_t NetDll_XNetGetConnectStatus_impl(dword_t caller, dword_t addr) {
  // XNET_CONNECT_STATUS_CONNECTED (secure association not emulated).
  uint32_t ret = xdr::Config().live ? 2 : 3;  // 3 = LOST
  if (xdr::Config().mp) {  // XeniaDestiny (G5): a registered peer is CONNECTED
    uint8_t xa[36];
    if (xdr::mp::LookupPeer(addr, xa, nullptr)) ret = 2;
  }
  static int logged = 0;
  if (logged < 20) {
    ++logged;
    xdr::Event("xnet", "XNetGetConnectStatus")
        .Str("addr", xdr::IpToString(addr))
        .Num("ret", ret)
        .Emit();
  }
  return ret;
}
dword_result_t NetDll_XNetGetConnectStatus_entry(dword_t caller, dword_t addr) {
  dword_result_t r = NetDll_XNetGetConnectStatus_impl(caller, addr);
  if (xdr::Config().xlog) {  // XeniaDestiny (PLAN_MP360 G19)
    xdr::mp::XnetLog("XNetGetConnectStatus", fmt::format("addr={}", xdr::IpToString(addr)) , uint32_t(r));
  }
  return r;
}
DECLARE_XAM_EXPORT1(NetDll_XNetGetConnectStatus, kNetworking, kStub);

dword_result_t NetDll_XNetUnregisterInAddr_impl(dword_t caller, dword_t addr) {
  if (xdr::Config().mp) xdr::mp::UnregisterPeer(addr);  // XeniaDestiny (G4)
  xdr::Event("xnet", "XNetUnregisterInAddr")
      .Str("addr", xdr::IpToString(addr))
      .Emit();
  return 0;
}
dword_result_t NetDll_XNetUnregisterInAddr_entry(dword_t caller, dword_t addr) {
  dword_result_t r = NetDll_XNetUnregisterInAddr_impl(caller, addr);
  if (xdr::Config().xlog) {  // XeniaDestiny (PLAN_MP360 G19)
    xdr::mp::XnetLog("XNetUnregisterInAddr", fmt::format("addr={}", xdr::IpToString(addr)) , uint32_t(r));
  }
  return r;
}
DECLARE_XAM_EXPORT1(NetDll_XNetUnregisterInAddr, kNetworking, kStub);

dword_result_t NetDll_XNetUnregisterKey_impl(dword_t caller, lpvoid_t key_id) {
  return 0;
}
dword_result_t NetDll_XNetUnregisterKey_entry(dword_t caller, lpvoid_t key_id) {
  dword_result_t r = NetDll_XNetUnregisterKey_impl(caller, key_id);
  if (xdr::Config().xlog) {  // XeniaDestiny (PLAN_MP360 G19)
    xdr::mp::XnetLog("XNetUnregisterKey", fmt::format("key={:08X}", key_id.guest_address()) , uint32_t(r));
  }
  return r;
}
DECLARE_XAM_EXPORT1(NetDll_XNetUnregisterKey, kNetworking, kStub);

// Destiny's socket helper sends with two WSABUFs (0x82539E78).
dword_result_t NetDll_WSASend_entry(dword_t caller, dword_t socket_handle,
                                    pointer_t<XWSABUF> buffers,
                                    dword_t num_buffers,
                                    lpdword_t num_bytes_sent, dword_t flags,
                                    pointer_t<XWSAOVERLAPPED> overlapped,
                                    lpvoid_t completion_routine) {
  auto socket =
      kernel_state()->object_table()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(0x2736);  // WSAENOTSOCK
    return -1;
  }
  if (overlapped || completion_routine) {
    xdr::Event("socket", "WSASend").Str("result", "overlapped unsupported").Emit();
  }
  std::vector<uint8_t> data;
  for (uint32_t i = 0; i < num_buffers; i++) {
    const uint8_t* b =
        kernel_memory()->TranslateVirtual<const uint8_t*>(buffers[i].buf_ptr);
    data.insert(data.end(), b, b + buffers[i].len);
  }
  int ret = socket->Send(data.data(), static_cast<uint32_t>(data.size()), flags);
  if (ret < 0) {
    XThread::SetLastError(xdr::ErrnoToWsa(errno));
    return -1;
  }
  if (num_bytes_sent) {
    *num_bytes_sent = static_cast<uint32_t>(ret);
  }
  return 0;
}
DECLARE_XAM_EXPORT1(NetDll_WSASend, kNetworking, kImplemented);

// Live hive: Destiny reads "LiveServiceUrl.activeservices" (0x83127338) to pick
// the Demonware environment (contains "part" -> dev, "cert" -> cert, else prod).
dword_result_t XamQueryLiveHiveA_entry(lpstring_t name_ptr, lpvoid_t out_ptr,
                                       dword_t out_len,
                                       pointer_t<XAM_OVERLAPPED> overlapped) {
  std::string name = name_ptr ? std::string(name_ptr.value()) : std::string();
  const bool live = xdr::Config().live;
  const std::string value = "prod";
  xdr::Event("xnet", "XamQueryLiveHiveA")
      .Str("key", name)
      .Str("value", live ? value : "")
      .Bool("answered", live)
      .Emit();
  if (!live) {
    return 0x80070490;  // HRESULT_FROM_WIN32(ERROR_NOT_FOUND)
  }
  if (!out_ptr || out_len < value.size() + 1) {
    return 0x8007007A;  // HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)
  }
  std::memset(out_ptr, 0, out_len);
  std::memcpy(out_ptr, value.data(), value.size());
  if (overlapped) {
    kernel_state()->CompleteOverlappedImmediate(overlapped.guest_address(),
                                                X_ERROR_SUCCESS);
    return 0x8000000A;  // E_PENDING: completion through the overlapped
  }
  return 0;
}
DECLARE_XAM_EXPORT1(XamQueryLiveHiveA, kNetworking, kStub);

// XAuth: Destiny's XHttp client asks for a token for every https URL and sends
// it as "Authorization: XBL2.0 x=<token>" (0x830728B0). The token data is read
// as a C string (token+8).
struct X_RELYING_PARTY_TOKEN {
  xe::be<uint32_t> reserved;
  xe::be<uint32_t> length;
  xe::be<uint32_t> token_data_ptr;
};

dword_result_t XampXAuthStartup_entry(lpvoid_t settings) {
  uint32_t ret = (xdr::Config().live && xdr::Config().xauth) ? 0 : 0x80158406;
  xdr::Event("xnet", "XampXAuthStartup").Hex("ret", ret).Emit();
  return ret;
}
DECLARE_XAM_EXPORT1(XampXAuthStartup, kNetworking, kStub);

void XampXAuthShutdown_entry(lpdword_t count_ptr) {
  if (count_ptr) {
    *count_ptr = 0;
  }
}
DECLARE_XAM_EXPORT1(XampXAuthShutdown, kNetworking, kStub);

dword_result_t XampXAuthGetTitleBuffer_entry() { return 0; }
DECLARE_XAM_EXPORT1(XampXAuthGetTitleBuffer, kNetworking, kStub);

dword_result_t XamGetToken_entry(dword_t user_index, lpstring_t url_ptr,
                                 dword_t url_size, lpdword_t token_out_ptr,
                                 pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  std::string url;
  if (url_ptr) {
    url.assign(url_ptr.value().data(),
               std::min<size_t>(url_ptr.value().size(), url_size));
  }
  const bool ok = xdr::Config().live && xdr::Config().xauth;
  xdr::Event("xnet", "XamGetToken")
      .Num("user", user_index)
      .Str("url", url)
      .Bool("token", ok)
      .Emit();
  if (!ok) {
    return 0x80158406;
  }
  if (!token_out_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }
  const std::string token = "XDR-MOCK-XAUTH-TOKEN";
  uint32_t tok = kernel_memory()->SystemHeapAlloc(sizeof(X_RELYING_PARTY_TOKEN));
  uint32_t data = kernel_memory()->SystemHeapAlloc(
      static_cast<uint32_t>(token.size() + 1));
  auto* t = kernel_memory()->TranslateVirtual<X_RELYING_PARTY_TOKEN*>(tok);
  auto* d = kernel_memory()->TranslateVirtual<char*>(data);
  std::memcpy(d, token.c_str(), token.size() + 1);
  t->reserved = 0;
  t->length = static_cast<uint32_t>(token.size());
  t->token_data_ptr = data;
  *token_out_ptr = tok;
  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr.guest_address(),
                                                X_ERROR_SUCCESS);
    return X_ERROR_IO_PENDING;
  }
  return 0;
}
DECLARE_XAM_EXPORT1(XamGetToken, kNetworking, kStub);

void XamFreeToken_entry(pointer_t<X_RELYING_PARTY_TOKEN> token_ptr) {
  if (token_ptr) {
    if (token_ptr->token_data_ptr) {
      kernel_memory()->SystemHeapFree(token_ptr->token_data_ptr);
    }
    kernel_memory()->SystemHeapFree(token_ptr.guest_address());
  }
}
DECLARE_XAM_EXPORT1(XamFreeToken, kNetworking, kImplemented);

dword_result_t XamBackgroundDownloadSetMode_entry(dword_t mode) { return 0; }
DECLARE_XAM_EXPORT1(XamBackgroundDownloadSetMode, kNetworking, kStub);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(Net);
