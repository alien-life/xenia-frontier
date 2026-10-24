/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2017 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/base/debugging.h"

#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstring>
#include <iostream>
#include <mutex>

#include "xenia/base/string_buffer.h"

namespace xe {
namespace debugging {

// XeniaDestiny (XMA-H1): Emulator::ExceptionCallback calls this from the SIGSEGV
// / SIGILL handler, so only async-signal-safe calls: open / read / close into a
// stack buffer (it was std::ifstream + std::getline + std::istringstream,
// which allocate). Same answer: the TracerPid of /proc/self/status is not 0.
bool IsDebuggerAttached() {
  const int saved_errno = errno;
  bool attached = false;
  int fd = open("/proc/self/status", O_RDONLY | O_CLOEXEC);
  if (fd >= 0) {
    char buf[4096];
    size_t len = 0;
    while (len < sizeof(buf) - 1) {
      ssize_t r = read(fd, buf + len, sizeof(buf) - 1 - len);
      if (r < 0 && errno == EINTR) {
        continue;
      }
      if (r <= 0) {
        break;
      }
      len += size_t(r);
    }
    close(fd);
    buf[len] = '\0';
    static const char kKey[] = "TracerPid:";
    const char* line = buf;
    while (line && *line) {
      if (std::strncmp(line, kKey, sizeof(kKey) - 1) == 0) {
        const char* v = line + sizeof(kKey) - 1;
        while (*v == ' ' || *v == '\t') {
          ++v;
        }
        attached = *v >= '1' && *v <= '9';
        break;
      }
      line = std::strchr(line, '\n');
      if (line) {
        ++line;
      }
    }
  }
  errno = saved_errno;
  return attached;
}

void Break() {
  static std::once_flag flag;
  std::call_once(flag, []() {
    // Install handler for sigtrap only once
    std::signal(SIGTRAP, [](int) {
      // Forward signal to default handler after being caught
      std::signal(SIGTRAP, SIG_DFL);
    });
  });
  std::raise(SIGTRAP);
}

namespace internal {
void DebugPrint(const char* s) { std::clog << s << std::endl; }
}  // namespace internal

}  // namespace debugging
}  // namespace xe
