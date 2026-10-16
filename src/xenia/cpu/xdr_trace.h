/**
 * XeniaDestiny: guest function entry tracer. XDR_TRACE_ADDRS=addr[:dumpreg:len],...
 * (hex guest function entries, up to 32; dumpreg = r-register number, len = bytes 1..256)
 * makes the x64 JIT emit a call to Hook() in the prolog of each listed function, which logs
 *   XDR: trace <addr> #<n> t=<guest thread id> lr=<lr> r3=.. r10=.. [r<k>+0: <hex bytes>]
 * on the guest thread: the first 200 hits per address, then every 100th. XDR_TRACE_FILE=<path>
 * writes the lines to that file instead of the log. Unset = no code emitted, no cost.
 * (With XDR_PINE_SELFTEST=1 and no XDR_TRACE_ADDRS, the CRT strncmp 0x83127F40 is traced so the
 * xcall self-test can check the hook.) Functions already compiled are not retraced.
 * XDR_TRACE_BT=1 appends the guest back chain to each logged line: bt=<lr>,<ra1>,... (up to 16
 * frames; ra_i = the LR saved at -8 of the next back-chain frame, as Destiny's prologues store it).
 */
#ifndef XENIA_CPU_XDR_TRACE_H_
#define XENIA_CPU_XDR_TRACE_H_

#include <cstdint>
#include <functional>

namespace xe {
namespace cpu {
namespace xdr_trace {

bool IsTraced(uint32_t guest_address);  // cheap; false when the env is unset and no hook is registered

// XeniaDestiny (SC-B, PLAN_SHADERS): a C++ handler bound to a guest function entry. Like a traced
// address, the JIT emits the call in the prolog of the function (only functions compiled after the
// registration are hooked, so register before the title runs); the handler gets the PPCContext*
// (as void*, cast to xe::cpu::ppc::PPCContext*) and the entry address, on the guest thread, and must
// not block for long or throw. A registered address is never logged by the tracer unless it is also
// in XDR_TRACE_ADDRS. Thread-safe; handlers are never removed.
using HookHandler = std::function<void(void* ppc_context, uint32_t guest_address)>;
void RegisterHook(uint32_t guest_address, HookHandler handler);
uint64_t Hook(void* raw_context, uint64_t guest_address);
uint64_t Hits(uint32_t guest_address);
// XeniaDestiny (PT3-B2): zeroes the per-address hit counters (ctl tracereset=1),
// so the next 200 hits per address are logged again.
void ResetCounters();

}  // namespace xdr_trace
}  // namespace cpu
}  // namespace xe

#endif  // XENIA_CPU_XDR_TRACE_H_
