/**
 * XeniaDestiny: shader intake queue (see xdr_shader_intake.h).
 */
#include "xenia/gpu/xdr_shader_intake.h"

#include <cstring>

namespace xe {
namespace gpu {

bool XdrShaderIntake::Push(xenos::ShaderType type, uint64_t hash,
                           const void* guest_endian_bytes, size_t byte_count) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!seen_.insert(hash).second) {
    return false;
  }
  XdrShaderIntakeItem& item = items_.emplace_back();
  item.type = type;
  item.hash = hash;
  count_.fetch_add(1);
  item.ucode.resize(byte_count);
  std::memcpy(item.ucode.data(), guest_endian_bytes, byte_count);
  return true;
}

size_t XdrShaderIntake::Drain(std::vector<XdrShaderIntakeItem>& out) {
  std::lock_guard<std::mutex> lock(mutex_);
  size_t n = items_.size();
  for (auto& item : items_) {
    out.push_back(std::move(item));
  }
  items_.clear();
  count_.store(0);
  return n;
}

bool XdrShaderIntake::Empty() { return count_.load() == 0; }

XdrShaderIntake& XdrIntake() {
  static XdrShaderIntake intake;
  return intake;
}

}  // namespace gpu
}  // namespace xe
