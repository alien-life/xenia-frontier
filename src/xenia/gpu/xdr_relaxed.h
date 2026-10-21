/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

// XeniaDestiny (perf, CF2, 2026-10-21; research/release/perf/NOTES_CF2.md):
// single-copy-atomic, relaxed loads and stores of the page bitmaps that the
// global critical region protects (SharedMemory's valid bits, TextureCache's
// scaled resolve pages and the textures' outdated flags). Every write of these
// words stays under the global lock as upstream; the stores only make the word
// a single store, so the command processor thread can read it without the
// lock (the --xdr_shared_memory_fastpath check). On x86-64 both compile to a
// plain mov, the same code as the plain accesses they replace.

#ifndef XENIA_GPU_XDR_RELAXED_H_
#define XENIA_GPU_XDR_RELAXED_H_

#include <type_traits>

#include "xenia/base/cvar.h"
#include "xenia/base/platform.h"

DECLARE_bool(xdr_shared_memory_fastpath);

namespace xe {
namespace gpu {

template <typename T>
inline T XdrLoadRelaxed(const T& value) {
#if XE_COMPILER_MSVC
  // An aligned volatile load of up to 8 bytes is one mov on x64.
  return *reinterpret_cast<const volatile T*>(&value);
#else
  return __atomic_load_n(&value, __ATOMIC_RELAXED);
#endif
}

template <typename T>
inline void XdrStoreRelaxed(T& destination, std::common_type_t<T> value) {
#if XE_COMPILER_MSVC
  *reinterpret_cast<volatile T*>(&destination) = value;
#else
  __atomic_store_n(&destination, value, __ATOMIC_RELAXED);
#endif
}

}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_XDR_RELAXED_H_
