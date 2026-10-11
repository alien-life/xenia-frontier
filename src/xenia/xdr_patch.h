/**
 * XeniaDestiny: client memory patch applier (P10). Not part of upstream Xenia.
 *
 * Reads the patch files named by XDR_PATCH_FILES (format xdr-patch/1, XeniaDestiny/research/impl/p10/PATCH_FORMAT.md):
 *   - "boot" patches are applied when the title module is launched (the moment of XDR_POKE, before any guest code is
 *     translated), each only if every site holds its `orig` bytes;
 *   - "world" patches are applied at the game loop's safe point (the thread xcall uses) while a memory condition holds and
 *     restored when it stops; "manual" ones only through the control channel ($XDR_DUMP_DIR/xdr_patch.ctl, xpatch.py).
 *   - XDR_PATCH_JIT=1 lets code patches outside boot work: the translated functions covering the address are invalidated.
 * Everything is inert unless XDR_PATCH_FILES is set: SafePoint() is one relaxed atomic load.
 */

#ifndef XENIA_XDR_PATCH_H_
#define XENIA_XDR_PATCH_H_

#include <atomic>
#include <cstdint>

namespace xe {
class Emulator;
namespace xdr_patch {

// 0 = off (default). Set by ApplyBoot when XDR_PATCH_FILES is non-empty.
extern std::atomic<uint32_t> g_active;
void OnSafePoint();

// The hook: place next to xdr_xcall::SafePoint() (the game loop calls it about 30 times a second).
inline void SafePoint() {
  if (g_active.load(std::memory_order_relaxed)) {
    OnSafePoint();
  }
}

// Called by KernelState::LaunchModule right after the XDR_POKE pokes: loads the files, applies the boot patches (a read-only
// XEX page is made writable for the write and put back). No-op unless XDR_PATCH_FILES is set.
void ApplyBoot(Emulator* emulator);

}  // namespace xdr_patch
}  // namespace xe

#endif  // XENIA_XDR_PATCH_H_
