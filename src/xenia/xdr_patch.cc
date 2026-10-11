/**
 * XeniaDestiny: client memory patch applier (see xdr_patch.h and research/impl/p10/PATCH_FORMAT.md). Not part of upstream Xenia.
 *
 * Threading: ApplyBoot runs once on the launching thread before any guest code; everything after that runs on the game loop's
 * safe-point thread (the thread xcall uses), so the manager needs no lock. Nothing here blocks or throws into the game: every
 * parse is checked, a failing patch is refused and logged.
 */

#include "xenia/xdr_patch.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/rapidjson/include/rapidjson/document.h"
#include "third_party/rapidjson/include/rapidjson/stringbuffer.h"
#include "third_party/rapidjson/include/rapidjson/writer.h"
#include "xenia/base/logging.h"
#include "xenia/base/platform.h"
#include "xenia/cpu/processor.h"
#include "xenia/emulator.h"
#include "xenia/memory.h"
#include "xenia/xdr_xcall.h"

#if XE_PLATFORM_LINUX
#include <errno.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace xe {
namespace xdr_patch {

std::atomic<uint32_t> g_active{0};

namespace {

namespace rj = rapidjson;
using Clock = std::chrono::steady_clock;

constexpr uint32_t kCodeLo = 0x82000000, kCodeHi = 0x83790000;  // the image range (xdr_xcall.cc)
constexpr uint32_t kMaxSites = 64, kMaxSiteBytes = 256;
constexpr uint32_t kLogCap = 300;
constexpr int kPollMs = 100, kCtlMs = 250, kStatusMs = 500;

enum class Trigger { kBoot, kWorld, kManual };
enum class St { kIdle, kApplied, kRefused };
enum Op { kEq, kNe, kLt, kLe, kGt, kGe, kAnd };

struct Site {
  uint32_t addr = 0;
  std::vector<uint8_t> orig, nw;
};

struct Leaf {
  uint32_t addr = 0;
  std::vector<uint32_t> via;
  uint32_t size = 4;
  Op op = kEq;
  uint32_t value = 0, mask = 0xFFFFFFFFu;
};

struct Cond {
  enum Kind { kLeaf, kAll, kAny, kNot, kRef } kind = kLeaf;
  Leaf leaf;
  std::vector<std::unique_ptr<Cond>> kids;
  std::string ref;
};

struct NamedCond {
  std::string name;
  std::unique_ptr<Cond> body;
  uint32_t stable_ms = 500, release_ms = 1000;
  bool value = false;  // last instantaneous value (status only)
};

struct Patch {
  std::string name, group, file, when, kind;
  std::unique_ptr<Cond> inline_cond;
  Trigger trigger = Trigger::kBoot;
  bool enabled = true;
  bool env_off = false;
  std::vector<Site> sites;
  St st = St::kIdle;
  bool cond_last = false;
  Clock::time_point cond_since = Clock::now();
  uint32_t stable_ms = 500, release_ms = 1000;
  bool stable_set = false, release_set = false;
  uint32_t applied_n = 0, restored_n = 0, reapplied_n = 0;
  std::string msg;
  Clock::time_point retry_at = Clock::now();
  bool code = false;  // decided at the last apply
};

struct Mgr {
  Emulator* emu = nullptr;
  Memory* mem = nullptr;
  bool jit = false;
  bool vm_io = true;
  std::vector<std::unique_ptr<Patch>> patches;
  std::unordered_map<std::string, std::unique_ptr<NamedCond>> conds;
  std::set<std::string> off;
  std::vector<std::string> files;
  std::string dir;
  uint64_t ctl_off = 0;
  Clock::time_point t0 = Clock::now(), next_poll = Clock::now(), next_ctl = Clock::now(), next_status = Clock::now();
  bool dirty = true;
  uint32_t log_count = 0;
  bool log_capped = false;
};

Mgr* g_mgr = nullptr;

// ---------------------------------------------------------------------------------------------------------------------
// small helpers
// ---------------------------------------------------------------------------------------------------------------------
void Log(Mgr* m, const std::string& s) {
  if (m->log_count >= kLogCap) {
    if (!m->log_capped) {
      m->log_capped = true;
      XELOGI("XDR: patch log cap reached ({} lines); further lines suppressed", kLogCap);
    }
    return;
  }
  ++m->log_count;
  XELOGI("XDR: patch {}", s);
}

std::string Hex(const uint8_t* p, size_t n) {
  static const char* d = "0123456789ABCDEF";
  std::string s;
  s.reserve(n * 2);
  for (size_t i = 0; i < n; ++i) {
    s.push_back(d[p[i] >> 4]);
    s.push_back(d[p[i] & 15]);
  }
  return s;
}
std::string Hex(const std::vector<uint8_t>& v) { return Hex(v.data(), v.size()); }

bool ParseHexBytes(const std::string& s, std::vector<uint8_t>* out) {
  if (s.empty() || s.size() % 2) return false;
  out->clear();
  for (size_t i = 0; i < s.size(); i += 2) {
    auto nib = [](char c) -> int {
      if (c >= '0' && c <= '9') return c - '0';
      if (c >= 'a' && c <= 'f') return c - 'a' + 10;
      if (c >= 'A' && c <= 'F') return c - 'A' + 10;
      return -1;
    };
    int a = nib(s[i]), b = nib(s[i + 1]);
    if (a < 0 || b < 0) return false;
    out->push_back(uint8_t(a * 16 + b));
  }
  return true;
}

bool GetU32(const rj::Value& v, uint32_t* out) {
  if (v.IsUint64()) {
    uint64_t x = v.GetUint64();
    if (x > 0xFFFFFFFFull) return false;
    *out = uint32_t(x);
    return true;
  }
  if (v.IsString()) {
    const char* s = v.GetString();
    if (!*s) return false;
    char* end = nullptr;
    unsigned long long x = std::strtoull(s, &end, 0);
    if (!end || *end || x > 0xFFFFFFFFull) return false;
    *out = uint32_t(x);
    return true;
  }
  return false;
}

bool ValidName(const std::string& s) {
  if (s.empty() || s.size() > 64) return false;
  for (char c : s) {
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-')) return false;
  }
  return true;
}

std::string JsonStr(const rj::Value& v) {
  rj::StringBuffer sb;
  rj::Writer<rj::StringBuffer> w(sb);
  v.Accept(w);
  return sb.GetString();
}

// ---------------------------------------------------------------------------------------------------------------------
// guest memory
// ---------------------------------------------------------------------------------------------------------------------
bool HostCopyOut(Mgr* m, void* dst, const void* src, size_t n) {
#if XE_PLATFORM_LINUX
  if (m->vm_io) {
    iovec local{dst, n};
    iovec remote{const_cast<void*>(src), n};
    ssize_t r = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    if (r == ssize_t(n)) return true;
    if (r >= 0 || errno == EFAULT) return false;
    m->vm_io = false;  // not available here (seccomp): plain copies from now on
  }
#endif
  std::memcpy(dst, src, n);
  return true;
}

// The guest range [addr, addr + n) lies in one heap and every page allows `need`.
BaseHeap* CheckRange(Mgr* m, uint32_t addr, uint32_t n, uint32_t need) {
  if (n == 0 || addr < 0x10000 || uint64_t(addr) + n > 0x100000000ull) return nullptr;
  uint32_t last = addr + n - 1;
  BaseHeap* h = m->mem->LookupHeap(addr);
  if (!h || h != m->mem->LookupHeap(last)) return nullptr;
  uint32_t ps = h->page_size() ? h->page_size() : 0x1000;
  for (uint64_t a = addr & ~uint64_t(ps - 1); a <= last; a += ps) {
    uint32_t p = 0;
    if (!h->QueryProtect(uint32_t(a), &p) || !(p & need)) return nullptr;
  }
  return h;
}

bool ReadGuest(Mgr* m, uint32_t addr, uint32_t n, uint8_t* out) {
  if (!CheckRange(m, addr, n, kMemoryProtectRead)) return false;
  return HostCopyOut(m, out, m->mem->TranslateVirtual<const uint8_t*>(addr), n);
}

bool ReadU32(Mgr* m, uint32_t addr, uint32_t* out) {
  uint8_t b[4];
  if (!ReadGuest(m, addr, 4, b)) return false;
  *out = (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | b[3];
  return true;
}

// Where a patch may write: the XEX image heap, or the virtual heap. Physical heaps (GPU-visible memory) are refused.
bool WritableRegion(Mgr* m, uint32_t addr, uint32_t n) {
  if (n == 0 || addr < 0x10000 || uint64_t(addr) + n > 0x100000000ull) return false;
  BaseHeap* h = m->mem->LookupHeap(addr);
  if (!h || h != m->mem->LookupHeap(addr + n - 1)) return false;
  return h->heap_type() == HeapType::kGuestXex || h->heap_type() == HeapType::kGuestVirtual;
}

// Writes bytes into guest memory; a read-only page (XEX code, .rdata) is made writable for the write and put back.
bool WriteGuest(Mgr* m, uint32_t addr, const uint8_t* data, uint32_t n) {
  if (!WritableRegion(m, addr, n)) return false;
  BaseHeap* h = m->mem->LookupHeap(addr);
  uint32_t ps = h->page_size() ? h->page_size() : 0x1000;
  uint32_t last = addr + n - 1;
  std::vector<std::pair<uint32_t, uint32_t>> restore;
  bool ok = true;
  for (uint64_t a = addr & ~uint64_t(ps - 1); a <= last; a += ps) {
    uint32_t p = 0;
    if (!h->QueryProtect(uint32_t(a), &p) || !(p & kMemoryProtectRead)) {
      ok = false;
      break;
    }
    if (!(p & kMemoryProtectWrite)) {
      if (!h->Protect(uint32_t(a), ps, p | kMemoryProtectWrite)) {
        ok = false;
        break;
      }
      restore.emplace_back(uint32_t(a), p);
    }
  }
  if (ok) std::memcpy(m->mem->TranslateVirtual<uint8_t*>(addr), data, n);
  for (auto it = restore.rbegin(); it != restore.rend(); ++it) h->Protect(it->first, ps, it->second);
  return ok;
}

// ---------------------------------------------------------------------------------------------------------------------
// conditions
// ---------------------------------------------------------------------------------------------------------------------
std::unique_ptr<Cond> ParseCond(const rj::Value& v, std::string* err, int depth = 0) {
  if (depth > 8 || !v.IsObject()) {
    *err = "condition is not an object (or nested too deep)";
    return nullptr;
  }
  auto c = std::make_unique<Cond>();
  if (v.HasMember("ref")) {
    if (!v["ref"].IsString()) {
      *err = "ref is not a string";
      return nullptr;
    }
    c->kind = Cond::kRef;
    c->ref = v["ref"].GetString();
    return c;
  }
  if (v.HasMember("all") || v.HasMember("any")) {
    const char* key = v.HasMember("all") ? "all" : "any";
    c->kind = v.HasMember("all") ? Cond::kAll : Cond::kAny;
    if (!v[key].IsArray() || v[key].Empty()) {
      *err = std::string(key) + " is not a non-empty array";
      return nullptr;
    }
    for (auto& e : v[key].GetArray()) {
      auto k = ParseCond(e, err, depth + 1);
      if (!k) return nullptr;
      c->kids.push_back(std::move(k));
    }
    return c;
  }
  if (v.HasMember("not")) {
    c->kind = Cond::kNot;
    auto k = ParseCond(v["not"], err, depth + 1);
    if (!k) return nullptr;
    c->kids.push_back(std::move(k));
    return c;
  }
  if (!v.HasMember("read") || !v["read"].IsObject() || !v.HasMember("op") || !v["op"].IsString() || !v.HasMember("value")) {
    *err = "leaf needs read, op and value";
    return nullptr;
  }
  c->kind = Cond::kLeaf;
  const rj::Value& r = v["read"];
  if (!r.HasMember("addr") || !GetU32(r["addr"], &c->leaf.addr)) {
    *err = "read.addr missing or not a u32";
    return nullptr;
  }
  if (r.HasMember("via")) {
    if (!r["via"].IsArray() || r["via"].Size() > 6) {
      *err = "read.via is not an array of at most 6";
      return nullptr;
    }
    for (auto& e : r["via"].GetArray()) {
      uint32_t off = 0;
      if (!GetU32(e, &off)) {
        *err = "read.via element is not a u32";
        return nullptr;
      }
      c->leaf.via.push_back(off);
    }
  }
  if (r.HasMember("size")) {
    uint32_t sz = 0;
    if (!GetU32(r["size"], &sz) || !(sz == 1 || sz == 2 || sz == 4)) {
      *err = "read.size must be 1, 2 or 4";
      return nullptr;
    }
    c->leaf.size = sz;
  }
  std::string op = v["op"].GetString();
  if (op == "==") c->leaf.op = kEq;
  else if (op == "!=") c->leaf.op = kNe;
  else if (op == "<") c->leaf.op = kLt;
  else if (op == "<=") c->leaf.op = kLe;
  else if (op == ">") c->leaf.op = kGt;
  else if (op == ">=") c->leaf.op = kGe;
  else if (op == "&") c->leaf.op = kAnd;
  else {
    *err = "unknown op " + op;
    return nullptr;
  }
  if (!GetU32(v["value"], &c->leaf.value)) {
    *err = "value is not a u32";
    return nullptr;
  }
  if (v.HasMember("mask") && !GetU32(v["mask"], &c->leaf.mask)) {
    *err = "mask is not a u32";
    return nullptr;
  }
  return c;
}

bool EvalCond(Mgr* m, const Cond& c, int depth);

bool EvalLeaf(Mgr* m, const Leaf& l) {
  uint32_t a = l.addr;
  for (uint32_t off : l.via) {
    uint32_t p = 0;
    if (!ReadU32(m, a, &p)) return false;
    a = p + off;
  }
  uint8_t b[4];
  if (!ReadGuest(m, a, l.size, b)) return false;
  uint32_t v = 0;
  for (uint32_t i = 0; i < l.size; ++i) v = (v << 8) | b[i];
  v &= l.mask;
  switch (l.op) {
    case kEq: return v == l.value;
    case kNe: return v != l.value;
    case kLt: return v < l.value;
    case kLe: return v <= l.value;
    case kGt: return v > l.value;
    case kGe: return v >= l.value;
    case kAnd: return (v & l.value) != 0;
  }
  return false;
}

bool EvalCond(Mgr* m, const Cond& c, int depth) {
  if (depth > 8) return false;
  switch (c.kind) {
    case Cond::kLeaf: return EvalLeaf(m, c.leaf);
    case Cond::kAll:
      for (auto& k : c.kids) if (!EvalCond(m, *k, depth + 1)) return false;
      return true;
    case Cond::kAny:
      for (auto& k : c.kids) if (EvalCond(m, *k, depth + 1)) return true;
      return false;
    case Cond::kNot: return !EvalCond(m, *c.kids[0], depth + 1);
    case Cond::kRef: {
      auto it = m->conds.find(c.ref);
      if (it == m->conds.end() || !it->second->body) return false;
      return EvalCond(m, *it->second->body, depth + 1);
    }
  }
  return false;
}

bool AddNamedCond(Mgr* m, const std::string& name, const rj::Value& v, std::string* err, bool replace) {
  if (!ValidName(name)) {
    *err = "bad condition name";
    return false;
  }
  auto body = ParseCond(v, err);
  if (!body) return false;
  auto it = m->conds.find(name);
  if (it != m->conds.end() && !replace) {
    *err = "duplicate condition name (first definition kept)";
    return false;
  }
  auto nc = std::make_unique<NamedCond>();
  nc->name = name;
  nc->body = std::move(body);
  if (v.HasMember("stable_ms")) GetU32(v["stable_ms"], &nc->stable_ms);
  if (v.HasMember("release_ms")) GetU32(v["release_ms"], &nc->release_ms);
  m->conds[name] = std::move(nc);
  return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// patches
// ---------------------------------------------------------------------------------------------------------------------
Patch* Find(Mgr* m, const std::string& name) {
  for (auto& p : m->patches) if (p->name == name) return p.get();
  return nullptr;
}

std::unique_ptr<Patch> ParsePatch(Mgr* m, const rj::Value& v, const std::string& file, std::string* err) {
  if (!v.IsObject()) {
    *err = "patch is not an object";
    return nullptr;
  }
  auto p = std::make_unique<Patch>();
  p->file = file;
  if (!v.HasMember("name") || !v["name"].IsString() || !ValidName(v["name"].GetString())) {
    *err = "name missing or not [a-z0-9_.-]{1,64}";
    return nullptr;
  }
  p->name = v["name"].GetString();
  if (v.HasMember("group") && v["group"].IsString()) p->group = v["group"].GetString();
  if (v.HasMember("kind") && v["kind"].IsString()) p->kind = v["kind"].GetString();
  if (v.HasMember("enabled") && v["enabled"].IsBool()) p->enabled = v["enabled"].GetBool();
  std::string trig = v.HasMember("trigger") && v["trigger"].IsString() ? v["trigger"].GetString() : "";
  if (trig == "boot") p->trigger = Trigger::kBoot;
  else if (trig == "world") p->trigger = Trigger::kWorld;
  else if (trig == "manual") p->trigger = Trigger::kManual;
  else {
    *err = "trigger must be boot, world or manual";
    return nullptr;
  }
  if (v.HasMember("stable_ms") && GetU32(v["stable_ms"], &p->stable_ms)) p->stable_set = true;
  if (v.HasMember("release_ms") && GetU32(v["release_ms"], &p->release_ms)) p->release_set = true;
  if (p->trigger == Trigger::kWorld) {
    if (!v.HasMember("when")) {
      *err = "a world patch needs `when`";
      return nullptr;
    }
    if (v["when"].IsString()) {
      p->when = v["when"].GetString();
    } else {
      p->inline_cond = ParseCond(v["when"], err);
      if (!p->inline_cond) return nullptr;
      if (!p->stable_set && v["when"].HasMember("stable_ms")) GetU32(v["when"]["stable_ms"], &p->stable_ms);
      if (!p->release_set && v["when"].HasMember("release_ms")) GetU32(v["when"]["release_ms"], &p->release_ms);
    }
  }
  if (!v.HasMember("sites") || !v["sites"].IsArray() || v["sites"].Empty() || v["sites"].Size() > kMaxSites) {
    *err = "sites must be an array of 1..64";
    return nullptr;
  }
  for (auto& s : v["sites"].GetArray()) {
    Site site;
    if (!s.IsObject() || !s.HasMember("addr") || !GetU32(s["addr"], &site.addr) || !s.HasMember("orig") || !s["orig"].IsString() ||
        !s.HasMember("new") || !s["new"].IsString() || !ParseHexBytes(s["orig"].GetString(), &site.orig) ||
        !ParseHexBytes(s["new"].GetString(), &site.nw)) {
      *err = "a site needs addr, orig and new (hex)";
      return nullptr;
    }
    if (site.orig.size() != site.nw.size() || site.orig.size() > kMaxSiteBytes) {
      *err = "site orig/new differ in length or exceed 256 bytes";
      return nullptr;
    }
    if (site.orig == site.nw) {
      *err = "site orig equals new";
      return nullptr;
    }
    if (uint64_t(site.addr) + site.orig.size() > 0x100000000ull) {
      *err = "site runs past 4 GB";
      return nullptr;
    }
    p->sites.push_back(std::move(site));
  }
  return p;
}

// Which sites hold orig / new / something else right now.
struct Probe {
  int n_orig = 0, n_new = 0, n_other = 0, n_unreadable = 0;
  std::vector<std::vector<uint8_t>> cur;
};
Probe ProbeSites(Mgr* m, const Patch& p) {
  Probe r;
  for (auto& s : p.sites) {
    std::vector<uint8_t> cur(s.orig.size());
    if (!ReadGuest(m, s.addr, uint32_t(cur.size()), cur.data())) {
      ++r.n_unreadable;
      r.cur.emplace_back();
      continue;
    }
    if (cur == s.orig) ++r.n_orig;
    else if (cur == s.nw) ++r.n_new;
    else ++r.n_other;
    r.cur.push_back(std::move(cur));
  }
  return r;
}

// True when a site is code: declared so, or covered by a function that has been translated.
bool IsCodeSite(Mgr* m, const Patch& p, const Site& s) {
  if (s.addr < kCodeLo || s.addr >= kCodeHi) return false;
  if (p.kind == "code") return true;
  auto* proc = m->emu->processor();
  return proc && !proc->FindFunctionsWithAddress(s.addr).empty();
}

void InvalidateCode(Mgr* m, const Site& s) {
  auto* proc = m->emu->processor();
  if (proc) proc->XdrInvalidateCode(s.addr, uint32_t(s.orig.size()));
}

// Apply (restore == false) or restore (true). `how` is for the log. Returns true when the patch is in the wanted state.
bool Apply(Mgr* m, Patch& p, bool restore, const char* how, std::string* detail = nullptr) {
  Probe pr = ProbeSites(m, p);
  auto fail = [&](const std::string& why) {
    bool changed = p.msg != why;  // a world patch that stays blocked logs once, not every retry
    p.msg = why;
    if (detail) *detail = why;
    if (changed) Log(m, fmt::format("{} {} {} REFUSED: {}", p.name, how, restore ? "restore" : "apply", why));
    m->dirty = true;
    return false;
  };
  if (pr.n_unreadable) return fail("a site is not mapped/readable");
  if (!restore) {
    if (pr.n_other) {
      int k = 0;
      for (size_t i = 0; i < p.sites.size(); ++i) {
        if (pr.cur[i] != p.sites[i].orig && pr.cur[i] != p.sites[i].nw) { k = int(i); break; }
      }
      return fail(fmt::format("site {} {:08X} holds {} (expected {})", k, p.sites[k].addr, Hex(pr.cur[k]), Hex(p.sites[k].orig)));
    }
    if (pr.n_new == int(p.sites.size())) {
      p.st = St::kApplied;
      p.msg = "already applied";
      Log(m, fmt::format("{} {} already applied ({} sites)", p.name, how, p.sites.size()));
      m->dirty = true;
      return true;
    }
    bool jit_needed = false;
    for (auto& s : p.sites) {
      if (!WritableRegion(m, s.addr, uint32_t(s.orig.size()))) return fail(fmt::format("{:08X} is outside the XEX/virtual heaps", s.addr));
      if (IsCodeSite(m, p, s)) jit_needed = true;
    }
    bool boot = std::strcmp(how, "boot") == 0;
    if (jit_needed && !boot && !m->jit) return fail("code patch outside boot needs XDR_PATCH_JIT=1");
    for (size_t i = 0; i < p.sites.size(); ++i) {
      if (pr.cur[i] != p.sites[i].orig) continue;  // already new (a partial earlier state): leave it
      if (!WriteGuest(m, p.sites[i].addr, p.sites[i].nw.data(), uint32_t(p.sites[i].nw.size()))) return fail(fmt::format("write to {:08X} failed", p.sites[i].addr));
      if (jit_needed && !boot) InvalidateCode(m, p.sites[i]);
    }
    p.code = jit_needed;
    p.st = St::kApplied;
    ++p.applied_n;
    p.msg = "applied";
    Log(m, fmt::format("{} {} applied ({} sites{})", p.name, how, p.sites.size(), jit_needed ? ", code" : ""));
    m->dirty = true;
    return true;
  }
  // restore: write orig where the site still holds new; anything else is left alone
  if (p.code && !m->jit && pr.n_new > 0) return fail("restoring a code patch needs XDR_PATCH_JIT=1");
  if (pr.n_orig == int(p.sites.size())) {
    p.st = St::kIdle;
    p.msg = "original in place";
    m->dirty = true;
    return true;
  }
  bool any_other = false;
  for (size_t i = 0; i < p.sites.size(); ++i) {
    if (pr.cur[i] == p.sites[i].nw) {
      if (!WriteGuest(m, p.sites[i].addr, p.sites[i].orig.data(), uint32_t(p.sites[i].orig.size()))) return fail(fmt::format("restore of {:08X} failed", p.sites[i].addr));
      if (p.code) InvalidateCode(m, p.sites[i]);
    } else if (pr.cur[i] != p.sites[i].orig) {
      any_other = true;
    }
  }
  p.st = St::kIdle;
  ++p.restored_n;
  p.msg = any_other ? "restored (some sites held other bytes and were left)" : "restored";
  Log(m, fmt::format("{} {} {}", p.name, how, p.msg));
  m->dirty = true;
  return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// files
// ---------------------------------------------------------------------------------------------------------------------
bool ReadWholeFile(const std::string& path, std::string* out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  *out = ss.str();
  return true;
}

void Register(Mgr* m, std::unique_ptr<Patch> p) {
  if (m->off.count(p->name) || (!p->group.empty() && m->off.count(p->group))) {
    p->env_off = true;
    p->enabled = false;
  }
  m->patches.push_back(std::move(p));
  m->dirty = true;
}

void LoadFile(Mgr* m, const std::string& path) {
  std::string text;
  if (!ReadWholeFile(path, &text)) {
    Log(m, fmt::format("file {} not readable", path));
    return;
  }
  rj::Document d;
  d.Parse(text.c_str());
  if (d.HasParseError() || !d.IsObject()) {
    Log(m, fmt::format("file {} is not valid JSON (offset {})", path, d.HasParseError() ? d.GetErrorOffset() : 0));
    return;
  }
  if (!d.HasMember("format") || !d["format"].IsString() || std::string(d["format"].GetString()) != "xdr-patch/1") {
    Log(m, fmt::format("file {} has no format xdr-patch/1", path));
    return;
  }
  m->files.push_back(path);
  if (d.HasMember("conditions") && d["conditions"].IsObject()) {
    for (auto it = d["conditions"].MemberBegin(); it != d["conditions"].MemberEnd(); ++it) {
      std::string err;
      std::string name = it->name.GetString();
      auto have = m->conds.find(name);
      if (have != m->conds.end()) continue;  // first definition wins
      if (!AddNamedCond(m, name, it->value, &err, false)) Log(m, fmt::format("{}: condition {} refused: {}", path, name, err));
    }
  }
  uint32_t good = 0, bad = 0;
  if (d.HasMember("patches") && d["patches"].IsArray()) {
    for (auto& v : d["patches"].GetArray()) {
      std::string err;
      auto p = ParsePatch(m, v, path, &err);
      if (!p) {
        ++bad;
        Log(m, fmt::format("{}: patch refused: {}", path, err));
        continue;
      }
      if (Find(m, p->name)) {
        ++bad;
        Log(m, fmt::format("{}: patch {} refused: duplicate name", path, p->name));
        continue;
      }
      ++good;
      Register(m, std::move(p));
    }
  }
  Log(m, fmt::format("loaded {}: {} patches{}", path, good, bad ? fmt::format(", {} refused", bad) : ""));
}

// ---------------------------------------------------------------------------------------------------------------------
// status and control channel
// ---------------------------------------------------------------------------------------------------------------------
const char* StName(const Patch& p) {
  if (!p.enabled) return p.env_off ? "off" : "disabled";
  switch (p.st) {
    case St::kApplied: return "applied";
    case St::kRefused: return "refused";
    case St::kIdle: break;
  }
  if (p.trigger == Trigger::kWorld && p.cond_last) return "pending";
  return "idle";
}

void WriteStatus(Mgr* m) {
  if (m->dir.empty()) return;
  rj::StringBuffer sb;
  rj::Writer<rj::StringBuffer> w(sb);
  w.StartObject();
  w.Key("t");
  w.Double(std::chrono::duration<double>(Clock::now() - m->t0).count());
  w.Key("jit");
  w.Bool(m->jit);
  w.Key("files");
  w.StartArray();
  for (auto& f : m->files) w.String(f.c_str());
  w.EndArray();
  w.Key("patches");
  w.StartArray();
  for (auto& pp : m->patches) {
    Patch& p = *pp;
    w.StartObject();
    w.Key("name"); w.String(p.name.c_str());
    w.Key("group"); w.String(p.group.c_str());
    w.Key("file"); w.String(p.file.c_str());
    w.Key("trigger"); w.String(p.trigger == Trigger::kBoot ? "boot" : p.trigger == Trigger::kWorld ? "world" : "manual");
    w.Key("state"); w.String(StName(p));
    w.Key("enabled"); w.Bool(p.enabled);
    w.Key("when"); w.String(p.when.c_str());
    w.Key("cond"); w.Bool(p.cond_last);
    w.Key("msg"); w.String(p.msg.c_str());
    w.Key("applied_n"); w.Uint(p.applied_n);
    w.Key("restored_n"); w.Uint(p.restored_n);
    w.Key("reapplied_n"); w.Uint(p.reapplied_n);
    w.Key("code"); w.Bool(p.code);
    w.Key("sites");
    w.StartArray();
    Probe pr = ProbeSites(m, p);
    for (size_t i = 0; i < p.sites.size(); ++i) {
      w.StartObject();
      char a[16];
      std::snprintf(a, sizeof(a), "0x%08X", p.sites[i].addr);
      w.Key("addr"); w.String(a);
      w.Key("orig"); w.String(Hex(p.sites[i].orig).c_str());
      w.Key("new"); w.String(Hex(p.sites[i].nw).c_str());
      w.Key("now"); w.String(i < pr.cur.size() ? Hex(pr.cur[i]).c_str() : "");
      w.EndObject();
    }
    w.EndArray();
    w.EndObject();
  }
  w.EndArray();
  w.Key("conditions");
  w.StartObject();
  for (auto& kv : m->conds) {
    w.Key(kv.first.c_str());
    w.Bool(kv.second->body ? EvalCond(m, *kv.second->body, 0) : false);
  }
  w.EndObject();
  w.EndObject();
  std::string tmp = m->dir + "/xdr_patch.status.json.tmp", fin = m->dir + "/xdr_patch.status.json";
  if (FILE* f = std::fopen(tmp.c_str(), "wb")) {
    std::fwrite(sb.GetString(), 1, sb.GetSize(), f);
    std::fclose(f);
    std::rename(tmp.c_str(), fin.c_str());
  }
  m->dirty = false;
}

void AppendOut(Mgr* m, const std::string& line) {
  if (m->dir.empty()) return;
  if (FILE* f = std::fopen((m->dir + "/xdr_patch.out").c_str(), "ab")) {
    std::fwrite(line.data(), 1, line.size(), f);
    std::fputc('\n', f);
    std::fclose(f);
  }
}

void Reply(Mgr* m, int64_t id, bool ok, const std::string& op, const std::string& name, const std::string& msg, Patch* p) {
  rj::StringBuffer sb;
  rj::Writer<rj::StringBuffer> w(sb);
  w.StartObject();
  w.Key("id"); w.Int64(id);
  w.Key("ok"); w.Bool(ok);
  w.Key("op"); w.String(op.c_str());
  w.Key("name"); w.String(name.c_str());
  w.Key("msg"); w.String(msg.c_str());
  if (p) {
    w.Key("state"); w.String(StName(*p));
    Probe pr = ProbeSites(m, *p);
    w.Key("sites");
    w.StartArray();
    for (size_t i = 0; i < p->sites.size(); ++i) {
      w.StartObject();
      char a[16];
      std::snprintf(a, sizeof(a), "0x%08X", p->sites[i].addr);
      w.Key("addr"); w.String(a);
      w.Key("now"); w.String(i < pr.cur.size() ? Hex(pr.cur[i]).c_str() : "");
      w.EndObject();
    }
    w.EndArray();
  }
  w.EndObject();
  AppendOut(m, sb.GetString());
  Log(m, fmt::format("ctl {} {} {}{}", op, name, ok ? "ok" : "failed: ", ok ? "" : msg));
}

void RemovePatch(Mgr* m, Patch* p) {
  for (auto it = m->patches.begin(); it != m->patches.end(); ++it) {
    if (it->get() == p) {
      m->patches.erase(it);
      break;
    }
  }
}

void HandleCmd(Mgr* m, const std::string& line) {
  rj::Document d;
  d.Parse(line.c_str());
  if (d.HasParseError() || !d.IsObject() || !d.HasMember("op") || !d["op"].IsString()) {
    Reply(m, -1, false, "?", "", "not a JSON object with op", nullptr);
    return;
  }
  int64_t id = d.HasMember("id") && d["id"].IsInt64() ? d["id"].GetInt64() : -1;
  std::string op = d["op"].GetString();
  std::string name = d.HasMember("name") && d["name"].IsString() ? d["name"].GetString() : "";
  if (op == "status") {
    WriteStatus(m);
    Reply(m, id, true, op, "", "status written", nullptr);
    return;
  }
  if (op == "cond") {
    std::string err;
    if (name.empty() || !d.HasMember("cond")) {
      Reply(m, id, false, op, name, "needs name and cond", nullptr);
      return;
    }
    bool ok = AddNamedCond(m, name, d["cond"], &err, true);
    Reply(m, id, ok, op, name, ok ? "condition set" : err, nullptr);
    m->dirty = true;
    return;
  }
  if (op == "add" || op == "apply") {
    if (!d.HasMember("patch")) {
      Reply(m, id, false, op, name, "needs patch", nullptr);
      return;
    }
    std::string err;
    auto np = ParsePatch(m, d["patch"], "ctl", &err);
    if (!np) {
      Reply(m, id, false, op, name, err, nullptr);
      return;
    }
    name = np->name;
    if (op == "apply") np->trigger = Trigger::kManual;  // an editor apply is immediate and is not undone by a condition
    if (Patch* old = Find(m, name)) {
      if (old->st == St::kApplied) {
        Apply(m, *old, true, "ctl");
      }
      RemovePatch(m, old);
    }
    Register(m, std::move(np));
    Patch* p = Find(m, name);
    if (op == "add") {
      Reply(m, id, true, op, name, "added", p);
      return;
    }
    p->enabled = true;
    std::string det;
    bool ok = Apply(m, *p, false, "ctl", &det);
    Reply(m, id, ok, op, name, ok ? p->msg : det, p);
    return;
  }
  Patch* p = Find(m, name);
  if (!p) {
    Reply(m, id, false, op, name, "no such patch", nullptr);
    return;
  }
  if (op == "revert") {
    std::string det;
    bool ok = Apply(m, *p, true, "ctl", &det);
    p->enabled = false;  // an editor revert keeps a world patch from re-applying itself
    Reply(m, id, ok, op, name, ok ? p->msg : det, p);
  } else if (op == "remove") {
    if (p->st == St::kApplied) Apply(m, *p, true, "ctl");
    Reply(m, id, true, op, name, "removed", nullptr);
    RemovePatch(m, p);
    m->dirty = true;
  } else if (op == "enable" || op == "disable") {
    p->enabled = op == "enable";
    m->dirty = true;
    Reply(m, id, true, op, name, p->enabled ? "enabled" : "disabled", p);
  } else {
    Reply(m, id, false, op, name, "unknown op", p);
  }
}

void PollCtl(Mgr* m) {
#if XE_PLATFORM_LINUX
  if (m->dir.empty()) return;
  std::string path = m->dir + "/xdr_patch.ctl";
  struct stat st;
  if (stat(path.c_str(), &st) != 0) return;
  uint64_t size = uint64_t(st.st_size);
  if (size < m->ctl_off) m->ctl_off = 0;  // truncated: start over
  if (size == m->ctl_off) return;
  std::ifstream f(path, std::ios::binary);
  if (!f) return;
  f.seekg(std::streamoff(m->ctl_off));
  std::string buf(size_t(size - m->ctl_off), '\0');
  f.read(&buf[0], std::streamsize(buf.size()));
  buf.resize(size_t(f.gcount()));
  size_t last = buf.rfind('\n');
  if (last == std::string::npos) return;  // no complete line yet
  m->ctl_off += last + 1;
  size_t pos = 0;
  while (pos <= last) {
    size_t nl = buf.find('\n', pos);
    if (nl == std::string::npos || nl > last) break;
    std::string line = buf.substr(pos, nl - pos);
    pos = nl + 1;
    if (!line.empty()) HandleCmd(m, line);
  }
#endif
}

// ---------------------------------------------------------------------------------------------------------------------
// world patches
// ---------------------------------------------------------------------------------------------------------------------
void PollWorld(Mgr* m) {
  auto now = Clock::now();
  for (auto& pp : m->patches) {
    Patch& p = *pp;
    if (p.trigger != Trigger::kWorld) continue;
    if (!p.enabled) {
      continue;
    }
    bool cond = false;
    uint32_t stable = p.stable_ms, release = p.release_ms;
    if (p.inline_cond) {
      cond = EvalCond(m, *p.inline_cond, 0);
    } else {
      auto it = m->conds.find(p.when);
      if (it != m->conds.end() && it->second->body) {
        cond = EvalCond(m, *it->second->body, 0);
        if (!p.stable_set) stable = it->second->stable_ms;
        if (!p.release_set) release = it->second->release_ms;
      } else if (p.msg != "condition not defined") {
        p.msg = "condition not defined";
        Log(m, fmt::format("{} world: condition {} is not defined in any loaded file (add patches/game/conditions.json)", p.name, p.when));
        m->dirty = true;
      }
    }
    if (cond != p.cond_last) {
      p.cond_last = cond;
      p.cond_since = now;
      m->dirty = true;
      Log(m, fmt::format("{} condition {} {}", p.name, p.when.empty() ? "(inline)" : p.when, cond ? "true" : "false"));
    }
    auto held = std::chrono::duration_cast<std::chrono::milliseconds>(now - p.cond_since).count();
    if (p.st == St::kApplied) {
      if (!p.cond_last && held >= release) {
        Apply(m, p, true, "world");
        continue;
      }
      // a load may have put the original bytes back: write them again (only sites that hold orig)
      Probe pr = ProbeSites(m, p);
      if (pr.n_orig > 0 && pr.n_unreadable == 0) {
        bool ok = true;
        bool jit_needed = p.code;
        for (size_t i = 0; i < p.sites.size() && ok; ++i) {
          if (pr.cur[i] != p.sites[i].orig) continue;
          if (!WriteGuest(m, p.sites[i].addr, p.sites[i].nw.data(), uint32_t(p.sites[i].nw.size()))) ok = false;
          else if (jit_needed) InvalidateCode(m, p.sites[i]);
        }
        if (ok) {
          ++p.reapplied_n;
          p.msg = "re-applied after the memory was overwritten";
          Log(m, fmt::format("{} world re-applied ({} sites held the original)", p.name, pr.n_orig));
          m->dirty = true;
        }
      } else if (pr.n_other > 0 && p.msg != "diverged") {
        p.msg = "diverged";
        Log(m, fmt::format("{} world diverged: a site holds neither orig nor new", p.name));
        m->dirty = true;
      }
    } else if (p.cond_last && held >= stable && now >= p.retry_at) {
      if (!Apply(m, p, false, "world")) {
        p.retry_at = now + std::chrono::seconds(5);
      }
    }
  }
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// entry points
// ---------------------------------------------------------------------------------------------------------------------
void ApplyBoot(Emulator* emulator) {
  const char* env = std::getenv("XDR_PATCH_FILES");
  if (!env || !*env || g_mgr) return;
  auto* m = new Mgr();
  m->emu = emulator;
  m->mem = emulator->memory();
  if (const char* j = std::getenv("XDR_PATCH_JIT"); j && *j && *j != '0') m->jit = true;
  if (const char* d = std::getenv("XDR_DUMP_DIR"); d && *d) m->dir = d;
  if (const char* o = std::getenv("XDR_PATCH_OFF"); o && *o) {
    std::string s = o;
    size_t pos = 0;
    while (pos <= s.size()) {
      size_t e = s.find(',', pos);
      if (e == std::string::npos) e = s.size();
      if (e > pos) m->off.insert(s.substr(pos, e - pos));
      pos = e + 1;
    }
  }
  g_mgr = m;
  Log(m, fmt::format("applier on (files '{}', jit {}, ctl dir '{}')", env, m->jit ? "on" : "off", m->dir));
  std::string spec = env;
  size_t pos = 0;
  while (pos <= spec.size()) {
    size_t e = spec.find(',', pos);
    if (e == std::string::npos) e = spec.size();
    std::string path = spec.substr(pos, e - pos);
    pos = e + 1;
    if (path.empty() || path == "-" || path == "none") continue;
    LoadFile(m, path);
  }
  for (auto& pp : m->patches) {
    Patch& p = *pp;
    if (p.trigger != Trigger::kBoot) continue;
    if (!p.enabled) {
      Log(m, fmt::format("{} boot {}", p.name, p.env_off ? "off (XDR_PATCH_OFF)" : "disabled"));
      continue;
    }
    if (!Apply(m, p, false, "boot")) p.st = St::kRefused;
  }
#if XE_PLATFORM_LINUX
  // The ctl file of an earlier session in the same run directory is not replayed.
  if (!m->dir.empty()) {
    struct stat st;
    std::string path = m->dir + "/xdr_patch.ctl";
    if (stat(path.c_str(), &st) == 0) m->ctl_off = uint64_t(st.st_size);
  }
#endif
  WriteStatus(m);
  g_active.store(1, std::memory_order_release);
}

void OnSafePoint() {
  Mgr* m = g_mgr;
  if (!m) return;
  auto now = Clock::now();
  if (now < m->next_poll) return;
  if (!xdr_xcall::OnGameLoopThread()) return;
  m->next_poll = now + std::chrono::milliseconds(kPollMs);
  if (now >= m->next_ctl) {
    m->next_ctl = now + std::chrono::milliseconds(kCtlMs);
    PollCtl(m);
  }
  PollWorld(m);
  if (m->dirty && now >= m->next_status) {
    m->next_status = now + std::chrono::milliseconds(kStatusMs);
    WriteStatus(m);
  }
}

}  // namespace xdr_patch
}  // namespace xe
