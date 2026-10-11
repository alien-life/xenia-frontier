/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_VFS_DEVICES_DISC_IMAGE_ENTRY_H_
#define XENIA_VFS_DEVICES_DISC_IMAGE_ENTRY_H_

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "xenia/base/mapped_memory.h"
#include "xenia/vfs/entry.h"

namespace xe {
namespace vfs {

class DiscImageDevice;

class DiscImageEntry : public Entry {
 public:
  DiscImageEntry(Device* device, Entry* parent, const std::string_view path,
                 MappedMemory* mmap);
  ~DiscImageEntry() override;

  static std::unique_ptr<DiscImageEntry> Create(Device* device, Entry* parent,
                                                const std::string_view name,
                                                MappedMemory* mmap);

  MappedMemory* mmap() const { return mmap_; }
  size_t data_offset() const { return data_offset_; }
  size_t data_size() const { return data_size_; }

  X_STATUS Open(uint32_t desired_access, File** out_file) override;

  // XeniaDestiny (P10): a sparse overlay laid over the disc file by XDR_CONTENT_OVERLAY (disc_image_device.cc). The file then
  // reads as `new_size` bytes: the disc's bytes up to `base_size`, zeros past it, with `regions` (offsets into `file`) on top.
  struct XdrOverlay {
    struct Region {
      uint64_t offset, length, src;
    };
    std::unique_ptr<MappedMemory> file;  // the delta file, or the replacement file (one region, base_size 0)
    uint64_t base_size = 0;
    uint64_t new_size = 0;
    std::vector<Region> regions;  // sorted by offset, disjoint, inside new_size
    mutable std::atomic<uint32_t> opened{0}, region_hits{0};  // log evidence: the first read, the first read of a region
  };
  const XdrOverlay* xdr_overlay() const { return xdr_overlay_.get(); }

  bool can_map() const override { return !xdr_overlay_; }
  std::unique_ptr<MappedMemory> OpenMapped(MappedMemory::Mode mode,
                                           size_t offset,
                                           size_t length) override;

 private:
  friend class DiscImageDevice;

  std::shared_ptr<XdrOverlay> xdr_overlay_;  // XeniaDestiny (P10)
  MappedMemory* mmap_;
  size_t data_offset_;
  size_t data_size_;
};

}  // namespace vfs
}  // namespace xe

#endif  // XENIA_VFS_DEVICES_DISC_IMAGE_ENTRY_H_
