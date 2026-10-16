/**
 * XeniaDestiny (SC-B, PLAN_SHADERS): thread-safe queue of shaders the game created (captured by
 * the xdr_shader_hook handler on a guest thread). The command processor thread drains it at
 * submission boundaries (VulkanPipelineCache::XdrPump) and loads the shaders ahead of any draw.
 */
#ifndef XENIA_GPU_XDR_SHADER_INTAKE_H_
#define XENIA_GPU_XDR_SHADER_INTAKE_H_

#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_set>
#include <vector>

#include "xenia/gpu/xenos.h"

namespace xe {
namespace gpu {

struct XdrShaderIntakeItem {
  xenos::ShaderType type;
  uint64_t hash;                 // XXH3_64bits over the guest-endian bytes
  std::vector<uint8_t> ucode;    // guest (big-endian) byte order, as in guest memory
};

class XdrShaderIntake {
 public:
  // Any thread. Returns false if this hash was already pushed (nothing copied).
  bool Push(xenos::ShaderType type, uint64_t hash, const void* guest_endian_bytes,
            size_t byte_count);
  // Moves everything queued into `out` (appends). Returns the number moved.
  size_t Drain(std::vector<XdrShaderIntakeItem>& out);
  bool Empty();

 private:
  std::atomic<size_t> count_{0};  // lock-free emptiness test
  std::mutex mutex_;
  std::vector<XdrShaderIntakeItem> items_;
  std::unordered_set<uint64_t> seen_;
};

XdrShaderIntake& XdrIntake();

}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_XDR_SHADER_INTAKE_H_
