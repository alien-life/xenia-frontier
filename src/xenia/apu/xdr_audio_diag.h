/**
 * XeniaDestiny: env-gated audio path diagnostic (FINDINGS X141+).
 * XDR_AUDIO_DIAG=<seconds> logs one "XDR: audio" line per interval with counters and peak levels at each stage:
 *   guest render-driver callbacks -> XAudioSubmitRenderDriverFrame frames -> XMA kicks / decoded frames -> SDL callback.
 * XDR_AUDIO_DUMP=<path> also writes the submitted guest frames (6 ch interleaved float32 LE, 48 kHz) to that file,
 * capped at XDR_AUDIO_DUMP_MAX bytes (default 64 MiB). Off (zero cost beyond one flag test) without the env.
 */
#ifndef XENIA_APU_XDR_AUDIO_DIAG_H_
#define XENIA_APU_XDR_AUDIO_DIAG_H_

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "xenia/base/byte_order.h"
#include "xenia/base/logging.h"

namespace xe {
namespace apu {
namespace xdr_audio {

struct Stats {
  bool enabled = false;
  int64_t interval_ms = 5000;
  std::chrono::steady_clock::time_point t0;
  std::atomic<int64_t> next_report_ms{0};
  std::atomic<uint64_t> registers{0}, callbacks{0}, submits{0}, submit_nz{0};
  std::atomic<uint32_t> submit_peak_bits{0};
  std::atomic<uint64_t> xma_alloc{0}, xma_kicks{0}, xma_work{0}, xma_no_out{0}, xma_no_in{0}, xma_frames{0},
      xma_err{0};
  std::atomic<uint32_t> xma_peak_bits{0};
  std::atomic<uint64_t> reg_kick{0}, reg_lock{0}, reg_clear{0}, reg_other{0}, kick_logs{0};
  std::atomic<uint64_t> sdl_cb{0}, sdl_empty{0}, sdl_nz{0};
  std::atomic<uint32_t> sdl_peak_bits{0};
  FILE* dump = nullptr;
  uint64_t dump_bytes = 0, dump_max = 64ull << 20;
  std::mutex dump_mutex;
  Stats() {
    const char* e = std::getenv("XDR_AUDIO_DIAG");
    if (!e || !*e || std::atof(e) <= 0) {
      return;
    }
    enabled = true;
    interval_ms = static_cast<int64_t>(std::atof(e) * 1000.0);
    t0 = std::chrono::steady_clock::now();
    next_report_ms = interval_ms;
    if (const char* d = std::getenv("XDR_AUDIO_DUMP")) {
      if (*d) {
        dump = std::fopen(d, "wb");
      }
    }
    if (const char* m = std::getenv("XDR_AUDIO_DUMP_MAX")) {
      dump_max = std::strtoull(m, nullptr, 0);
    }
  }
};

inline Stats& S() {
  static Stats s;
  return s;
}

inline bool On() { return S().enabled; }

inline void MaxBits(std::atomic<uint32_t>& a, uint32_t v) {
  uint32_t cur = a.load(std::memory_order_relaxed);
  while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
  }
}

inline float BitsToFloat(uint32_t b) {
  float f;
  std::memcpy(&f, &b, 4);
  return f;
}

// Peak |x| of n host-order floats as the float's bit pattern (monotonic in |x| for non-NaN); counts nonzero values.
inline uint32_t PeakBits(const float* p, size_t n, bool big_endian, uint64_t* nz) {
  uint32_t peak = 0;
  uint64_t count = 0;
  for (size_t i = 0; i < n; i++) {
    uint32_t b;
    std::memcpy(&b, &p[i], 4);
    if (big_endian) {
      b = xe::byte_swap(b);
    }
    b &= 0x7FFFFFFFu;
    if (b >= 0x7F800000u) {
      continue;  // inf / NaN
    }
    if (b) {
      count++;
    }
    if (b > peak) {
      peak = b;
    }
  }
  if (nz) {
    *nz = count;
  }
  return peak;
}

inline void Report(bool force = false) {
  Stats& s = S();
  if (!s.enabled) {
    return;
  }
  int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - s.t0).count();
  int64_t next = s.next_report_ms.load();
  if (!force && now < next) {
    return;
  }
  if (!s.next_report_ms.compare_exchange_strong(next, now + s.interval_ms)) {
    return;
  }
  XELOGI(
      "XDR: audio t {:.1f} reg {} cb {} submit {} submit_nz {} submit_peak {:.6f} | xma alloc {} kicks {} work {} "
      "no_out {} no_in {} frames {} err {} peak {:.6f} regw kick {} lock {} clear {} other {} | sdl cb {} empty {} nz {} peak {:.6f} | dump {}",
      now / 1000.0, s.registers.load(), s.callbacks.load(), s.submits.load(), s.submit_nz.load(),
      BitsToFloat(s.submit_peak_bits.exchange(0)), s.xma_alloc.load(), s.xma_kicks.load(), s.xma_work.load(),
      s.xma_no_out.load(), s.xma_no_in.load(), s.xma_frames.load(), s.xma_err.load(),
      BitsToFloat(s.xma_peak_bits.exchange(0)), s.reg_kick.load(), s.reg_lock.load(), s.reg_clear.load(),
      s.reg_other.load(), s.sdl_cb.load(), s.sdl_empty.load(), s.sdl_nz.load(),
      BitsToFloat(s.sdl_peak_bits.exchange(0)), s.dump_bytes);
}

// A submitted guest frame: 6 channels x 256 samples, channel-sequential big-endian float.
inline void OnSubmit(const float* guest_frame) {
  Stats& s = S();
  s.submits++;
  uint64_t nz = 0;
  uint32_t peak = PeakBits(guest_frame, 6 * 256, true, &nz);
  if (nz) {
    s.submit_nz++;
  }
  MaxBits(s.submit_peak_bits, peak);
  if (s.dump) {
    std::lock_guard<std::mutex> lock(s.dump_mutex);
    if (s.dump_bytes < s.dump_max) {
      float out[6 * 256];
      for (size_t i = 0; i < 256; i++) {
        for (size_t c = 0; c < 6; c++) {
          uint32_t b;
          std::memcpy(&b, &guest_frame[c * 256 + i], 4);
          b = xe::byte_swap(b);
          std::memcpy(&out[i * 6 + c], &b, 4);
        }
      }
      std::fwrite(out, 1, sizeof(out), s.dump);
      s.dump_bytes += sizeof(out);
      std::fflush(s.dump);  // Xenia is ended by a signal; keep the file complete
    }
  }
  Report();
}

}  // namespace xdr_audio
}  // namespace apu
}  // namespace xe

#endif  // XENIA_APU_XDR_AUDIO_DIAG_H_
