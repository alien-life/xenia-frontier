/**
 * XeniaDestiny: xcall - run a guest (game) function with chosen arguments on the
 * game's own thread at a safe point, from the host (PINE ops 0x40-0x42 in
 * xdr_pine.cc). XeniaDestiny/research/admin/PLAN.md section 3 is the contract.
 *
 * The safe point is a hook at the top of one kernel export that the game's
 * simulation thread calls once per frame (see the comment in xdr_xcall.cc for
 * the evidence). Without `--pine xenia` (XDR_PINE_SOCK) nothing is active and the
 * hook is one relaxed atomic load. Not part of upstream Xenia.
 */

#ifndef XENIA_XDR_XCALL_H_
#define XENIA_XDR_XCALL_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

namespace xe {
class Emulator;
namespace xdr_xcall {

// 0 = off (default). Set by Enable().
extern std::atomic<uint32_t> g_active;
void OnSafePoint();

// The hook: place at the top of the chosen export.
inline void SafePoint() {
  if (g_active.load(std::memory_order_relaxed)) {
    OnSafePoint();
  }
}

// XeniaDestiny (P10): true on the game loop's safe-point thread (the one whose name starts with "job #0/"); works with or
// without the xcall channel.
bool OnGameLoopThread();
// Called by XThread::set_name with the name it just built (a private copy).
void NoteThreadName(uint32_t handle, const std::string& name);
// Called by xdr_pine when the PINE server starts. Allocates the scratch area.
void Enable(Emulator* emulator);
// Called before memory is torn down: wakes waiters, deactivates.
void Disable();
// Periodic housekeeping (counter line every 10 s); called from the PINE
// acceptor loop.
void Tick();

constexpr uint32_t kRcOk = 0, kRcRefused = 1, kRcTimeout = 2, kRcNoSafePoint = 3,
                   kRcQueueFull = 4, kRcMalformed = 5, kRcDisabled = 6, kRcBadWrite = 7, kRcGuardFailed = 8;

struct CallRequest {
  uint32_t target;
  uint32_t flags;
  uint32_t timeout_ms;
  uint64_t gpr[8];  // r3..r10
  double fpr[4];    // f1..f4
};
struct CallResult {
  uint32_t rc = kRcMalformed;
  uint64_t r3 = 0;
  double f1 = 0;
  uint32_t wait_ms = 0;
  uint32_t exec_us = 0;
};
// Blocks the calling (PINE client) thread until the call ran or timed out.
void Submit(const CallRequest& req, CallResult* out);
// XDR_SAFEWRITE: runs `work` on the safe-point thread at a safe point (shares the call queue).
void SubmitWork(std::function<void()> work, uint32_t timeout_ms, CallResult* out);
// XeniaDestiny (SA2): a guest call made from INSIDE a SubmitWork work item (so on the safe-point thread, at the safe point): r3..r3+n-1
// = args (n <= 8), the same context save / Execute / restore as a queued call. -> false when not called from a work item or the
// target did not run; *r3 = the guest's r3. For host code that needs a title function between its own reads (xdr_fireteam.cc).
bool CallHere(uint32_t target, const uint64_t* args, int nargs, uint64_t* r3);
// XeniaDestiny (NETOPS-2): CallHere with f1..f(nf) = fprs (nf <= 4); *f1_out = the guest's f1 after the call (may be null).
bool CallHereF(uint32_t target, const uint64_t* args, int nargs, const double* fprs, int nf, uint64_t* r3, double* f1_out);
// 0x41: rc, base, size.
void GetScratch(uint32_t* rc, uint32_t* base, uint32_t* size);
// 0x42: rc, safe_point_hits, safe_point_thread, calls_done, last_rc, queue_len.
void GetStat(uint32_t out[6]);
}  // namespace xdr_xcall
}  // namespace xe

#endif  // XENIA_XDR_XCALL_H_
