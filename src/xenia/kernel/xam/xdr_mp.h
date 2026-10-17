/**
 ******************************************************************************
 * XeniaDestiny: multiplayer plumbing for the 360 build (PLAN_MP360 G1, G2,   *
 * G4, G6, G8/G14). Inert unless the env switches in xdr_net.h are set:      *
 *   XDR_XUID, XDR_REDIRECT_ONLY, XDR_INVITE_FILE, XDR_XLOG, XDR_MP=1         *
 * Everything platform-specific (UDP sockets, threads) is in xdr_mp.cc under *
 * XE_PLATFORM_LINUX; other platforms get "unreachable" stubs (W10 ports it). *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_XDR_MP_H_
#define XENIA_KERNEL_XAM_XDR_MP_H_

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace xe {
namespace kernel {
namespace xam {
namespace xdr {
namespace mp {

// G1: abEnet = 02:00:<ip bytes>, abOnline[i] = (0x58 + i + ip[i % 4]) & 0xFF
// (same derivation as tools/mp360/invite_x360.py xnaddr_from_ip). ip in host order.
void DeriveIdentity(uint32_t ip, uint8_t abEnet[6], uint8_t abOnline[20]);
// Builds the 36-byte guest-order XNADDR of a console from its IP.
void BuildXnAddr(uint32_t ip, uint8_t out[36]);
// G4: u64 machine id from an XNADDR (guest-order bytes).
uint64_t MachineId(const uint8_t xnaddr[36]);

// 198.18.0.0/15, 198.19.0.0/16 (fake / server addresses), 127/8, 0, broadcast.
bool IsFakeOrLocal(uint32_t ip);

// G4 peer table.
void RegisterPeer(uint32_t ip, const uint8_t xnaddr[36], uint64_t xnkid);
bool LookupPeer(uint32_t ip, uint8_t xnaddr[36], uint64_t* xnkid);
void UnregisterPeer(uint32_t ip);

// Secure IN_ADDRs (W11 spec): the title only connects / converts addresses whose first octet
// is 0. XnAddrToInAddr hands out secure = ip & 0x00FFFFFF (next free value on a collision,
// never 0); sockets map secure <-> real at the sendto / recvfrom boundary.
uint32_t SecureFor(uint32_t real_ip);
bool RealForSecure(uint32_t secure, uint32_t* real_ip);
uint32_t MapOutgoing(uint32_t addr);     // secure -> real (else unchanged)
uint32_t MapIncoming(uint32_t real_ip);  // a peer's real source -> its secure address (registers on the fly)

// G6 QoS. Listen: flags 0x01 enable, 0x02 disable, 0x04 set data, 0x10 release.
void QosListen(uint64_t xnkid, const uint8_t* data, uint32_t size, uint32_t flags);
bool QosListenStats(uint64_t xnkid, uint32_t out[7]);  // dwSizeOfStruct ... dwNumProbeRepliesSent
struct QosProbeResult {
  bool contacted = false;
  uint16_t xmit = 0, recv = 0, rtt_min = 0, rtt_med = 0;
  uint8_t data[512];
  uint32_t data_len = 0;
};
// Blocking (up to about 1.5 s); call from a worker thread.
void QosProbe(uint32_t ip, uint64_t xnkid, int probes, QosProbeResult* out);

// G8 / G14: one-shot invite from XDR_INVITE_FILE: copies the 0x54-byte guest-order
// XINVITE_INFO, renames the file to <file>.done, returns true once per file.
bool TakeInvite(uint8_t out[0x54]);
bool TakeInviteFrom(const std::string& path, uint8_t out[0x54]);
// PLAN_ROSTER X3: an invite that arrived over the notice link; TakeInvite answers it first (once). A newer offer replaces it.
void OfferInvite(const uint8_t bytes[0x54]);
bool HasOfferedInvite();

// G3: "a.b.c.d/n,..." -> (net, mask) pairs in host order; false on a bad item.
bool ParseCidrs(const std::string& list, std::vector<std::pair<uint32_t, uint32_t>>* out);
bool InCidrs(const std::vector<std::pair<uint32_t, uint32_t>>& cidrs, uint32_t ip);

// Logs "XDR: mp selftest N checks PASS|FAIL" (XDR_PINE_SELFTEST=1 runs it at boot).
void SelfTest();

// G17: a 1 s watcher that calls `post` while <path> exists with 0x54 bytes (the title polls
// 0x58023 only after the notification XN_LIVE_INVITE_ACCEPTED; the answer consumes the file).
// The first post of each new file (size + mtime) is logged. Stopped by the destructor.
class InviteWatcher {
 public:
  InviteWatcher(const std::string& path, std::function<void()> post);
  ~InviteWatcher();

 private:
  struct Impl;
  Impl* impl_;
};

// G19: XDR_XLOG=1 per-call log of the XNet functions: the first 50 per function, then 100, 1000, ...
void XnetLog(const char* fn, const std::string& args, uint32_t ret);
// Real peer address: not 0 / loopback / broadcast / 198.18.0.0/15, and in XDR_PEER_CIDRS when that is set.
bool IsPeerAddr(uint32_t ip);

// G15: XDR_XLOG=1.
void LogMessage(uint32_t app, uint32_t msg, uint32_t len, uint32_t ret);

}  // namespace mp
}  // namespace xdr
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_XDR_MP_H_
