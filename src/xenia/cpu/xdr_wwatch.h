/**
 * XeniaDestiny (PT2-D round 3, 2026-10-13): write watch on guest memory, Linux only.
 * Off unless the GPU control file sets `wwatch=<guest address>[,<length>]`. Then the host pages
 * covering the range are mapped read-only; a guest store into one of them faults, the store is
 * completed with the page writable, a single-step (trap flag) re-protects the page, and a hit is
 * recorded with the host RIP and the value at the address after the store. Poll() (command
 * processor thread) maps each host RIP to the guest function and guest PC and logs it.
 */
#ifndef XENIA_CPU_XDR_WWATCH_H_
#define XENIA_CPU_XDR_WWATCH_H_

#include <cstdint>

namespace xe {
class Memory;
namespace cpu {
class Processor;
namespace xdr_wwatch {

// Called from the Processor constructor.
void SetProcessor(Processor* processor, Memory* memory);

// Disarms first. guest_address 0 = off. Arms the 4 KB pages covering [guest_address,
// guest_address + length). max_hits caps the hits (1..256); at the cap the pages are released.
void Control(uint32_t guest_address, uint32_t length, uint32_t max_hits);

// Logs the hits recorded since the last call. Cheap when nothing is armed or pending.
void Poll();

}  // namespace xdr_wwatch
}  // namespace cpu
}  // namespace xe

#endif  // XENIA_CPU_XDR_WWATCH_H_
