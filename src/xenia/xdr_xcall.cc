/**
 * XeniaDestiny: xcall (see xdr_xcall.h, PLAN.md section 3).
 *
 * How a call runs: a PINE client thread queues a request and waits. The game's
 * safe-point thread, inside the hooked kernel export (SAFEPOINT_EXPORT below),
 * pops requests, saves its whole PPCContext, loads r3..r10 / f1..f4 from the
 * request, points r1 at (current r1 - 0x1000), runs the target through
 * Processor::Execute (the same path APC delivery and kernel callbacks use: LR is
 * the 0xBCBCBCBC return thunk), reads r3 / f1 back and restores the context, so
 * the interrupted code continues unchanged. Only that thread touches its context.
 *
 * Costs: inactive without --pine xenia (one relaxed load). Active and idle: one
 * relaxed counter increment per hook call (about 30 per second).
 * Reentrancy: the hook ignores calls made from inside an xcall (the hooked
 * export called by the target function itself).
 */

#include "xenia/xdr_xcall.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <unordered_map>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/logging.h"
#include "xenia/base/memory.h"
#include "xenia/cpu/processor.h"
#include "xenia/cpu/ppc/ppc_context.h"
#include "xenia/cpu/thread_state.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xthread.h"
#include "xenia/memory.h"

namespace xe {
namespace xdr_xcall {

std::atomic<uint32_t> g_active{0};

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kCodeLo = 0x82000000, kCodeHi = 0x83790000;
constexpr uint32_t kQueueDepth = 16;
constexpr uint32_t kRedZone = 0x1000;
constexpr uint32_t kScratchSize = 0x20000;  // 128 KB
constexpr int kMaxPerPoint = 4;
constexpr int64_t kBudgetUs = 2000;
constexpr uint32_t kMaxLoggedCalls = 50;
// Pure guest functions the self-test calls: always allowed (CRT strncmp and
// `fadds f1, f1, f2; blr`).
constexpr uint32_t kSelfTestFns[] = {0x83127F40, 0x8319D430};

enum class State { kPending, kRunning, kDone, kWithdrawn };

struct Entry {
  CallRequest req;
  CallResult res;
  std::function<void()> work;  // XDR_SAFEWRITE: runs instead of a guest call
  State state = State::kPending;
  Clock::time_point queued;
};

struct Mgr {
  Emulator* emulator = nullptr;
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<std::shared_ptr<Entry>> queue;
  std::atomic<uint32_t> pending{0};
  std::atomic<uint32_t> hits{0};
  std::atomic<uint32_t> safe_tid{0};  // guest thread id of the safe-point thread
  std::atomic<uint32_t> safe_handle{0};
  std::atomic<uint32_t> calls_done{0};
  std::atomic<uint32_t> last_rc{0};
  std::atomic<uint32_t> calls_logged{0};
  uint32_t scratch_base = 0;
  std::string allow_path = "/out/state/xcall_allow.txt";
  Clock::time_point last_tick = Clock::now();
  uint32_t tick_calls = 0, tick_hits = 0;
  bool stack_warned = false;
};

Mgr* g_mgr = nullptr;
thread_local bool tl_in_xcall = false;
thread_local bool tl_in_work = false;  // XeniaDestiny (SA2): inside a SubmitWork item (CallHere is allowed)

bool AllowedByFile(Mgr* m, uint32_t target) {
  for (uint32_t f : kSelfTestFns) {
    if (f == target) {
      return true;
    }
  }
  FILE* fp = std::fopen(m->allow_path.c_str(), "r");
  if (!fp) {
    return true;  // no file: the image code range is the only limit
  }
  bool ok = false;
  char line[128];
  while (std::fgets(line, sizeof(line), fp)) {
    char* p = line;
    while (*p == ' ' || *p == '\t') {
      ++p;
    }
    if (*p == '#' || *p == '\n' || *p == 0) {
      continue;
    }
    char* end = nullptr;
    unsigned long v = std::strtoul(p, &end, 16);
    if (end != p && uint32_t(v) == target) {
      ok = true;
      break;
    }
  }
  std::fclose(fp);
  return ok;
}

// Safe-point thread verdicts, decided from the name each set_name call passes in
// (NoteThreadName, called by XThread::set_name with its own local copy), so no
// std::string is ever read while another thread assigns it. The hook reads a
// thread_local copy that is refreshed only when the generation counter moved.
// Measured (run w1-diag-probe2): only the guest thread named "job #0/5" calls
// XamInputGetState (401 of 401 hits), from the game loop (guest chain 82426e80 <-
// 824fd368 <- 824a750c <- 824b04ec <- 8266cf74 <- 82546cdc <- 82463514 <- job worker loop).
std::mutex g_name_mu;
std::unordered_map<uint32_t, bool>& Verdicts() {
  static std::unordered_map<uint32_t, bool> v;
  return v;
}
std::atomic<uint32_t> g_name_gen{1};
const std::string& NamePrefix() {
  static const std::string prefix = [] {
    const char* e = std::getenv("XDR_XCALL_THREAD");
    return std::string(e && *e ? e : "job #0/");
  }();
  return prefix;
}
thread_local uint32_t tl_gen = 0;
thread_local bool tl_verdict = false;

bool IsSafeThread(Mgr* m, kernel::XThread* thread) {
  (void)m;
  uint32_t gen = g_name_gen.load(std::memory_order_acquire);
  if (tl_gen != gen) {
    std::lock_guard<std::mutex> lock(g_name_mu);
    auto it = Verdicts().find(thread->handle());
    tl_verdict = it != Verdicts().end() && it->second;
    tl_gen = gen;
  }
  return tl_verdict;
}

void RunOne(Mgr* m, Entry* e, kernel::XThread* thread) {
  if (e->work) {
    auto t0 = Clock::now();
    tl_in_work = true;
    e->work();
    tl_in_work = false;
    e->res.rc = kRcOk;
    e->res.exec_us = uint32_t(std::chrono::duration_cast<std::chrono::microseconds>(
                                  Clock::now() - t0)
                                  .count());
    return;
  }
  cpu::ThreadState* ts = cpu::ThreadState::Get();
  cpu::ppc::PPCContext* ctx = ts->context();
  if (e->req.flags & 3) {
    // Guard (flags bit 0; bit 1 = "!= 0" instead of "== V"): gpr[6] = address A, gpr[7] = V.
    // Checked here, on the safe-point thread, right before the call.
    uint32_t a = uint32_t(e->req.gpr[6]), v = 0;
    bool readable = false;
    Memory* mem = m->emulator->memory();
    BaseHeap* heap = a >= 0x10000 && uint64_t(a) + 4 <= 0x100000000ull ? mem->LookupHeap(a) : nullptr;
    uint32_t p0 = 0, p1 = 0;
    if (heap && heap == mem->LookupHeap(a + 3) && heap->QueryProtect(a, &p0) &&
        heap->QueryProtect(a + 3, &p1) && (p0 & kMemoryProtectRead) &&
        (p1 & kMemoryProtectRead)) {
      v = xe::load_and_swap<uint32_t>(mem->TranslateVirtual(a));
      readable = true;
    }
    bool pass = readable && ((e->req.flags & 2) ? v != 0 : v == uint32_t(e->req.gpr[7]));
    if (!pass) {
      e->res.rc = kRcGuardFailed;
      e->res.r3 = readable ? v : 0xFFFFFFFFFFFFFFFFull;
      e->res.exec_us = 0;
      return;
    }
  }
  auto saved = std::make_unique<cpu::ppc::PPCContext>();
  std::memcpy(saved.get(), ctx, sizeof(cpu::ppc::PPCContext));
  for (int i = 0; i < 8; ++i) {
    ctx->r[3 + i] = e->req.gpr[i];
  }
  for (int i = 0; i < 4; ++i) {
    ctx->f[1 + i] = e->req.fpr[i];
  }
  ctx->r[1] = (saved->r[1] - kRedZone) & ~uint64_t(0xF);
  auto t0 = Clock::now();
  bool ran = false;
  tl_in_xcall = true;
  try {
    ran = m->emulator->kernel_state()->processor()->Execute(ts, e->req.target);
  } catch (...) {
    ran = false;
  }
  tl_in_xcall = false;
  auto t1 = Clock::now();
  e->res.r3 = ctx->r[3];
  e->res.f1 = ctx->f[1];
  std::memcpy(ctx, saved.get(), sizeof(cpu::ppc::PPCContext));
  e->res.rc = ran ? kRcOk : kRcRefused;
  e->res.exec_us = uint32_t(
      std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
  (void)thread;
}

bool StackRoom(Mgr* m, kernel::XThread* thread, uint64_t r1) {
  // The target's frames live below r1 - kRedZone: need another 0x4000 above
  // the thread's stack limit (the guard pages sit below it).
  uint32_t limit = thread->guest_object<kernel::X_KTHREAD>()->stack_limit;
  bool ok = r1 > uint64_t(limit) + kRedZone + 0x4000;
  if (!ok && !m->stack_warned) {
    m->stack_warned = true;
    XELOGW("XDR: xcall: safe-point thread r1 {:08X} too close to stack limit {:08X}; calls wait",
           uint32_t(r1), limit);
  }
  return ok;
}

}  // namespace

void OnSafePoint() {
  Mgr* m = g_mgr;
  if (!m || tl_in_xcall) {
    return;
  }
  m->hits.fetch_add(1, std::memory_order_relaxed);
  if (!m->pending.load(std::memory_order_relaxed)) {
    // Record the thread once, cheaply, so XDR_CALLSTAT has something to say.
    if (!m->safe_tid.load(std::memory_order_relaxed)) {
      kernel::XThread* t = kernel::XThread::GetCurrentThreadOrNull();
      if (t && IsSafeThread(m, t)) {
        m->safe_tid = t->guest_object<kernel::X_KTHREAD>()->thread_id;
        m->safe_handle = t->handle();
        XELOGI("XDR: xcall safe point: guest thread id {} handle {:08X} ({})",
               uint32_t(m->safe_tid), t->handle(), "job #0");
      }
    }
    return;
  }
  kernel::XThread* thread = kernel::XThread::GetCurrentThreadOrNull();
  if (!thread || !IsSafeThread(m, thread)) {
    return;
  }
  if (!m->safe_tid.load()) {
    m->safe_tid = thread->guest_object<kernel::X_KTHREAD>()->thread_id;
    m->safe_handle = thread->handle();
  }
  if (m->safe_handle != thread->handle()) {
    return;
  }
  cpu::ThreadState* ts = cpu::ThreadState::Get();
  if (!StackRoom(m, thread, ts->context()->r[1])) {
    return;
  }
  auto start = Clock::now();
  for (int n = 0; n < kMaxPerPoint; ++n) {
    std::shared_ptr<Entry> e;
    {
      std::lock_guard<std::mutex> lock(m->mutex);
      while (!m->queue.empty() && m->queue.front()->state != State::kPending) {
        m->queue.pop_front();  // withdrawn
        m->pending = uint32_t(m->queue.size());
      }
      if (m->queue.empty()) {
        break;
      }
      e = m->queue.front();
      m->queue.pop_front();
      m->pending = uint32_t(m->queue.size());
      e->state = State::kRunning;
    }
    e->res.wait_ms = uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                  Clock::now() - e->queued)
                                  .count());
    RunOne(m, e.get(), thread);
    {
      std::lock_guard<std::mutex> lock(m->mutex);
      e->state = State::kDone;
    }
    m->cv.notify_all();
    if (std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start)
            .count() > kBudgetUs) {
      break;
    }
  }
}

bool OnGameLoopThread() {
  kernel::XThread* t = kernel::XThread::GetCurrentThreadOrNull();
  return t && IsSafeThread(nullptr, t);
}

void NoteThreadName(uint32_t handle, const std::string& name) {
  const std::string& p = NamePrefix();
  bool v = name.compare(0, p.size(), p) == 0;
  std::lock_guard<std::mutex> lock(g_name_mu);
  Verdicts()[handle] = v;
  g_name_gen.fetch_add(1, std::memory_order_release);
}

void Enable(Emulator* emulator) {
  if (g_mgr) {
    return;
  }
  const char* off = std::getenv("XDR_XCALL");
  if (off && *off == '0') {
    XELOGI("XDR: xcall disabled by XDR_XCALL=0");
    return;
  }
  auto m = new Mgr();
  m->emulator = emulator;
  if (const char* ap = std::getenv("XDR_XCALL_ALLOW"); ap && *ap) {
    m->allow_path = ap;
  }
  m->scratch_base =
      emulator->memory()->SystemHeapAlloc(kScratchSize, 0x1000, kSystemHeapVirtual);
  g_mgr = m;
  g_active = 1;
  XELOGI("XDR: xcall enabled: scratch {:08X}+{:X}, allow file {}, queue {}",
         m->scratch_base, kScratchSize, m->allow_path, kQueueDepth);
}

void Disable() {
  Mgr* m = g_mgr;
  if (!m) {
    return;
  }
  g_active = 0;
  g_mgr = nullptr;
  {
    std::lock_guard<std::mutex> lock(m->mutex);
    for (auto& e : m->queue) {
      e->res.rc = kRcDisabled;
      e->state = State::kDone;
    }
    m->queue.clear();
  }
  m->cv.notify_all();
  XELOGI("XDR: xcall stopped: {} safe-point hits, {} calls", uint32_t(m->hits),
         uint32_t(m->calls_done));
  // The Mgr is leaked on purpose: a PINE client thread may still be in Submit.
}

void Tick() {
  Mgr* m = g_mgr;
  if (!m) {
    return;
  }
  auto now = Clock::now();
  if (now - m->last_tick < std::chrono::seconds(10)) {
    return;
  }
  m->last_tick = now;
  uint32_t calls = m->calls_done, hits = m->hits;
  if (calls != m->tick_calls) {
    XELOGI("XDR: xcall counters: {} calls (+{}), {} safe-point hits, last rc {}, queue {}",
           calls, calls - m->tick_calls, hits, uint32_t(m->last_rc),
           uint32_t(m->pending));
  }
  m->tick_calls = calls;
  m->tick_hits = hits;
}

namespace {
void RunQueued(Mgr* m, std::shared_ptr<Entry> e, uint32_t timeout_ms, CallResult* out) {
  auto finish = [m, out](uint32_t rc) {
    out->rc = rc;
    m->last_rc = rc;
  };
  if (!m->hits.load() || !m->safe_tid.load()) {
    finish(kRcNoSafePoint);
    return;
  }
  e->queued = Clock::now();
  {
    std::lock_guard<std::mutex> lock(m->mutex);
    if (m->queue.size() >= kQueueDepth) {
      finish(kRcQueueFull);
      return;
    }
    m->queue.push_back(e);
    m->pending = uint32_t(m->queue.size());
  }
  std::unique_lock<std::mutex> lock(m->mutex);
  bool started = m->cv.wait_for(
      lock, std::chrono::milliseconds(timeout_ms),
      [&e] { return e->state != State::kPending; });
  if (!started) {
    e->state = State::kWithdrawn;
    for (auto it = m->queue.begin(); it != m->queue.end(); ++it) {
      if (*it == e) {
        m->queue.erase(it);
        break;
      }
    }
    m->pending = uint32_t(m->queue.size());
    lock.unlock();
    finish(kRcTimeout);
    return;
  }
  // Started: wait for the end (a guest function that never returns hangs its
  // own thread; give up the reply after a long cap).
  bool done = m->cv.wait_for(lock, std::chrono::seconds(60),
                             [&e] { return e->state == State::kDone; });
  lock.unlock();
  if (!done) {
    finish(kRcTimeout);
    return;
  }
  *out = e->res;
  m->last_rc = out->rc;
  uint32_t n = ++m->calls_done;
  if (m->calls_logged < kMaxLoggedCalls) {
    ++m->calls_logged;
    XELOGI("XDR: xcall #{} {} {:08X} r3 {:08X} rc {} wait {} ms exec {} us thread {}",
           n, e->work ? "safewrite" : "target", e->req.target, uint32_t(e->req.gpr[0]), out->rc, out->wait_ms,
           out->exec_us, uint32_t(m->safe_tid));
  }
}


}  // namespace

void Submit(const CallRequest& req, CallResult* out) {
  *out = CallResult();
  Mgr* m = g_mgr;
  if (!m) {
    out->rc = kRcDisabled;
    return;
  }
  if ((req.flags & ~3u) != 0 || req.timeout_ms < 1 || req.timeout_ms > 10000 ||
      (req.target & 3)) {
    out->rc = m->last_rc = kRcMalformed;
    return;
  }
  if (req.target < kCodeLo || req.target >= kCodeHi ||
      !AllowedByFile(m, req.target)) {
    out->rc = m->last_rc = kRcRefused;
    return;
  }
  auto e = std::make_shared<Entry>();
  e->req = req;
  RunQueued(m, e, req.timeout_ms, out);
}

void SubmitWork(std::function<void()> work, uint32_t timeout_ms, CallResult* out) {
  *out = CallResult();
  Mgr* m = g_mgr;
  if (!m) {
    out->rc = kRcDisabled;
    return;
  }
  if (timeout_ms < 1 || timeout_ms > 10000) {
    out->rc = m->last_rc = kRcMalformed;
    return;
  }
  auto e = std::make_shared<Entry>();
  e->req.target = 0;
  e->work = std::move(work);
  RunQueued(m, e, timeout_ms, out);
}

// XeniaDestiny (SA2): see xdr_xcall.h.
bool CallHere(uint32_t target, const uint64_t* args, int nargs, uint64_t* r3) {
  return CallHereF(target, args, nargs, nullptr, 0, r3, nullptr);
}

// XeniaDestiny (NETOPS-2): the same with float arguments (the vitality routines take f1 / f2).
bool CallHereF(uint32_t target, const uint64_t* args, int nargs, const double* fprs, int nf, uint64_t* r3, double* f1_out) {
  Mgr* m = g_mgr;
  if (!m || !tl_in_work || tl_in_xcall || nargs < 0 || nargs > 8 || nf < 0 || nf > 4 || (nf && !fprs) || (target & 3) ||
      target < kCodeLo || target >= kCodeHi) {
    return false;
  }
  cpu::ThreadState* ts = cpu::ThreadState::Get();
  if (!ts) return false;
  cpu::ppc::PPCContext* ctx = ts->context();
  auto saved = std::make_unique<cpu::ppc::PPCContext>();
  std::memcpy(saved.get(), ctx, sizeof(cpu::ppc::PPCContext));
  for (int i = 0; i < nargs; ++i) {
    ctx->r[3 + i] = args[i];
  }
  for (int i = 0; i < nf; ++i) {
    ctx->f[1 + i] = fprs[i];
  }
  ctx->r[1] = (saved->r[1] - kRedZone) & ~uint64_t(0xF);
  bool ran = false;
  tl_in_xcall = true;
  try {
    ran = m->emulator->kernel_state()->processor()->Execute(ts, target);
  } catch (...) {
    ran = false;
  }
  tl_in_xcall = false;
  if (r3) *r3 = ctx->r[3];
  if (f1_out) *f1_out = ctx->f[1];
  std::memcpy(ctx, saved.get(), sizeof(cpu::ppc::PPCContext));
  return ran;
}

void GetScratch(uint32_t* rc, uint32_t* base, uint32_t* size) {
  Mgr* m = g_mgr;
  if (!m || !m->scratch_base) {
    *rc = kRcDisabled;
    *base = *size = 0;
    return;
  }
  *rc = kRcOk;
  *base = m->scratch_base;
  *size = kScratchSize;
}

void GetStat(uint32_t out[6]) {
  Mgr* m = g_mgr;
  if (!m) {
    out[0] = kRcDisabled;
    for (int i = 1; i < 6; ++i) {
      out[i] = 0;
    }
    return;
  }
  out[0] = kRcOk;
  out[1] = m->hits;
  out[2] = m->safe_tid;
  out[3] = m->calls_done;
  out[4] = m->last_rc;
  out[5] = m->pending;
}

}  // namespace xdr_xcall
}  // namespace xe
