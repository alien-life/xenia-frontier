/**
 * XeniaDestiny (PT2-D round 3, 2026-10-13): write watch, see xdr_wwatch.h.
 * Known limits (diagnostic only): a store by another host thread to a watched page while the
 * page is single-stepped is not recorded; the value is the 4 bytes at the store's address after
 * the store (not the operand size); pages that were not read-write before the watch are made
 * read-write again on release (the game's heap pages are read-write).
 */
#include "xenia/cpu/xdr_wwatch.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>

#include "xenia/base/exception_handler.h"
#include "xenia/base/logging.h"
#include "xenia/cpu/backend/backend.h"
#include "xenia/cpu/backend/code_cache.h"
#include "xenia/cpu/function.h"
#include "xenia/cpu/processor.h"
#include "xenia/memory.h"

#if XE_PLATFORM_LINUX
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#endif

namespace xe {
namespace cpu {
namespace xdr_wwatch {

#if XE_PLATFORM_LINUX

namespace {

constexpr uintptr_t kPage = 4096;
constexpr uint32_t kMaxPages = 16;
constexpr uint32_t kMaxHits = 256;
constexpr uint64_t kTrapFlag = 0x100;

struct Hit {
  uint32_t guest_address;  // the store's guest address
  uint64_t host_address;   // the store's host address
  uint64_t host_rip;       // host PC of the storing instruction
  uint32_t value_after;    // big-endian 4 bytes at guest_address after the store
  uint32_t value_done;     // 1 once value_after is set
  uint32_t range_after[4]; // XeniaDestiny (KBM drift probe): the first 16 bytes of the watched range after the store (a vector
                           // store at its start shows the whole vector, not only its first word)
  uint32_t range_words;    // how many of range_after are set (the range's length / 4, at most 4)
};

std::atomic<bool> g_armed{false};
std::atomic<bool> g_installed{false};
Processor* g_processor = nullptr;
Memory* g_memory = nullptr;
uintptr_t g_membase = 0;
uint32_t g_watch_lo = 0, g_watch_hi = 0;
uint32_t g_pages[kMaxPages];
uint32_t g_page_count = 0;
uint32_t g_max_hits = 64;
Hit g_hits[kMaxHits];
std::atomic<uint32_t> g_hit_count{0};  // hits recorded in the handler
uint32_t g_polled = 0;                 // hits logged by Poll (command processor thread)
bool g_cap_logged = false;
std::atomic<uintptr_t> g_pending_page{0};  // host page single-stepped now
// XeniaDestiny (KBM drift probe): when this watch last released its pages (Control, the cap). A store that faulted on one of them
// just before the release reaches the handler after it; within this window the handler lets it through instead of handing
// Xenia's own handler a fault it does not own (run kbm-drift3 crashed so at a re-arm). Later faults there are Xenia's again.
std::atomic<int64_t> g_release_ns{0};
constexpr int64_t kReleaseWindowNs = 200 * 1000 * 1000;

int64_t NowNs() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);  // async-signal-safe
  return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}
std::atomic<int32_t> g_pending_hit{-1};    // hit index it belongs to (-1: none)
struct sigaction g_old_trap;

void ProtectPages(bool protect) {
  for (uint32_t i = 0; i < g_page_count; ++i) {
    void* host = reinterpret_cast<void*>(g_membase + g_pages[i]);
    mprotect(host, kPage, protect ? PROT_READ : (PROT_READ | PROT_WRITE));
  }
}

// Runs before the emulator's own handler (InstallFirst).
bool OnException(Exception* ex, void* /*data*/) {
  if (!g_installed.load(std::memory_order_relaxed)) {
    return false;
  }
  if (ex->code() != Exception::Code::kAccessViolation ||
      ex->access_violation_operation() !=
          Exception::AccessViolationOperation::kWrite) {
    return false;
  }
  uintptr_t fault = static_cast<uintptr_t>(ex->fault_address());
  if (fault < g_membase || fault >= g_membase + (uintptr_t(1) << 32)) {
    return false;
  }
  uint32_t guest = static_cast<uint32_t>(fault - g_membase);
  uint32_t page_guest = guest & ~uint32_t(kPage - 1);
  bool watched_page = false;
  for (uint32_t i = 0; i < g_page_count; ++i) {
    if (g_pages[i] == page_guest) {
      watched_page = true;
      break;
    }
  }
  if (!watched_page) {
    return false;
  }
  if (!g_armed.load()) {
    // released meanwhile (see g_release_ns): the store goes through, the page stays writable
    if (NowNs() - g_release_ns.load() > kReleaseWindowNs) {
      return false;
    }
    mprotect(reinterpret_cast<void*>(fault & ~(kPage - 1)), kPage, PROT_READ | PROT_WRITE);
    return true;
  }
  HostThreadContext* ctx = ex->thread_context();
  int32_t hit_index = -1;
  if (guest >= g_watch_lo && guest < g_watch_hi) {
    uint32_t n = g_hit_count.fetch_add(1, std::memory_order_relaxed);
    if (n >= g_max_hits) {
      // Cap reached: release every page; the store then completes on the retry.
      g_release_ns.store(NowNs());
      g_armed.store(false);
      ProtectPages(false);
      return true;
    }
    hit_index = static_cast<int32_t>(n);
    Hit& h = g_hits[n];
    h.guest_address = guest;
    h.host_address = static_cast<uint64_t>(fault);
    h.host_rip = ctx->rip;
    h.value_done = 0;
  }
  // Let this store through (the instruction re-executes with the page writable), then
  // re-protect after exactly one instruction (trap flag, see OnTrap).
  mprotect(reinterpret_cast<void*>(fault & ~(kPage - 1)), kPage,
           PROT_READ | PROT_WRITE);
  g_pending_page.store(fault & ~(kPage - 1));
  g_pending_hit.store(hit_index);
  ctx->eflags |= kTrapFlag;
  return true;
}

void OnTrap(int /*sig*/, siginfo_t* /*info*/, void* context) {
  ucontext_t* uc = static_cast<ucontext_t*>(context);
  uintptr_t page = g_pending_page.load();
  if (!page) {
    return;  // not ours
  }
  int32_t idx = g_pending_hit.exchange(-1);
  if (idx >= 0) {
    Hit& h = g_hits[idx];
    uint32_t raw = 0;
    std::memcpy(&raw, reinterpret_cast<const void*>(h.host_address), 4);
    h.value_after = __builtin_bswap32(raw);
    uint32_t words = std::min<uint32_t>(4, (g_watch_hi - g_watch_lo) / 4);
    for (uint32_t i = 0; i < words; ++i) {
      std::memcpy(&raw, reinterpret_cast<const void*>(g_membase + g_watch_lo + 4 * i), 4);
      h.range_after[i] = __builtin_bswap32(raw);
    }
    h.range_words = words;
    h.value_done = 1;
  }
  if (g_armed.load()) {  // released meanwhile (Control): leave the page writable
    mprotect(reinterpret_cast<void*>(page), kPage, PROT_READ);
  }
  uc->uc_mcontext.gregs[REG_EFL] &= ~static_cast<greg_t>(kTrapFlag);
  g_pending_page.store(0);  // last: Control waits for this before its second release
}

}  // namespace

void SetProcessor(Processor* processor, Memory* memory) {
  g_processor = processor;
  g_memory = memory;
}

void Control(uint32_t guest_address, uint32_t length, uint32_t max_hits) {
  if (g_armed.load()) {
    g_release_ns.store(NowNs());
    g_armed.store(false);
    ProtectPages(false);
    // a store's single step may still re-protect its page (OnTrap read g_armed before the release): let it finish, release again
    for (int i = 0; i < 10000 && g_pending_page.load() != 0; ++i) {
      std::this_thread::yield();
    }
    ProtectPages(false);
    g_release_ns.store(NowNs());
  }
  if (guest_address == 0 || !g_processor || !g_memory) {
    XELOGI("XDR: wwatch off");
    return;
  }
  g_membase = reinterpret_cast<uintptr_t>(g_memory->virtual_membase());
  if (!g_membase) {
    return;
  }
  if (length == 0) {
    length = 4;
  }
  g_watch_lo = guest_address;
  g_watch_hi = guest_address + length;
  g_page_count = 0;
  for (uint32_t p = guest_address & ~uint32_t(kPage - 1); p < g_watch_hi;
       p += uint32_t(kPage)) {
    if (g_page_count < kMaxPages) {
      g_pages[g_page_count++] = p;
    }
  }
  g_max_hits = max_hits < 1 ? 1 : (max_hits > kMaxHits ? kMaxHits : max_hits);
  g_hit_count.store(0);
  g_polled = 0;
  g_cap_logged = false;
  for (uint32_t i = 0; i < kMaxHits; ++i) {
    g_hits[i].value_done = 0;
  }
  if (!g_installed.exchange(true)) {
    ExceptionHandler::InstallFirst(OnException, nullptr);
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = OnTrap;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGTRAP, &sa, &g_old_trap);
  }
  ProtectPages(true);
  g_armed.store(true);
  XELOGI("XDR: wwatch armed {:08X}..{:08X} pages {} cap {}", g_watch_lo,
         g_watch_hi, g_page_count, g_max_hits);
}

void Poll() {
  if (!g_processor) {
    return;
  }
  uint32_t total = g_hit_count.load();
  if (total > g_max_hits) {
    total = g_max_hits;
  }
  if (total >= g_max_hits && !g_cap_logged && !g_armed.load()) {
    g_cap_logged = true;
    XELOGI("XDR: wwatch cap {} reached, pages released", g_max_hits);
  }
  for (; g_polled < total; ++g_polled) {
    const Hit& h = g_hits[g_polled];
    if (!h.value_done && g_pending_hit.load() == int32_t(g_polled)) {
      break;  // still in the single step; log it next time
    }
    GuestFunction* fn = g_processor->backend()->code_cache()->LookupFunction(
        static_cast<uintptr_t>(h.host_rip));
    uint32_t guest_pc = 0;
    const char* name = "?";
    std::string fname;
    if (fn) {
      guest_pc = fn->MapMachineCodeToGuestAddress(
          static_cast<uintptr_t>(h.host_rip));
      fname = fn->name();
      name = fname.c_str();
    }
    // XeniaDestiny (KBM drift probe): " range W,W,.." (the watched range after the store) after the old fields, so their readers
    // still match
    std::string range;
    for (uint32_t i = 0; i < h.range_words; ++i) {
      range += fmt::format("{}{:08X}", i ? "," : " range ", h.range_after[i]);
    }
    XELOGI("XDR: wwatch hit {} store {:08X} guest pc {:08X} in {} host rip "
           "{:016X} value {:08X}{}",
           g_polled, h.guest_address, guest_pc, name, h.host_rip,
           h.value_after, range);
  }
}

#else  // !XE_PLATFORM_LINUX

void SetProcessor(Processor* processor, Memory* memory) {
  (void)processor;
  (void)memory;
}
void Control(uint32_t guest_address, uint32_t length, uint32_t max_hits) {
  (void)guest_address;
  (void)length;
  (void)max_hits;
}
void Poll() {}

#endif  // XE_PLATFORM_LINUX

}  // namespace xdr_wwatch
}  // namespace cpu
}  // namespace xe
