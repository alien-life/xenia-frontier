/**
 * XeniaDestiny: env-gated audio path diagnostic (FINDINGS X141+).
 * XDR_AUDIO_DIAG=<seconds> logs one "XDR: audio" line per interval with counters and peak levels at each stage:
 *   guest render-driver callbacks -> XAudioSubmitRenderDriverFrame frames -> XMA kicks / decoded frames -> SDL callback.
 * XDR_AUDIO_DUMP=<path> also writes the submitted guest frames (6 ch interleaved float32 LE, 48 kHz) to that file,
 * capped at XDR_AUDIO_DUMP_MAX bytes (default 64 MiB). Off (zero cost beyond one flag test) without the env.
 * XeniaDestiny (AU): latency counters per interval: "q" = frames waiting in the host queue (SDL: at each device callback,
 * XAudio2: BuffersQueued at each submit), "age" = ms from the guest's submit of a frame to SDL taking it for the device,
 * "gap" = longest pause between two guest submits, "under" = device callbacks with nothing queued after the first frame
 * played (silence gaps of 5.33 ms each; cumulative and in this interval), "qcap" = the queue bound in force.
 */
#ifndef XENIA_APU_XDR_AUDIO_DIAG_H_
#define XENIA_APU_XDR_AUDIO_DIAG_H_

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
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
  // XeniaDestiny (AU): latency counters (see the header comment).
  std::atomic<uint32_t> qcap{64};
  std::atomic<uint64_t> q_n{0}, q_sum{0};
  std::atomic<uint32_t> q_min{0xFFFFFFFFu}, q_max{0};
  std::atomic<uint64_t> age_n{0}, age_sum_us{0};
  std::atomic<uint32_t> age_max_us{0};
  std::atomic<int64_t> last_submit_us{0};
  std::atomic<uint32_t> gap_max_us{0};
  std::atomic<bool> played_any{false};
  std::atomic<uint64_t> under{0}, under_last{0};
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

// XeniaDestiny (AU): microseconds since the diagnostic started.
inline int64_t NowUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - S().t0).count();
}

inline void MinBits(std::atomic<uint32_t>& a, uint32_t v) {
  uint32_t cur = a.load(std::memory_order_relaxed);
  while (v < cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
  }
}

// XeniaDestiny (AU): frames waiting in the host queue at a device pull (SDL) or a submit (XAudio2).
inline void OnQueueDepth(uint32_t depth) {
  Stats& s = S();
  s.q_n++;
  s.q_sum += depth;
  MinBits(s.q_min, depth);
  MaxBits(s.q_max, depth);
}

// XeniaDestiny (AU): a queued frame's age when the device takes it.
inline void OnFrameAge(int64_t age_us) {
  Stats& s = S();
  if (age_us < 0) {
    age_us = 0;
  }
  s.age_n++;
  s.age_sum_us += uint64_t(age_us);
  MaxBits(s.age_max_us, uint32_t((std::min<int64_t>)(age_us, 0x7FFFFFFF)));
  s.played_any = true;
}

// XeniaDestiny (AU): the device found the queue empty (counted once a frame has played).
inline void OnDeviceEmpty() {
  Stats& s = S();
  if (s.played_any) {
    s.under++;
  }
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
  // XeniaDestiny (AU): the latency line, one per interval beside the counters line.
  uint64_t qn = s.q_n.exchange(0), qs = s.q_sum.exchange(0), an = s.age_n.exchange(0), as = s.age_sum_us.exchange(0);
  uint32_t qmin = s.q_min.exchange(0xFFFFFFFFu), qmax = s.q_max.exchange(0), amax = s.age_max_us.exchange(0),
           gmax = s.gap_max_us.exchange(0);
  uint64_t under = s.under.load(), under_iv = under - s.under_last.exchange(under);
  XELOGI(
      "XDR: audio lat t {:.1f} qcap {} q min {} mean {:.2f} max {} n {} | age ms mean {:.1f} max {:.1f} | gap max ms {:.1f} | "
      "under {} iv {}",
      now / 1000.0, s.qcap.load(), qn ? qmin : 0, qn ? double(qs) / double(qn) : 0.0, qmax, qn,
      an ? double(as) / double(an) / 1000.0 : 0.0, amax / 1000.0, gmax / 1000.0, under, under_iv);
}

// XeniaDestiny (AU2): end-to-end probe (only with XDR_AUDIO_DIAG; host times in us since the diagnostic started).
//   "XDR: e2e rt edge t <ms>"            the guest's input poll first sees the right trigger pulled (user 0, >= 128)
//   "XDR: e2e swap +<k> t <ms> draws <n>" the 8 guest swaps after an edge, with the previous frame's draws (visual reference)
//   "XDR: e2e onset n <i> submit t <ms> pull t <ms> rms_db <x>" a frame much louder than the running level: when the guest
//      submitted it and when the device took it (SDL). One audio client assumed (Destiny registers one).
// Capped at 4000 lines in all.
struct E2e {
  std::mutex m;
  uint64_t submit_n = 0, pull_n = 0;
  double level = 0.0;  // running mean square (per-frame EMA)
  uint64_t last_onset_n = 0;
  struct Onset {
    uint64_t n;
    int64_t submit_us;
    double rms_db;
  };
  Onset ring[64];
  uint32_t ring_head = 0, ring_count = 0;
  bool rt_down = false;
  uint32_t swaps_to_log = 0;
  uint32_t lines = 0;
};
inline E2e& E() {
  static E2e e;
  return e;
}
inline bool E2eLine(E2e& e) { return e.lines < 4000 ? (++e.lines, true) : false; }

// The guest's input poll result for user 0 (InputSystem::GetState).
inline void OnInputRt(uint8_t right_trigger) {
  if (!On()) {
    return;
  }
  E2e& e = E();
  std::lock_guard<std::mutex> lock(e.m);
  bool down = right_trigger >= 128;
  if (down && !e.rt_down && E2eLine(e)) {
    XELOGI("XDR: e2e rt edge t {:.3f}", NowUs() / 1000.0);
    e.swaps_to_log = 8;
  }
  e.rt_down = down;
}

// A guest swap (the GPU command processor), with the draws of the frame it ends.
inline void OnSwap(uint64_t draws) {
  if (!On()) {
    return;
  }
  E2e& e = E();
  std::lock_guard<std::mutex> lock(e.m);
  if (e.swaps_to_log && E2eLine(e)) {
    XELOGI("XDR: e2e swap +{} t {:.3f} draws {}", 9 - e.swaps_to_log, NowUs() / 1000.0, draws);
    e.swaps_to_log--;
  }
}

// Onset detection on a submitted frame (mean square of all samples, host floats).
inline void E2eSubmit(double ms) {
  E2e& e = E();
  std::lock_guard<std::mutex> lock(e.m);
  uint64_t n = e.submit_n++;
  bool onset = ms > 1e-4 && ms > 10.0 * e.level && (e.last_onset_n == 0 || n - e.last_onset_n >= 20);
  e.level = e.level * 0.95 + ms * 0.05;
  if (onset) {
    e.last_onset_n = n ? n : 1;
    E2e::Onset& o = e.ring[(e.ring_head + e.ring_count) % 64];
    o = {n, NowUs(), 10.0 * std::log10(ms)};
    if (e.ring_count < 64) {
      e.ring_count++;
    } else {
      e.ring_head = (e.ring_head + 1) % 64;
    }
  }
}

// The device took the next queued frame (SDL callback).
inline void E2ePull() {
  E2e& e = E();
  std::lock_guard<std::mutex> lock(e.m);
  uint64_t n = e.pull_n++;
  while (e.ring_count && e.ring[e.ring_head].n <= n) {
    E2e::Onset o = e.ring[e.ring_head];
    e.ring_head = (e.ring_head + 1) % 64;
    e.ring_count--;
    if (o.n == n && E2eLine(e)) {
      XELOGI("XDR: e2e onset n {} submit t {:.3f} pull t {:.3f} rms_db {:.1f}", n, o.submit_us / 1000.0,
             NowUs() / 1000.0, o.rms_db);
    }
  }
}

// A submitted guest frame: 6 channels x 256 samples, channel-sequential big-endian float.
inline void OnSubmit(const float* guest_frame) {
  Stats& s = S();
  s.submits++;
  {  // XeniaDestiny (AU2): onset probe
    double sum = 0.0;
    for (size_t i = 0; i < 6 * 256; i++) {
      uint32_t b;
      std::memcpy(&b, &guest_frame[i], 4);
      b = xe::byte_swap(b);
      float f;
      std::memcpy(&f, &b, 4);
      if (std::isfinite(f)) {
        sum += double(f) * double(f);
      }
    }
    E2eSubmit(sum / (6 * 256));
  }
  {  // XeniaDestiny (AU): longest pause between guest submits
    int64_t t = NowUs(), last = s.last_submit_us.exchange(t);
    if (last) {
      MaxBits(s.gap_max_us, uint32_t((std::min<int64_t>)(t - last, 0x7FFFFFFF)));
    }
  }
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
