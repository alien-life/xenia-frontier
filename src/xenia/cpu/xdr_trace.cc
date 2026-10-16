/**
 * XeniaDestiny: guest function entry tracer (see xdr_trace.h).
 */
#include "xenia/cpu/xdr_trace.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <atomic>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/logging.h"
#include "xenia/cpu/ppc/ppc_context.h"
#include "xenia/cpu/processor.h"
#include "xenia/memory.h"

namespace xe {
namespace cpu {
namespace xdr_trace {

namespace {
struct Spec {
  int dump_reg = -1;
  uint32_t dump_len = 0;
  uint64_t hits = 0;
};
struct State {
  std::map<uint32_t, Spec> specs;
  std::mutex mutex;
  // XeniaDestiny (SC-B): registered handlers (RegisterHook). Nodes are stable and never erased.
  std::map<uint32_t, std::vector<HookHandler>> hooks;
  std::atomic<bool> any_hook{false};
  FILE* file = nullptr;
  bool bt = false;  // XDR_TRACE_BT=1: guest back-chain walk on logged hits
  State() {
    if (const char* b = std::getenv("XDR_TRACE_BT")) bt = (*b == '1');
    const char* env = std::getenv("XDR_TRACE_ADDRS");
    std::string list = env ? env : "";
    const char* st = std::getenv("XDR_PINE_SELFTEST");
    if (list.empty() && st && *st == '1') list = "83127F40:3:8";
    size_t p = 0;
    while (p < list.size() && specs.size() < 32) {
      size_t e = list.find(',', p);
      if (e == std::string::npos) e = list.size();
      std::string item = list.substr(p, e - p);
      p = e + 1;
      unsigned addr = 0, reg = 0, len = 0;
      int n = std::sscanf(item.c_str(), "%x:%u:%u", &addr, &reg, &len);
      if (n < 1 || !addr) continue;
      Spec s;
      if (n == 3 && reg < 32 && len >= 1) {
        s.dump_reg = int(reg);
        s.dump_len = len > 256 ? 256 : len;
      }
      specs[addr] = s;
    }
    if (const char* f = std::getenv("XDR_TRACE_FILE"); f && *f && !specs.empty()) {
      file = std::fopen(f, "a");
    }
    if (!specs.empty()) {
      XELOGI("XDR: trace armed for {} function entries{}", specs.size(),
             file ? " (file)" : "");
    }
  }
};
State& S() {
  static State s;
  return s;
}
}  // namespace

bool IsTraced(uint32_t addr) {
  State& s = S();
  if (!s.specs.empty() && s.specs.count(addr) != 0) {
    return true;
  }
  if (!s.any_hook.load(std::memory_order_acquire)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(s.mutex);
  return s.hooks.count(addr) != 0;
}

void RegisterHook(uint32_t guest_address, HookHandler handler) {
  State& s = S();
  std::lock_guard<std::mutex> lock(s.mutex);
  s.hooks[guest_address].push_back(std::move(handler));
  s.any_hook.store(true, std::memory_order_release);
}

uint64_t Hits(uint32_t addr) {
  State& s = S();
  std::lock_guard<std::mutex> lock(s.mutex);
  auto it = s.specs.find(addr);
  return it == s.specs.end() ? 0 : it->second.hits;
}

void ResetCounters() {
  State& s = S();
  {
    std::lock_guard<std::mutex> lock(s.mutex);
    for (auto& kv : s.specs) kv.second.hits = 0;
  }
  XELOGI("XDR: trace counters reset");
}

uint64_t Hook(void* raw_context, uint64_t guest_address) {
  State& s = S();
  auto* ctx = reinterpret_cast<ppc::PPCContext*>(raw_context);
  uint32_t addr = uint32_t(guest_address);
  Spec spec;
  uint64_t n;
  if (s.any_hook.load(std::memory_order_acquire)) {
    // XeniaDestiny (SC-B): registered handlers (stable vector, no registrations while guest runs).
    const std::vector<HookHandler>* handlers = nullptr;
    {
      std::lock_guard<std::mutex> lock(s.mutex);
      auto it = s.hooks.find(addr);
      if (it != s.hooks.end()) handlers = &it->second;
    }
    if (handlers) {
      for (const HookHandler& h : *handlers) h(raw_context, addr);
    }
  }
  {
    std::lock_guard<std::mutex> lock(s.mutex);
    auto it = s.specs.find(addr);
    if (it == s.specs.end()) return 0;
    n = ++it->second.hits;
    spec = it->second;
  }
  if (!(n <= 200 || n % 100 == 0)) return 0;
  std::string line = fmt::format(
      "XDR: trace {:08X} #{} t={} lr={:08X} r3={:08X} r4={:08X} r5={:08X} r6={:08X} "
      "r7={:08X} r8={:08X} r9={:08X} r10={:08X}",
      addr, n, ctx->thread_id, uint32_t(ctx->lr), uint32_t(ctx->r[3]),
      uint32_t(ctx->r[4]), uint32_t(ctx->r[5]), uint32_t(ctx->r[6]),
      uint32_t(ctx->r[7]), uint32_t(ctx->r[8]), uint32_t(ctx->r[9]),
      uint32_t(ctx->r[10]));
  if (spec.dump_reg >= 0) {
    uint32_t base = uint32_t(ctx->r[spec.dump_reg]);
    Memory* mem = ctx->processor ? ctx->processor->memory() : nullptr;
    line += fmt::format(" [r{}+0 len {}:", spec.dump_reg, spec.dump_len);
    BaseHeap* heap = mem && base >= 0x10000 ? mem->LookupHeap(base) : nullptr;
    uint32_t p0 = 0, p1 = 0;
    if (heap && uint64_t(base) + spec.dump_len <= 0x100000000ull &&
        heap == mem->LookupHeap(base + spec.dump_len - 1) &&
        heap->QueryProtect(base, &p0) && heap->QueryProtect(base + spec.dump_len - 1, &p1) &&
        (p0 & kMemoryProtectRead) && (p1 & kMemoryProtectRead)) {
      const uint8_t* m = mem->TranslateVirtual<const uint8_t*>(base);
      for (uint32_t i = 0; i < spec.dump_len; ++i) line += fmt::format(" {:02X}", m[i]);
      line += "]";
    } else {
      line += " unreadable]";
    }
  }
  if (s.bt) {
    // Guest back chain: ra0 = lr; frame = r1; prev = *(frame); ra = *(prev - 8).
    Memory* mem = ctx->processor ? ctx->processor->memory() : nullptr;
    auto readable = [mem](uint32_t a) {
      if (!mem || a < 0x10000 || a > 0xFFFFFFFCu) return false;
      BaseHeap* heap = mem->LookupHeap(a);
      uint32_t p = 0;
      return heap && heap == mem->LookupHeap(a + 3) && heap->QueryProtect(a, &p) &&
             (p & kMemoryProtectRead);
    };
    auto load = [mem](uint32_t a) {
      return xe::load_and_swap<uint32_t>(mem->TranslateVirtual<const uint8_t*>(a));
    };
    line += fmt::format(" bt={:08X}", uint32_t(ctx->lr));
    uint32_t sp = uint32_t(ctx->r[1]);
    for (int i = 0; i < 16 && readable(sp); ++i) {
      uint32_t prev = load(sp);
      if (!prev || prev <= sp || prev - sp > 0x10000 || !readable(prev - 8)) break;
      line += fmt::format(",{:08X}", load(prev - 8));
      sp = prev;
    }
  }
  if (s.file) {
    std::lock_guard<std::mutex> lock(s.mutex);
    std::fprintf(s.file, "%s\n", line.c_str());
    std::fflush(s.file);
  } else {
    XELOGI("{}", line);
  }
  return 0;
}

}  // namespace xdr_trace
}  // namespace cpu
}  // namespace xe
