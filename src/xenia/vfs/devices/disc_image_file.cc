/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/vfs/devices/disc_image_file.h"

#include <algorithm>
#include <cstring>

#include "xenia/base/logging.h"
#include "xenia/vfs/devices/disc_image_entry.h"

namespace xe {
namespace vfs {

using XdrOverlayRegion = DiscImageEntry::XdrOverlay::Region;

DiscImageFile::DiscImageFile(uint32_t file_access, DiscImageEntry* entry)
    : File(file_access, entry), entry_(entry) {}

DiscImageFile::~DiscImageFile() = default;

void DiscImageFile::Destroy() { delete this; }

X_STATUS DiscImageFile::ReadSync(void* buffer, size_t buffer_length,
                                 size_t byte_offset, size_t* out_bytes_read) {
  if (const auto* ov = entry_->xdr_overlay()) {
    // XeniaDestiny (P10): disc bytes, zeros past the disc file's end, then the overlay regions on top.
    if (byte_offset >= ov->new_size) {
      return X_STATUS_END_OF_FILE;
    }
    size_t n = size_t(std::min<uint64_t>(buffer_length, ov->new_size - byte_offset));
    uint8_t* dst = static_cast<uint8_t*>(buffer);
    size_t from_disc = 0;
    if (byte_offset < ov->base_size) {
      from_disc = size_t(std::min<uint64_t>(n, ov->base_size - byte_offset));
      std::memcpy(dst, entry_->mmap()->data() + entry_->data_offset() + byte_offset, from_disc);
    }
    if (from_disc < n) {
      std::memset(dst + from_disc, 0, n - from_disc);
    }
    if (ov->opened.fetch_add(1) == 0) {
      XELOGI("XDR: content overlay: {} is being read (overlay size {} bytes)", entry_->path(), ov->new_size);
    }
    uint64_t lo = byte_offset, hi = byte_offset + n;
    auto it = std::partition_point(ov->regions.begin(), ov->regions.end(),
                                   [&](const XdrOverlayRegion& r) { return r.offset + r.length <= lo; });
    for (; it != ov->regions.end() && it->offset < hi; ++it) {
      if (ov->region_hits.fetch_add(1) == 0) {
        XELOGI("XDR: content overlay: first read of an overlay region of {} (offset {:X}, {} bytes)", entry_->path(), it->offset, it->length);
      }
      uint64_t a = std::max(lo, it->offset), b = std::min(hi, it->offset + it->length);
      std::memcpy(dst + (a - lo), ov->file->data() + it->src + (a - it->offset), size_t(b - a));
    }
    *out_bytes_read = n;
    return X_STATUS_SUCCESS;
  }
  if (byte_offset >= entry_->size()) {
    return X_STATUS_END_OF_FILE;
  }
  size_t real_offset = entry_->data_offset() + byte_offset;
  size_t real_length =
      std::min(buffer_length, entry_->data_size() - byte_offset);
  std::memcpy(buffer, entry_->mmap()->data() + real_offset, real_length);
  *out_bytes_read = real_length;
  return X_STATUS_SUCCESS;
}

}  // namespace vfs
}  // namespace xe
