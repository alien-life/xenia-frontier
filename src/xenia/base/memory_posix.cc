/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/base/memory.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <cstddef>
#include <mutex>  // XeniaDestiny: posix shared views
#include <vector>  // XeniaDestiny: posix shared views

#include "xenia/base/math.h"
#include "xenia/base/platform.h"
#include "xenia/base/string.h"

#if XE_PLATFORM_ANDROID
#include <dlfcn.h>
#include <linux/ashmem.h>
#include <string.h>
#include <sys/ioctl.h>

#include "xenia/base/main_android.h"
#endif

namespace xe {
namespace memory {

#if XE_PLATFORM_ANDROID
// May be null if no dynamically loaded functions are required.
static void* libandroid_;
// API 26+.
static int (*android_ASharedMemory_create_)(const char* name, size_t size);

void AndroidInitialize() {
  if (xe::GetAndroidApiLevel() >= 26) {
    libandroid_ = dlopen("libandroid.so", RTLD_NOW);
    assert_not_null(libandroid_);
    if (libandroid_) {
      android_ASharedMemory_create_ =
          reinterpret_cast<decltype(android_ASharedMemory_create_)>(
              dlsym(libandroid_, "ASharedMemory_create"));
      assert_not_null(android_ASharedMemory_create_);
    }
  }
}

void AndroidShutdown() {
  android_ASharedMemory_create_ = nullptr;
  if (libandroid_) {
    dlclose(libandroid_);
    libandroid_ = nullptr;
  }
}
#endif

size_t page_size() { return getpagesize(); }
size_t allocation_granularity() { return page_size(); }

uint32_t ToPosixProtectFlags(PageAccess access) {
  switch (access) {
    case PageAccess::kNoAccess:
      return PROT_NONE;
    case PageAccess::kReadOnly:
      return PROT_READ;
    case PageAccess::kReadWrite:
      return PROT_READ | PROT_WRITE;
    case PageAccess::kExecuteReadOnly:
      return PROT_READ | PROT_EXEC;
    case PageAccess::kExecuteReadWrite:
      return PROT_READ | PROT_WRITE | PROT_EXEC;
    default:
      assert_unhandled_case(access);
      return PROT_NONE;
  }
}

bool IsWritableExecutableMemorySupported() { return true; }

// XeniaDestiny: posix shared views. Upstream mapped every file view as
// private anonymous memory (ignoring the file) and re-mmapped every commit with
// MAP_FIXED|MAP_ANONYMOUS, so the guest's virtual views (0xA/0xC/0xE...) and the
// physical view the GPU reads were separate memory. Views are now MAP_SHARED
// aliases of one memfd, and a commit at a fixed address is an mprotect, as in
// xenia-canary.
static std::mutex file_views_mutex_;
static std::vector<std::pair<uintptr_t, uintptr_t>> file_views_;

static bool IsInFileView(const void* base_address, size_t length) {
  uintptr_t begin = reinterpret_cast<uintptr_t>(base_address);
  uintptr_t end = begin + length;
  std::lock_guard<std::mutex> lock(file_views_mutex_);
  for (const auto& view : file_views_) {
    if (begin < view.second && end > view.first) {
      return true;
    }
  }
  return false;
}

void* AllocFixed(void* base_address, size_t length,
                 AllocationType allocation_type, PageAccess access) {
  uint32_t prot = ToPosixProtectFlags(access);
  if (base_address != nullptr &&
      (allocation_type == AllocationType::kCommit ||
       IsInFileView(base_address, length))) {
    // XeniaDestiny: posix shared views - committing inside an existing
    // reservation or file view only changes the protection, so the pages keep
    // their backing (and their contents).
    return Protect(base_address, length, access) ? base_address : nullptr;
  }
  int flags = MAP_PRIVATE | MAP_ANONYMOUS;
  if (base_address != nullptr) {
    flags |= MAP_FIXED_NOREPLACE;
  }
  void* result = mmap(base_address, length, prot, flags, -1, 0);
  if (result == MAP_FAILED) {
    return nullptr;
  }
  if (base_address != nullptr && result != base_address) {
    // Kernels before 4.17 treat MAP_FIXED_NOREPLACE as a hint.
    munmap(result, length);
    return nullptr;
  }
  return result;
}

bool DeallocFixed(void* base_address, size_t length,
                  DeallocationType deallocation_type) {
  // XeniaDestiny: posix shared views - never punch holes into a file view.
  if (IsInFileView(base_address, length ? length : 1)) {
    if (deallocation_type == DeallocationType::kDecommit && length) {
      return Protect(base_address, length, PageAccess::kNoAccess);
    }
    return false;
  }
  return munmap(base_address, length) == 0;
}

bool Protect(void* base_address, size_t length, PageAccess access,
             PageAccess* out_old_access) {
  // Linux does not have a syscall to query memory permissions.
  assert_null(out_old_access);

  uint32_t prot = ToPosixProtectFlags(access);
  return mprotect(base_address, length, prot) == 0;
}

bool QueryProtect(void* base_address, size_t& length, PageAccess& access_out) {
  return false;
}

FileMappingHandle CreateFileMappingHandle(const std::filesystem::path& path,
                                          size_t length, PageAccess access,
                                          bool commit) {
#if XE_PLATFORM_ANDROID
  // TODO(Triang3l): Check if memfd can be used instead on API 30+.
  if (android_ASharedMemory_create_) {
    int sharedmem_fd = android_ASharedMemory_create_(path.c_str(), length);
    return sharedmem_fd >= 0 ? sharedmem_fd : kFileMappingHandleInvalid;
  }

  // Use /dev/ashmem on API versions below 26, which added ASharedMemory.
  // /dev/ashmem was disabled on API 29 for apps targeting it.
  // https://chromium.googlesource.com/chromium/src/+/master/third_party/ashmem/ashmem-dev.c
  int ashmem_fd = open("/" ASHMEM_NAME_DEF, O_RDWR);
  if (ashmem_fd < 0) {
    return kFileMappingHandleInvalid;
  }
  char ashmem_name[ASHMEM_NAME_LEN];
  strlcpy(ashmem_name, path.c_str(), xe::countof(ashmem_name));
  if (ioctl(ashmem_fd, ASHMEM_SET_NAME, ashmem_name) < 0 ||
      ioctl(ashmem_fd, ASHMEM_SET_SIZE, length) < 0) {
    close(ashmem_fd);
    return kFileMappingHandleInvalid;
  }
  return ashmem_fd;
#else
  int oflag;
  switch (access) {
    case PageAccess::kNoAccess:
      oflag = 0;
      break;
    case PageAccess::kReadOnly:
    case PageAccess::kExecuteReadOnly:
      oflag = O_RDONLY;
      break;
    case PageAccess::kReadWrite:
    case PageAccess::kExecuteReadWrite:
      oflag = O_RDWR;
      break;
    default:
      assert_always();
      return kFileMappingHandleInvalid;
  }
  // XeniaDestiny: posix shared views - memfd first. /dev/shm is mounted noexec
  // in containers, which would make the code cache's PROT_EXEC view fail, and
  // a memfd is not limited by the /dev/shm size.
  {
    unsigned int memfd_flags = MFD_CLOEXEC;
#ifdef MFD_EXEC
    if (access == PageAccess::kExecuteReadOnly ||
        access == PageAccess::kExecuteReadWrite) {
      memfd_flags |= MFD_EXEC;
    }
#endif
    int fd = memfd_create(path.c_str(), memfd_flags);
    if (fd < 0) {
      fd = memfd_create(path.c_str(), MFD_CLOEXEC);
    }
    if (fd >= 0) {
      if (ftruncate64(fd, length) == 0) {
        return fd;
      }
      close(fd);
    }
  }
  oflag |= O_CREAT;
  auto full_path = "/" / path;
  int ret = shm_open(full_path.c_str(), oflag, 0777);
  if (ret < 0) {
    return kFileMappingHandleInvalid;
  }
  if (ftruncate64(ret, length) != 0) {
    close(ret);
    shm_unlink(full_path.c_str());
    return kFileMappingHandleInvalid;
  }
  return ret;
#endif
}

void CloseFileMappingHandle(FileMappingHandle handle,
                            const std::filesystem::path& path) {
  close(handle);
#if !XE_PLATFORM_ANDROID
  auto full_path = "/" / path;
  shm_unlink(full_path.c_str());
#endif
}

void* MapFileView(FileMappingHandle handle, void* base_address, size_t length,
                  PageAccess access, size_t file_offset) {
  // XeniaDestiny: posix shared views - map the file itself, shared, at exactly
  // the requested address (or fail so the caller can try another base).
  uint32_t prot = ToPosixProtectFlags(access);
  int flags = MAP_SHARED;
  if (base_address != nullptr) {
    flags |= MAP_FIXED_NOREPLACE;
  }
  void* result = mmap64(base_address, length, prot, flags, handle, file_offset);
  if (result == MAP_FAILED) {
    return nullptr;
  }
  if (base_address != nullptr && result != base_address) {
    munmap(result, length);
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> lock(file_views_mutex_);
    file_views_.emplace_back(reinterpret_cast<uintptr_t>(result),
                             reinterpret_cast<uintptr_t>(result) + length);
  }
  return result;
}

bool UnmapFileView(FileMappingHandle handle, void* base_address,
                   size_t length) {
  {
    // XeniaDestiny: posix shared views - forget the range.
    std::lock_guard<std::mutex> lock(file_views_mutex_);
    uintptr_t begin = reinterpret_cast<uintptr_t>(base_address);
    for (auto it = file_views_.begin(); it != file_views_.end(); ++it) {
      if (it->first == begin) {
        file_views_.erase(it);
        break;
      }
    }
  }
  return munmap(base_address, length) == 0;
}

}  // namespace memory
}  // namespace xe
