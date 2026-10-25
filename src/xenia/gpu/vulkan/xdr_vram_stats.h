/**
 * XeniaDestiny (XTC-FPS, research/playtest/pt_20261025/NOTES_XTC_FPS.md): video
 * memory bookkeeping for the "XDR: vram" line (--xdr_vram_log). Host render
 * targets are created and destroyed on the command processor thread only.
 */
#ifndef XENIA_GPU_VULKAN_XDR_VRAM_STATS_H_
#define XENIA_GPU_VULKAN_XDR_VRAM_STATS_H_

#include <cstdint>

namespace xe {
namespace gpu {
namespace vulkan {

struct XdrVramStats {
  uint64_t render_target_count = 0;
  uint64_t render_target_bytes = 0;
  uint64_t render_targets_created = 0;  // ever, for the growth per load
};
inline XdrVramStats& XdrVram() {
  static XdrVramStats stats;
  return stats;
}

}  // namespace vulkan
}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_VULKAN_XDR_VRAM_STATS_H_
