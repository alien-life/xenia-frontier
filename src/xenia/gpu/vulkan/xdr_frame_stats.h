/**
 * XeniaDestiny (SC-B): per-frame cost accumulators for the "XDR: hitch-why" line. Command processor thread only
 * (the pipeline cache, texture cache and command processor all run their GPU work there). Reset after every swap.
 */
#ifndef XENIA_GPU_VULKAN_XDR_FRAME_STATS_H_
#define XENIA_GPU_VULKAN_XDR_FRAME_STATS_H_

#include <cstdint>

namespace xe {
namespace gpu {
namespace vulkan {

struct XdrFrameStats {
  uint64_t pipeline_wait_ticks = 0;
  uint64_t translate_ticks = 0;
  uint64_t draw_creations = 0;
  uint64_t texture_bytes = 0, texture_count = 0, texture_ticks = 0;
  uint64_t resolves = 0;
  uint64_t readbacks = 0, readback_ticks = 0;
  uint64_t submissions = 0;
  uint64_t swap = 0;  // the current swap number, for the counter lines
  uint64_t draws = 0;  // XeniaDestiny (AU2): draws in this frame (end-to-end audio probe)
};
inline XdrFrameStats& XdrFrame() {
  static XdrFrameStats stats;
  return stats;
}

}  // namespace vulkan
}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_VULKAN_XDR_FRAME_STATS_H_
