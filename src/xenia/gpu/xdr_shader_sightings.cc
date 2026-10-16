/**
 * XeniaDestiny: shader sightings log (see xdr_shader_sightings.h).
 */
#include "xenia/gpu/xdr_shader_sightings.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"

DEFINE_string(xdr_shader_sightings, "",
              "XeniaDestiny: file to append shader sightings to (same as the env "
              "XDR_SHADER_SIGHTINGS; the env wins). Empty = off.",
              "GPU");

namespace xe {
namespace gpu {
namespace xdr_sightings {

namespace {
struct State {
  FILE* file = nullptr;
  std::mutex mutex;
  uint32_t lines = 0;
  std::chrono::steady_clock::time_point boot = std::chrono::steady_clock::now();
  State() {
    const char* path = std::getenv("XDR_SHADER_SIGHTINGS");
    if (!(path && *path)) {
      path = cvars::xdr_shader_sightings.c_str();
    }
    if (path && *path) {
      file = std::fopen(path, "a");
      if (file) {
        XELOGI("XDR: shader sightings -> {}", path);
      }
    }
  }
};
State& S() {
  static State s;
  return s;
}
}  // namespace

bool Enabled() { return S().file != nullptr; }

void Record(bool pixel, uint64_t hash, uint32_t guest_address,
            uint32_t dwords) {
  State& s = S();
  if (!s.file) {
    return;
  }
  std::lock_guard<std::mutex> lock(s.mutex);
  if (s.lines >= 20000) {
    return;
  }
  ++s.lines;
  long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - s.boot)
                     .count();
  std::fprintf(s.file, "%lld\t%s\t%016llX\t%08X\t%u\n", ms, pixel ? "ps" : "vs",
               (unsigned long long)hash, guest_address, dwords);
  std::fflush(s.file);
}

}  // namespace xdr_sightings
}  // namespace gpu
}  // namespace xe
