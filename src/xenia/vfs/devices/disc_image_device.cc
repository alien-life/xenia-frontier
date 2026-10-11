/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/vfs/devices/disc_image_device.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/literals.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/utf8.h"
#include "xenia/vfs/devices/disc_image_entry.h"

namespace xe {
namespace vfs {

using namespace xe::literals;

const size_t kXESectorSize = 2_KiB;

DiscImageDevice::DiscImageDevice(const std::string_view mount_path,
                                 const std::filesystem::path& host_path)
    : Device(mount_path), name_("GDFX"), host_path_(host_path) {}

DiscImageDevice::~DiscImageDevice() = default;

bool DiscImageDevice::Initialize() {
  mmap_ = MappedMemory::Open(host_path_, MappedMemory::Mode::kRead);
  if (!mmap_) {
    XELOGE("Disc image could not be mapped");
    return false;
  }

  ParseState state = {0};
  state.ptr = mmap_->data();
  state.size = mmap_->size();
  auto result = Verify(&state);
  if (result != Error::kSuccess) {
    XELOGE("Failed to verify disc image header: {}", result);
    return false;
  }

  result = ReadAllEntries(&state, state.ptr + state.root_offset);
  if (result != Error::kSuccess) {
    XELOGE("Failed to read all GDFX entries: {}", result);
    return false;
  }

  ApplyContentOverlay();  // XeniaDestiny (P10): inert unless XDR_CONTENT_OVERLAY is set

  return true;
}

void DiscImageDevice::Dump(StringBuffer* string_buffer) {
  auto global_lock = global_critical_region_.Acquire();
  root_entry_->Dump(string_buffer, 0);
}

Entry* DiscImageDevice::ResolvePath(const std::string_view path) {
  // The filesystem will have stripped our prefix off already, so the path will
  // be in the form:
  // some\PATH.foo
  XELOGFS("DiscImageDevice::ResolvePath({})", path);
  return root_entry_->ResolvePath(path);
}

// XeniaDestiny (P10): XDR_CONTENT_OVERLAY=<dir> lays a host directory over the disc root. <dir>/packages/x.pkg replaces (or adds)
// that disc file; <dir>/packages/x.pkg.delta patches it sparsely. Delta file (little endian): "XDLT", u32 version 1, u64 base_size
// (the disc file's size, checked), u64 new_size, u64 base_hash (FNV-1a 64 of the disc file's first min(base_size, 64 KiB) bytes,
// checked), u32 region_count, u32 data_offset, then region_count x {u64 offset, u64 length}, then the region data in order from
// data_offset. Bytes of the new file not in a region come from the disc file (below base_size) or are zero.
void DiscImageDevice::ApplyContentOverlay() {
  const char* env = std::getenv("XDR_CONTENT_OVERLAY");
  if (!env || !*env) {
    return;
  }
  std::filesystem::path root(env);
  std::error_code ec;
  if (!std::filesystem::is_directory(root, ec)) {
    XELOGE("XDR: content overlay: '{}' is not a directory", env);
    return;
  }
  int logged = 0, applied = 0, refused = 0;
  auto note = [&](const std::string& s, bool bad) {
    if (bad) ++refused;
    if (logged < 100) {
      ++logged;
      XELOGI("XDR: content overlay {}", s);
    }
  };
  for (auto it = std::filesystem::recursive_directory_iterator(root, ec);
       !ec && it != std::filesystem::end(it); it.increment(ec)) {
    if (!it->is_regular_file(ec)) {
      continue;
    }
    std::string rel = std::filesystem::relative(it->path(), root, ec).generic_string();
    bool is_delta = rel.size() > 6 && rel.compare(rel.size() - 6, 6, ".delta") == 0;
    std::string target = is_delta ? rel.substr(0, rel.size() - 6) : rel;
    auto parts = xe::utf8::split_path(target);
    if (parts.empty()) {
      continue;
    }
    DiscImageEntry* parent = static_cast<DiscImageEntry*>(root_entry_.get());
    for (size_t i = 0; parent && i + 1 < parts.size(); ++i) {
      parent = static_cast<DiscImageEntry*>(parent->GetChild(parts[i]));
    }
    if (!parent || !(parent->attributes() & kFileAttributeDirectory)) {
      note(fmt::format("{}: the disc has no directory for it, skipped", rel), true);
      continue;
    }
    auto* existing = static_cast<DiscImageEntry*>(parent->GetChild(parts.back()));
    auto mm = MappedMemory::Open(it->path(), MappedMemory::Mode::kRead);
    if (!mm || !mm->size()) {
      note(fmt::format("{}: cannot be mapped (or is empty), skipped", rel), true);
      continue;
    }
    auto ov = std::make_shared<DiscImageEntry::XdrOverlay>();
    if (is_delta) {
      const uint8_t* d = mm->data();
      uint64_t fsize = mm->size();
      if (!existing || (existing->attributes() & kFileAttributeDirectory)) {
        note(fmt::format("{}: the disc has no such file, skipped", rel), true);
        continue;
      }
      uint32_t version = 0, count = 0, data_off = 0;
      uint64_t base_size = 0, new_size = 0, base_hash = 0;
      if (fsize < 40 || std::memcmp(d, "XDLT", 4) != 0) {
        note(fmt::format("{}: not a delta file, skipped", rel), true);
        continue;
      }
      std::memcpy(&version, d + 4, 4);
      std::memcpy(&base_size, d + 8, 8);
      std::memcpy(&new_size, d + 16, 8);
      std::memcpy(&base_hash, d + 24, 8);
      std::memcpy(&count, d + 32, 4);
      std::memcpy(&data_off, d + 36, 4);
      if (version != 1 || base_size != existing->size()) {
        note(fmt::format("{}: delta is for a {} byte file (version {}), the disc file has {} bytes, skipped", rel, base_size, version, existing->size()), true);
        continue;
      }
      uint64_t h = 0xCBF29CE484222325ull;
      const uint8_t* base = mmap_->data() + existing->data_offset();
      for (uint64_t i = 0, n = std::min<uint64_t>(base_size, 65536); i < n; ++i) {
        h = (h ^ base[i]) * 0x100000001B3ull;
      }
      if (h != base_hash) {
        note(fmt::format("{}: delta was made against another copy of the file (hash mismatch), skipped", rel), true);
        continue;
      }
      bool ok = uint64_t(count) <= 1000000 && 40 + uint64_t(count) * 16 <= data_off && data_off <= fsize;
      uint64_t src = data_off, prev_end = 0;
      for (uint32_t i = 0; ok && i < count; ++i) {
        DiscImageEntry::XdrOverlay::Region r;
        std::memcpy(&r.offset, d + 40 + 16 * uint64_t(i), 8);
        std::memcpy(&r.length, d + 40 + 16 * uint64_t(i) + 8, 8);
        r.src = src;
        src += r.length;
        if (r.offset < prev_end || r.offset + r.length > new_size || src > fsize || r.length == 0) {
          ok = false;
          break;
        }
        prev_end = r.offset + r.length;
        ov->regions.push_back(r);
      }
      if (!ok) {
        note(fmt::format("{}: damaged delta (region table), skipped", rel), true);
        continue;
      }
      ov->base_size = base_size;
      ov->new_size = new_size;
    } else {
      ov->base_size = 0;
      ov->new_size = mm->size();
      ov->regions.push_back({0, mm->size(), 0});
    }
    ov->file = std::move(mm);
    bool replaced = existing != nullptr;
    if (!existing) {
      auto entry = DiscImageEntry::Create(this, parent, std::string(parts.back()), mmap_.get());
      existing = entry.get();
      entry->attributes_ = kFileAttributeNormal | kFileAttributeReadOnly;
      entry->data_offset_ = 0;
      entry->data_size_ = 0;
      entry->create_timestamp_ = entry->access_timestamp_ = entry->write_timestamp_ = 10000 * 11644473600000LL;
      parent->children_.emplace_back(std::move(entry));
    } else if (existing->attributes() & kFileAttributeDirectory) {
      note(fmt::format("{}: is a directory on the disc, skipped", rel), true);
      continue;
    }
    existing->size_ = size_t(ov->new_size);
    existing->allocation_size_ = xe::round_up(size_t(ov->new_size), bytes_per_sector());
    uint64_t nsz = ov->new_size;
    size_t nreg = ov->regions.size();
    existing->xdr_overlay_ = ov;
    ++applied;
    note(fmt::format("{} {} ({} bytes, {} regions)", rel, replaced ? (is_delta ? "patched by delta" : "replaces the disc file") : "is a new file", nsz, nreg), false);
  }
  XELOGI("XDR: content overlay {}: {} files applied, {} refused", env, applied, refused);
}

DiscImageDevice::Error DiscImageDevice::Verify(ParseState* state) {
  // Find sector 32 of the game partition - try at a few points.
  static const size_t likely_offsets[] = {
      0x00000000, 0x0000FB20, 0x00020600, 0x02080000, 0x0FD90000,
  };
  bool magic_found = false;
  for (size_t n = 0; n < xe::countof(likely_offsets); n++) {
    state->game_offset = likely_offsets[n];
    if (VerifyMagic(state, state->game_offset + (32 * kXESectorSize))) {
      magic_found = true;
      break;
    }
  }
  if (!magic_found) {
    // File doesn't have the magic values - likely not a real GDFX source.
    return Error::kErrorFileMismatch;
  }

  // Read sector 32 to get FS state.
  if (state->size < state->game_offset + (32 * kXESectorSize)) {
    return Error::kErrorReadError;
  }
  uint8_t* fs_ptr = state->ptr + state->game_offset + (32 * kXESectorSize);
  state->root_sector = xe::load<uint32_t>(fs_ptr + 20);
  state->root_size = xe::load<uint32_t>(fs_ptr + 24);
  state->root_offset =
      state->game_offset + (state->root_sector * kXESectorSize);
  if (state->root_size < 13 || state->root_size > 32_MiB) {
    return Error::kErrorDamagedFile;
  }

  return Error::kSuccess;
}

bool DiscImageDevice::VerifyMagic(ParseState* state, size_t offset) {
  if (offset >= state->size) {
    return false;
  }

  // Simple check to see if the given offset contains the magic value.
  return std::memcmp(state->ptr + offset, "MICROSOFT*XBOX*MEDIA", 20) == 0;
}

DiscImageDevice::Error DiscImageDevice::ReadAllEntries(
    ParseState* state, const uint8_t* root_buffer) {
  auto root_entry = new DiscImageEntry(this, nullptr, "", mmap_.get());
  root_entry->attributes_ = kFileAttributeDirectory;
  root_entry_ = std::unique_ptr<Entry>(root_entry);

  if (!ReadEntry(state, root_buffer, 0, root_entry)) {
    return Error::kErrorOutOfMemory;
  }

  return Error::kSuccess;
}

bool DiscImageDevice::ReadEntry(ParseState* state, const uint8_t* buffer,
                                uint16_t entry_ordinal,
                                DiscImageEntry* parent) {
  const uint8_t* p = buffer + (entry_ordinal * 4);

  uint16_t node_l = xe::load<uint16_t>(p + 0);
  uint16_t node_r = xe::load<uint16_t>(p + 2);
  size_t sector = xe::load<uint32_t>(p + 4);
  size_t length = xe::load<uint32_t>(p + 8);
  uint8_t attributes = xe::load<uint8_t>(p + 12);
  uint8_t name_length = xe::load<uint8_t>(p + 13);
  auto name_buffer = reinterpret_cast<const char*>(p + 14);

  if (node_l && !ReadEntry(state, buffer, node_l, parent)) {
    return false;
  }

  auto name = std::string(name_buffer, name_length);

  auto entry = DiscImageEntry::Create(this, parent, name, mmap_.get());
  entry->attributes_ = attributes | kFileAttributeReadOnly;
  entry->size_ = length;
  entry->allocation_size_ = xe::round_up(length, bytes_per_sector());

  // Set to January 1, 1970 (UTC) in 100-nanosecond intervals
  entry->create_timestamp_ = 10000 * 11644473600000LL;
  entry->access_timestamp_ = 10000 * 11644473600000LL;
  entry->write_timestamp_ = 10000 * 11644473600000LL;

  if (attributes & kFileAttributeDirectory) {
    // Folder.
    entry->data_offset_ = 0;
    entry->data_size_ = 0;
    if (length) {
      // Not a leaf - read in children.
      if (state->size < state->game_offset + (sector * kXESectorSize)) {
        // Out of bounds read.
        return false;
      }
      // Read child list.
      uint8_t* folder_ptr =
          state->ptr + state->game_offset + (sector * kXESectorSize);
      if (!ReadEntry(state, folder_ptr, 0, entry.get())) {
        return false;
      }
    }
  } else {
    // File.
    entry->data_offset_ = state->game_offset + (sector * kXESectorSize);
    entry->data_size_ = length;
  }

  // Add to parent.
  parent->children_.emplace_back(std::move(entry));

  // Read next file in the list.
  if (node_r && !ReadEntry(state, buffer, node_r, parent)) {
    return false;
  }

  return true;
}

}  // namespace vfs
}  // namespace xe
