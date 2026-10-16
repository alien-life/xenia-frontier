/**
 * XeniaDestiny: the shader-creation hook (see xdr_shader_hook.h and NOTES_SC_B.md).
 */
#include "xenia/gpu/xdr_shader_hook.h"

#include <atomic>
#include <cctype>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/byte_order.h"
#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/xxhash.h"
#include "xenia/cpu/ppc/ppc_context.h"
#include "xenia/cpu/processor.h"
#include "xenia/cpu/xdr_trace.h"
#include "xenia/gpu/xdr_shader_intake.h"
#include "xenia/gpu/xenos.h"
#include "xenia/memory.h"

DEFINE_string(xdr_shader_hook, "",
              "XeniaDestiny: hooks on the title's shader-creation functions: "
              "<addr>:ptr=<expr>,dw=<expr>,type=<vs|ps|expr@bit>[,space=virt|phys][,skip=<expr>][,dwunit=bytes]"
              "[;<spec>...]. Empty = off. See research/release/shaders/NOTES_SC_B.md.",
              "GPU");

namespace xe {
namespace gpu {
namespace xdr_shader_hook {

namespace {

// ---- expression tree --------------------------------------------------------------------------
struct Expr {
  enum Kind { kConst, kReg, kPtr, kLoadVirtual, kLoadPhysical, kBinary } kind = kConst;
  uint64_t value = 0;  // kConst; kReg: register number
  int width = 4;       // loads: 1, 2, 4, 8
  std::unique_ptr<Expr> a, b;  // kLoad*: a = address; kBinary: a (op) b
  char op = 0;  // + - * & | > (shift right) < (shift left)
};

struct Env {
  cpu::ppc::PPCContext* ctx;
  Memory* mem;
  uint64_t ptr;  // the `p` atom
};

bool VirtualReadable(Memory* mem, uint32_t address, uint32_t length) {
  if (address < 0x10000 || !length || uint64_t(address) + length > 0x100000000ull) {
    return false;
  }
  BaseHeap* heap = mem->LookupHeap(address);
  uint32_t p0 = 0, p1 = 0;
  uint32_t last = address + length - 1;
  return heap && heap == mem->LookupHeap(last) && heap->QueryProtect(address, &p0) &&
         heap->QueryProtect(last, &p1) && (p0 & kMemoryProtectRead) &&
         (p1 & kMemoryProtectRead);
}

bool PhysicalReadable(uint64_t address, uint64_t length) {
  return length && address + length <= 0x20000000ull;
}

// PPC registers hold 32-bit guest pointers sign-extended (lis 0x8200 -> 0xFFFFFFFF82000000): addresses use the low 32 bits then.
uint64_t NormalizeAddress(uint64_t v) {
  return (v >> 32) == 0xFFFFFFFFull ? (v & 0xFFFFFFFFull) : v;
}

uint64_t Eval(const Expr& e, const Env& env, bool& ok) {
  switch (e.kind) {
    case Expr::kConst:
      return e.value;
    case Expr::kReg:
      return env.ctx->r[e.value];
    case Expr::kPtr:
      return env.ptr;
    case Expr::kLoadVirtual:
    case Expr::kLoadPhysical: {
      uint64_t addr = NormalizeAddress(Eval(*e.a, env, ok));
      if (!ok) return 0;
      const uint8_t* host = nullptr;
      if (e.kind == Expr::kLoadVirtual) {
        if (addr > 0xFFFFFFFFull || !VirtualReadable(env.mem, uint32_t(addr), uint32_t(e.width))) {
          ok = false;
          return 0;
        }
        host = env.mem->TranslateVirtual<const uint8_t*>(uint32_t(addr));
      } else {
        if (!PhysicalReadable(addr, uint64_t(e.width))) {
          ok = false;
          return 0;
        }
        host = env.mem->TranslatePhysical<const uint8_t*>(uint32_t(addr));
      }
      switch (e.width) {
        case 1: return *host;
        case 2: return xe::load_and_swap<uint16_t>(host);
        case 8: return xe::load_and_swap<uint64_t>(host);
        default: return xe::load_and_swap<uint32_t>(host);
      }
    }
    case Expr::kBinary: {
      uint64_t x = Eval(*e.a, env, ok);
      uint64_t y = Eval(*e.b, env, ok);
      switch (e.op) {
        case '+': return x + y;
        case '-': return x - y;
        case '*': return x * y;
        case '&': return x & y;
        case '|': return x | y;
        case '>': return y >= 64 ? 0 : x >> y;
        case '<': return y >= 64 ? 0 : x << y;
      }
      return 0;
    }
  }
  return 0;
}

struct Parser {
  const std::string& s;
  size_t i = 0;
  std::string error;
  explicit Parser(const std::string& str) : s(str) {}
  void Ws() { while (i < s.size() && std::isspace((unsigned char)s[i])) ++i; }
  bool Fail(const std::string& m) { if (error.empty()) error = m + " at col " + std::to_string(i); return false; }
  std::unique_ptr<Expr> ParseAtom() {
    Ws();
    auto e = std::make_unique<Expr>();
    if (i >= s.size()) { Fail("expression expected"); return nullptr; }
    char c = s[i];
    if ((c == 'r' || c == 'R') && i + 1 < s.size() && std::isdigit((unsigned char)s[i + 1])) {
      ++i;
      uint64_t n = 0;
      while (i < s.size() && std::isdigit((unsigned char)s[i])) n = n * 10 + (s[i++] - '0');
      if (n > 31) { Fail("register above r31"); return nullptr; }
      e->kind = Expr::kReg;
      e->value = n;
      return e;
    }
    if ((c == 'p' || c == 'P') && !(i + 1 < s.size() && std::isalnum((unsigned char)s[i + 1]))) {
      ++i;
      e->kind = Expr::kPtr;
      return e;
    }
    if (c == '[' || c == '{') {
      char close = c == '[' ? ']' : '}';
      ++i;
      e->kind = c == '[' ? Expr::kLoadVirtual : Expr::kLoadPhysical;
      e->a = ParseExpr();
      if (!e->a) return nullptr;
      Ws();
      if (i >= s.size() || s[i] != close) { Fail(std::string("'") + close + "' expected"); return nullptr; }
      ++i;
      if (i < s.size()) {  // width suffix
        char w = s[i];
        if (w == 'b') { e->width = 1; ++i; }
        else if (w == 'h') { e->width = 2; ++i; }
        else if (w == 'w') { e->width = 4; ++i; }
        else if (w == 'd') { e->width = 8; ++i; }
      }
      return e;
    }
    if (std::isxdigit((unsigned char)c)) {
      int base = 10;
      size_t j = i;
      if (c == '0' && i + 1 < s.size() && (s[i + 1] == 'x' || s[i + 1] == 'X')) { base = 16; j = i + 2; }
      char* end = nullptr;
      unsigned long long v = std::strtoull(s.c_str() + j, &end, base);
      if (end == s.c_str() + j) { Fail("number expected"); return nullptr; }
      i = size_t(end - s.c_str());
      e->kind = Expr::kConst;
      e->value = v;
      return e;
    }
    Fail(std::string("unexpected '") + c + "'");
    return nullptr;
  }
  // Left to right, no precedence: atom { (+|-|*|&|\||>>|<<) atom }
  std::unique_ptr<Expr> ParseExpr() {
    auto left = ParseAtom();
    while (left) {
      Ws();
      if (i >= s.size()) break;
      char c = s[i];
      char op = 0;
      if (c == '+' || c == '-' || c == '*' || c == '&' || c == '|') { op = c; ++i; }
      else if (c == '>' && i + 1 < s.size() && s[i + 1] == '>') { op = '>'; i += 2; }
      else if (c == '<' && i + 1 < s.size() && s[i + 1] == '<') { op = '<'; i += 2; }
      else break;
      auto right = ParseAtom();
      if (!right) return nullptr;
      auto bin = std::make_unique<Expr>();
      bin->kind = Expr::kBinary;
      bin->op = op;
      bin->a = std::move(left);
      bin->b = std::move(right);
      left = std::move(bin);
    }
    return left;
  }
};

// ---- spec -------------------------------------------------------------------------------------
struct Spec {
  uint32_t address = 0;
  std::string text;
  std::unique_ptr<Expr> ptr, dw, skip, type_expr, flag;
  uint64_t max_skip = ~0ull;
  bool physical = false;
  bool dw_in_bytes = false;
  int type_const = -1;  // 0 vs, 1 ps, -1 = from type_expr
  int type_bit = 0;
  bool type_invert = false;
  std::atomic<uint64_t> calls{0}, captured{0}, rejected{0}, seen_again{0}, flagged{0};
};

std::string Trim(const std::string& x) {
  size_t a = 0, b = x.size();
  while (a < b && std::isspace((unsigned char)x[a])) ++a;
  while (b > a && std::isspace((unsigned char)x[b - 1])) --b;
  return x.substr(a, b - a);
}

bool ParseExprString(const std::string& text, std::unique_ptr<Expr>& out, std::string& err) {
  Parser p(text);
  out = p.ParseExpr();
  p.Ws();
  if (!out) { err = p.error; return false; }
  if (p.i != text.size()) { err = "trailing '" + text.substr(p.i) + "'"; return false; }
  return true;
}

bool ParseSpec(const std::string& text, Spec& spec, std::string& err) {
  spec.text = text;
  size_t colon = text.find(':');
  if (colon == std::string::npos) { err = "':' after the address expected"; return false; }
  std::string addr = Trim(text.substr(0, colon));
  char* end = nullptr;
  unsigned long v = std::strtoul(addr.c_str(), &end, 16);
  if (addr.empty() || *end || !v) { err = "bad hex address '" + addr + "'"; return false; }
  spec.address = uint32_t(v);
  // Fields split at ',' outside brackets.
  std::vector<std::string> fields;
  int depth = 0;
  std::string cur;
  for (size_t i = colon + 1; i < text.size(); ++i) {
    char c = text[i];
    if (c == '[' || c == '{') ++depth;
    if (c == ']' || c == '}') --depth;
    if (c == ',' && depth == 0) { fields.push_back(cur); cur.clear(); }
    else cur += c;
  }
  if (!cur.empty()) fields.push_back(cur);
  bool have_type = false;
  for (const std::string& f : fields) {
    size_t eq = f.find('=');
    if (eq == std::string::npos) { err = "field '" + Trim(f) + "' needs '='"; return false; }
    std::string key = Trim(f.substr(0, eq)), val = Trim(f.substr(eq + 1));
    if (key == "ptr") {
      if (!ParseExprString(val, spec.ptr, err)) { err = "ptr: " + err; return false; }
    } else if (key == "dw") {
      if (!ParseExprString(val, spec.dw, err)) { err = "dw: " + err; return false; }
    } else if (key == "skip") {
      if (!ParseExprString(val, spec.skip, err)) { err = "skip: " + err; return false; }
    } else if (key == "maxskip") {
      spec.max_skip = std::strtoull(val.c_str(), nullptr, 0);
    } else if (key == "flag") {
      if (!ParseExprString(val, spec.flag, err)) { err = "flag: " + err; return false; }
    } else if (key == "space") {
      if (val == "phys") spec.physical = true;
      else if (val == "virt") spec.physical = false;
      else { err = "space= virt|phys"; return false; }
    } else if (key == "dwunit") {
      if (val == "bytes") spec.dw_in_bytes = true;
      else if (val == "dwords") spec.dw_in_bytes = false;
      else { err = "dwunit= dwords|bytes"; return false; }
    } else if (key == "type") {
      have_type = true;
      if (val == "vs") spec.type_const = 0;
      else if (val == "ps") spec.type_const = 1;
      else {
        // [!]expr[@bit]
        bool invert = false;
        if (!val.empty() && val[0] == '!') { invert = true; val = Trim(val.substr(1)); }
        size_t at = val.rfind('@');
        int bit = 0;
        if (at != std::string::npos) {
          bit = std::atoi(val.c_str() + at + 1);
          val = Trim(val.substr(0, at));
        }
        if (bit < 0 || bit > 63) { err = "type bit 0..63"; return false; }
        if (!ParseExprString(val, spec.type_expr, err)) { err = "type: " + err; return false; }
        spec.type_bit = bit;
        spec.type_invert = invert;
      }
    } else {
      err = "unknown field '" + key + "'";
      return false;
    }
  }
  if (!spec.ptr) { err = "ptr= is required"; return false; }
  if (!spec.dw) { err = "dw= is required"; return false; }
  if (!have_type) { err = "type= is required"; return false; }
  return true;
}

void Reject(Spec& spec, const char* reason, uint64_t a = 0, uint64_t b = 0) {
  uint64_t n = ++spec.rejected;
  if (n <= 10 || n % 1000 == 0) {
    XELOGI("XDR: hook: {:08X} rejected: {} ({:X} {:X}) (#{})", spec.address, reason, a, b, n);
  }
}

std::atomic<uint64_t> g_captured_total{0};

void Run(Spec& spec, void* raw_context) {
  auto* ctx = reinterpret_cast<cpu::ppc::PPCContext*>(raw_context);
  Memory* mem = ctx->processor ? ctx->processor->memory() : nullptr;
  if (!mem) return;
  ++spec.calls;
  Env env{ctx, mem, 0};
  bool ok = true;
  uint64_t ptr = NormalizeAddress(Eval(*spec.ptr, env, ok));
  if (!ok) return Reject(spec, "pointer expression unreadable");
  if (!ptr || ptr > 0xFFFFFFFFull) return Reject(spec, "pointer null or above 4 GB", ptr);
  env.ptr = ptr;
  uint64_t dwords = Eval(*spec.dw, env, ok);
  if (!ok) return Reject(spec, "dword count unreadable", ptr);
  if (spec.dw_in_bytes) {
    if (dwords & 3) return Reject(spec, "byte count not a multiple of 4", ptr, dwords);
    dwords /= 4;
  }
  uint64_t skip = spec.skip ? Eval(*spec.skip, env, ok) : 0;
  if (!ok) return Reject(spec, "skip unreadable", ptr);
  if (skip > spec.max_skip) return Reject(spec, "skip above maxskip", ptr, skip);
  if (spec.flag) {
    bool fok = true;
    if (Eval(*spec.flag, env, fok) != 0 && fok) {
      uint64_t n = ++spec.flagged;
      if (n <= 5 || n % 500 == 0) XELOGI("XDR: hook: {:08X} flag set (#{})", spec.address, n);
    }
  }
  if (dwords < 1 || dwords > 8192) return Reject(spec, "dword count out of 1..8192", ptr, dwords);
  uint64_t start = ptr + skip;
  if ((start & 3) || start > 0xFFFFFFFFull) return Reject(spec, "start misaligned or above 4 GB", start);
  uint32_t bytes = uint32_t(dwords * 4);
  const uint8_t* host;
  if (spec.physical) {
    if (!PhysicalReadable(start, bytes)) return Reject(spec, "physical range outside 512 MB", start, bytes);
    host = mem->TranslatePhysical<const uint8_t*>(uint32_t(start));
  } else {
    if (!VirtualReadable(mem, uint32_t(start), bytes)) return Reject(spec, "range not in a readable heap", start, bytes);
    host = mem->TranslateVirtual<const uint8_t*>(uint32_t(start));
  }
  int type;
  if (spec.type_const >= 0) {
    type = spec.type_const;
  } else {
    uint64_t t = Eval(*spec.type_expr, env, ok);
    if (!ok) return Reject(spec, "type unreadable", ptr);
    type = int((t >> spec.type_bit) & 1);
    if (spec.type_invert) type ^= 1;
  }
  uint64_t hash = XXH3_64bits(host, bytes);  // over the guest-endian bytes, as LoadShader does
  auto shader_type = type ? xenos::ShaderType::kPixel : xenos::ShaderType::kVertex;
  if (XdrIntake().Push(shader_type, hash, host, bytes)) {
    uint64_t n = ++g_captured_total;
    ++spec.captured;
    if (n <= 50 || n % 500 == 0) {
      XELOGI("XDR: hook: {} {:016X} {} captured (#{})", type ? "ps" : "vs", hash, dwords, n);
    }
  } else {
    ++spec.seen_again;
  }
}

std::vector<std::unique_ptr<Spec>>& Specs() {
  static std::vector<std::unique_ptr<Spec>> specs;
  return specs;
}

}  // namespace

void Install() {
  static bool installed = false;
  if (installed || cvars::xdr_shader_hook.empty()) {
    return;
  }
  installed = true;
  const std::string& all = cvars::xdr_shader_hook;
  size_t p = 0;
  while (p <= all.size()) {
    size_t e = all.find(';', p);
    if (e == std::string::npos) e = all.size();
    std::string item = Trim(all.substr(p, e - p));
    p = e + 1;
    if (item.empty()) continue;
    auto spec = std::make_unique<Spec>();
    std::string err;
    if (!ParseSpec(item, *spec, err)) {
      XELOGE("XDR: hook: bad spec '{}': {}", item, err);
      continue;
    }
    Spec* raw = spec.get();
    Specs().push_back(std::move(spec));
    cpu::xdr_trace::RegisterHook(raw->address, [raw](void* ctx, uint32_t) { Run(*raw, ctx); });
    XELOGI("XDR: hook: armed on {:08X} ({})", raw->address, raw->text);
  }
}

}  // namespace xdr_shader_hook
}  // namespace gpu
}  // namespace xe
