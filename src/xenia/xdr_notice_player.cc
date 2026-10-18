/**
 * XeniaDestiny (PT2-A follow-up): see xdr_notice_player.h. The chain of addresses is the one destiny_re's tools/player_pos.py
 * reads (locate(): controller -> handle -> player record -> object -> datum -> position, all big-endian guest words) and
 * tools/xops/teleport.py writes (node+0x90 and node+0xB0, the NODE_POSITION_RANGE guard of tools/symbols.d/teleport.json).
 * Guest memory is read and written with the same rules as xdr_pine's safe write (Resolve / TriggerCallbacks).
 */
#include "xenia/xdr_notice_player.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/byte_order.h"
#include "xenia/base/mutex.h"
#include "xenia/emulator.h"
#include "xenia/memory.h"
#include "xenia/xdr_xcall.h"

namespace xe {
namespace xdr_notice {
namespace {

// The 360 build (1.00, build 41375): tools/symbols_41375.json (VERIFIED rows LOCAL_PLAYERS_PTR, PLAYERS_PTR, OBJECTS, DATUMS; the
// local handle offset is +0xD8 on 360, PS3 +0xE4). The record layout (0x27B0 per player, object at +0x644), the datum's +0x1C object
// link and the datum array's +8 base / +0xC stride are the same words as destiny_re/tools/player_pos.py.
constexpr uint32_t kLocalPlayersPtr = 0x835B9F40;  // *(ptr) + 0xD8 + 4 * controller: the local player handle
constexpr uint32_t kLocalPlayerHandle = 0xD8;
constexpr uint32_t kMaxControllers = 4;
constexpr uint32_t kPlayersPtr = 0x835B9E78;       // *(*(ptr) + 4) + (handle & 0xFFFF) * 0x27B0: the player record
constexpr uint32_t kPlayerSize = 0x27B0;
constexpr uint32_t kPlayerObject = 0x644;          // the object handle (0xFFFFFFFF: not spawned)
constexpr uint32_t kObjects = 0x83346A10;          // +8 base, +0xC stride, +0x24 mask
constexpr uint32_t kObjDatum = 0x1C;
constexpr uint32_t kDatumsBase = 0x83346718;       // DATUMS 0x83346710 + 8: datum = base + (handle & 0x1FFF) * stride
constexpr uint32_t kDatumsStride = 0x8334671C;     // DATUMS + 0xC
constexpr uint32_t kPos = 0xB0;                    // x, y, z real32 (the position)
constexpr uint32_t kPosCopy = 0x90;                // the copy the physics reads back (both written together)
constexpr uint32_t kNodeRangeStart = 0x43C00000;   // NODE_POSITION_RANGE (tools/symbols.d/teleport.json): the heap block the nodes live in
constexpr uint32_t kNodeRangeSize = 0x100000;
constexpr uint32_t kMinAddr = 0x10000;
constexpr uint32_t kSafeTimeoutMs = 2000;
constexpr double kHoldTolM = 3.0;                  // xy distance that counts as held (xops/teleport.py HOLD_TOL)
constexpr double kMinVerifyM = 6.0;                // jumps shorter than this are not checked (MIN_VERIFY)
constexpr int kTries = 3;
constexpr int kSettleMs = 350;                     // SETTLE

std::atomic<Emulator*> g_emulator{nullptr};

// XeniaDestiny (PT5-E): the last position a safe-point read saw (Where, Teleport), for the overlay's marker distances. The overlay
// must not read guest memory through Resolve every frame: QueryProtect takes the emulator's global critical region on the UI thread.
std::mutex g_last_mu;
Vec3 g_last_pos;
std::chrono::steady_clock::time_point g_last_at;
bool g_have_last = false;
constexpr double kLastPosMaxAgeS = 3.0;

void RememberPos(const Vec3& v) {
  std::lock_guard<std::mutex> lock(g_last_mu);
  g_last_pos = v;
  g_last_at = std::chrono::steady_clock::now();
  g_have_last = true;
}

// The same rules as xdr_pine's Resolve: a guest range that is readable (writable for a write), in one heap; a physical heap write
// returns the physical alias and the heap, whose watch callbacks are then triggered.
uint8_t* Resolve(Memory* memory, uint32_t addr, uint32_t n, bool write, PhysicalHeap** physical_heap, const char** why) {
  *physical_heap = nullptr;
  if (addr < kMinAddr || uint64_t(addr) + n > 0x100000000ull) {
    *why = "address below 0x10000 or past 4 GB";
    return nullptr;
  }
  uint32_t last = addr + n - 1;
  BaseHeap* heap = memory->LookupHeap(addr);
  if (!heap || heap != memory->LookupHeap(last)) {
    *why = "no guest heap (or the access crosses heaps)";
    return nullptr;
  }
  uint32_t protect_first = 0, protect_last = 0;
  if (!heap->QueryProtect(addr, &protect_first) || !heap->QueryProtect(last, &protect_last)) {
    *why = "page query failed";
    return nullptr;
  }
  uint32_t need = write ? kMemoryProtectWrite : kMemoryProtectRead;
  if (!(protect_first & need) || !(protect_last & need)) {
    *why = write ? "page not writable" : "page not readable";
    return nullptr;
  }
  if (write) {
    switch (heap->heap_type()) {
      case HeapType::kHostPhysical:
        *why = "write into the host physical heap refused";
        return nullptr;
      case HeapType::kGuestPhysical: {
        auto ph = static_cast<PhysicalHeap*>(heap);
        uint32_t pa = ph->GetPhysicalAddress(addr);
        if (pa == UINT32_MAX) {
          *why = "no physical address";
          return nullptr;
        }
        *physical_heap = ph;
        return memory->TranslatePhysical<uint8_t*>(pa);
      }
      default:
        break;
    }
  }
  return memory->TranslateVirtual<uint8_t*>(addr);
}

// Game thread only (inside SubmitWork). Every access is checked.
struct Mem {
  Memory* memory;
  std::string why;
  bool U32(uint32_t addr, uint32_t* out) {
    PhysicalHeap* ph = nullptr;
    const char* w = "";
    const uint8_t* p = Resolve(memory, addr, 4, false, &ph, &w);
    if (!p) {
      why = fmt::format("read {:08X}: {}", addr, w);
      return false;
    }
    *out = xe::load_and_swap<uint32_t>(p);
    return true;
  }
  bool F32(uint32_t addr, float* out) {
    uint32_t v = 0;
    if (!U32(addr, &v)) return false;
    std::memcpy(out, &v, 4);
    return true;
  }
  bool Vec(uint32_t addr, Vec3* out) {
    float f[3];
    for (int i = 0; i < 3; ++i) {
      if (!F32(addr + 4 * i, &f[i])) return false;
    }
    out->x = f[0];
    out->y = f[1];
    out->z = f[2];
    return true;
  }
  // one write of 12 bytes (x, y, z as big-endian real32) at addr
  bool WriteVec(uint32_t addr, const Vec3& v) {
    float f[3] = {float(v.x), float(v.y), float(v.z)};
    PhysicalHeap* ph = nullptr;
    const char* w = "";
    uint8_t* p = Resolve(memory, addr, 12, true, &ph, &w);
    if (!p) {
      why = fmt::format("write {:08X}: {}", addr, w);
      return false;
    }
    for (int i = 0; i < 3; ++i) {
      uint32_t bits;
      std::memcpy(&bits, &f[i], 4);
      xe::store_and_swap<uint32_t>(p + 4 * i, bits);
    }
    if (ph) {
      ph->TriggerCallbacks(xe::global_critical_region::AcquireDirect(), addr, 12, true, true);
    }
    return true;
  }
};

struct Chain {
  uint32_t datum = 0;
  uint32_t controller = 0;
  Vec3 pos, copy;
};

// -> true with `c` filled; false with `m.why` set.
bool ReadChain(Mem& m, Chain* c) {
  uint32_t table = 0;
  if (!m.U32(kLocalPlayersPtr, &table) || table == 0) {
    m.why = "no local player table (not in a game world yet)";
    return false;
  }
  uint32_t handle = 0xFFFFFFFF;
  for (uint32_t n = 0; n < kMaxControllers; ++n) {
    uint32_t h = 0;
    if (!m.U32(table + kLocalPlayerHandle + 4 * n, &h)) return false;
    if (h != 0xFFFFFFFF) {
      handle = h;
      c->controller = n;
      break;
    }
  }
  if (handle == 0xFFFFFFFF) {
    m.why = "no local player";
    return false;
  }
  uint32_t players_base = 0, players = 0;
  if (!m.U32(kPlayersPtr, &players_base) || !m.U32(players_base + 4, &players)) return false;
  uint32_t rec = players + (handle & 0xFFFF) * kPlayerSize;
  uint32_t obj_h = 0;
  if (!m.U32(rec + kPlayerObject, &obj_h)) return false;
  if (obj_h == 0xFFFFFFFF) {
    m.why = "the player has no object (not spawned)";
    return false;
  }
  uint32_t base = 0, stride = 0, mask = 0;
  if (!m.U32(kObjects + 8, &base) || !m.U32(kObjects + 0xC, &stride) || !m.U32(kObjects + 0x24, &mask)) return false;
  uint32_t orec = base + (obj_h & 0x1FFF) * stride;
  uint32_t tail = 0;
  if (!m.U32(orec + 8, &tail)) return false;
  uint32_t obj = orec - (tail & mask);
  uint32_t datum_h = 0;
  if (!m.U32(obj + kObjDatum, &datum_h)) return false;
  if (datum_h == 0xFFFFFFFF) {
    m.why = "the object has no datum";
    return false;
  }
  uint32_t db = 0, ds = 0;
  if (!m.U32(kDatumsBase, &db) || !m.U32(kDatumsStride, &ds)) return false;
  c->datum = db + (datum_h & 0x1FFF) * ds;
  if (!m.Vec(c->datum + kPos, &c->pos) || !m.Vec(c->datum + kPosCopy, &c->copy)) return false;
  return true;
}

double Dist3(const Vec3& a, const Vec3& b) {
  return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
}
double Dist2(const Vec3& a, const Vec3& b) { return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y)); }

// XeniaDestiny (PT5-F, 2026-10-15): the camera cross-check of the chain. The camera global G = *(0x835BA060) holds the eye at G+0x0C
// and the forward vector at G+0x44; on foot the eye is the feet + (0, 0, 1.65) (research/playtest/pt5_e1a/CAMERA.md). The same rule as
// tools/xops/teleport.py classify(): agree (within 3 m), third_person (a camera behind the player: the feet ahead of the eye along its
// forward, lateral <= 1.5 m), else stale. A stale chain is never answered (where) nor written (teleport). Read at the safe point, with
// the chain's own words. Runs on the game thread only.
constexpr uint32_t kEyeGlobal = 0x835BA060u;
constexpr uint32_t kEyeOff = 0x0C, kFwdOff = 0x44;
constexpr double kAgreeM = 3.0;
constexpr double kEyeDropM = 1.65;

struct Eye {
  bool ok = false;
  Vec3 eye, fwd;
};

// -> the eye and forward of the camera global; ok = false when G is not a camera (or does not read).
bool ReadEye(Mem& m, Eye* e) {
  uint32_t g = 0;
  if (!m.U32(kEyeGlobal, &g) || g < kMinAddr) return false;
  Vec3 eye, fwd;
  if (!m.Vec(g + kEyeOff, &eye) || !m.Vec(g + kFwdOff, &fwd)) return false;
  const double n = std::sqrt(fwd.x * fwd.x + fwd.y * fwd.y + fwd.z * fwd.z);
  if (!std::isfinite(eye.x) || !std::isfinite(eye.y) || !std::isfinite(eye.z) || !(n > 0.5 && n < 1.5)) return false;
  e->eye = eye;
  e->fwd = fwd;
  e->ok = true;
  return true;
}

// "agree" | "third_person" | "stale" | "unchecked" (no camera). `detail` gets the numbers of a stale verdict.
const char* CheckChain(const Vec3& pos, const Eye& e, std::string* detail) {
  if (!e.ok) return "unchecked";
  const double fx = e.eye.x, fy = e.eye.y, fz = e.eye.z - kEyeDropM;
  const double vx = pos.x - fx, vy = pos.y - fy, vz = pos.z - fz;
  const double dxy = std::sqrt(vx * vx + vy * vy);
  if (dxy <= kAgreeM && std::fabs(vz) <= kAgreeM) return "agree";
  const double fh = std::sqrt(e.fwd.x * e.fwd.x + e.fwd.y * e.fwd.y);
  if (fh > 1e-3) {
    const double ux = e.fwd.x / fh, uy = e.fwd.y / fh;
    const double along = vx * ux + vy * uy;
    const double lateral = std::sqrt((vx - along * ux) * (vx - along * ux) + (vy - along * uy) * (vy - along * uy));
    if (along >= 0.5 && along <= 8.0 && lateral <= 1.5 && std::fabs(vz) <= kAgreeM) return "third_person";
  }
  if (detail) {
    *detail = fmt::format("the chain reads ({:.2f},{:.2f},{:.2f}) but the camera's feet are ({:.2f},{:.2f},{:.2f}) ({:.2f} m in xy, dz {:.2f})",
                          pos.x, pos.y, pos.z, fx, fy, fz, dxy, vz);
  }
  return "stale";
}

// Runs `work` at the safe point and waits for it. -> the rc (0 = ran). A timeout / no safe point is an error.
uint32_t AtSafePoint(std::function<void()> work, uint32_t* wait_ms) {
  xdr_xcall::CallResult rs;
  xdr_xcall::SubmitWork(std::move(work), kSafeTimeoutMs, &rs);
  if (wait_ms) *wait_ms = rs.wait_ms;
  return rs.rc;
}

// XeniaDestiny (PT5-E1b): writes n bytes of `buf` at addr through Resolve (one range, every byte checked). Game thread only.
bool WriteBytes(Memory* memory, uint32_t addr, const uint8_t* buf, uint32_t n, std::string* why) {
  PhysicalHeap* ph = nullptr;
  const char* w = "";
  uint8_t* p = Resolve(memory, addr, n, true, &ph, &w);
  if (!p) {
    *why = fmt::format("write {:08X}+{}: {}", addr, n, w);
    return false;
  }
  std::memcpy(p, buf, n);
  if (ph) ph->TriggerCallbacks(xe::global_critical_region::AcquireDirect(), addr, n, true, true);
  return true;
}

void PutU32BE(uint8_t* p, uint32_t v) {
  p[0] = uint8_t(v >> 24);
  p[1] = uint8_t(v >> 16);
  p[2] = uint8_t(v >> 8);
  p[3] = uint8_t(v);
}

std::string RcText(uint32_t rc) {
  switch (rc) {
    case xdr_xcall::kRcNoSafePoint: return "no safe point (the PINE channel is not on: run with --pine xenia)";
    case xdr_xcall::kRcDisabled: return "xcall is off (--pine xenia not on)";
    case xdr_xcall::kRcTimeout: return "the game thread did not reach a safe point in time";
    default: return fmt::format("safe point rc {}", rc);
  }
}

}  // namespace

void SetEmulator(Emulator* emulator) { g_emulator.store(emulator); }
Emulator* CurrentEmulator() { return g_emulator.load(); }  // XeniaDestiny (SA2)

bool PlayerPositionNow(Vec3* out) {
  std::lock_guard<std::mutex> lock(g_last_mu);
  if (!g_have_last) return false;
  if (std::chrono::duration<double>(std::chrono::steady_clock::now() - g_last_at).count() > kLastPosMaxAgeS) return false;
  *out = g_last_pos;
  return true;
}

namespace {
constexpr uint32_t kCamGlobal = 0x835BA060u;  // the camera global (CAMERA.md)
constexpr uint32_t kCamEye = 0x0C, kCamFwd = 0x44, kCamUp = 0x50, kCamHfov = 0x2E0, kCamSize = 0x2E4;
struct CamCache {
  uint32_t g = 0;
  bool valid = false;
  std::chrono::steady_clock::time_point checked_at{};
};
CamCache g_cam;

float LoadF32(const uint8_t* p) {
  uint32_t bits = xe::load_and_swap<uint32_t>(p);
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}

bool Vec3Ok(const double v[3], double lo, double hi) {
  for (int k = 0; k < 3; ++k) {
    if (!std::isfinite(v[k])) return false;
  }
  const double len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
  return len >= lo && len <= hi;
}
}  // namespace

bool ReadCameraState(CameraState* out) {
  out->ok = false;
  Emulator* emu = g_emulator.load();
  if (!emu || !emu->memory()) return false;
  Memory* memory = emu->memory();
  const uint8_t* slot = memory->TranslateVirtual<const uint8_t*>(kCamGlobal);
  if (!slot) return false;
  const uint32_t g = xe::load_and_swap<uint32_t>(slot);
  if (g < kMinAddr) return false;
  const auto now = std::chrono::steady_clock::now();
  // the checked path: when G changes, and at most once a second otherwise (a failed check is retried after a second)
  if (g != g_cam.g || now - g_cam.checked_at >= std::chrono::seconds(1)) {
    PhysicalHeap* ph = nullptr;
    const char* why = "";
    g_cam.valid = Resolve(memory, g, kCamSize, false, &ph, &why) != nullptr;
    g_cam.g = g;
    g_cam.checked_at = now;
  }
  if (!g_cam.valid) return false;
  const uint8_t* base = memory->TranslateVirtual<const uint8_t*>(g);
  if (!base) return false;
  double eye[3], fwd[3], up[3];
  for (int k = 0; k < 3; ++k) {
    eye[k] = LoadF32(base + kCamEye + 4 * k);
    fwd[k] = LoadF32(base + kCamFwd + 4 * k);
    up[k] = LoadF32(base + kCamUp + 4 * k);
  }
  const double hfov = LoadF32(base + kCamHfov);
  // reject anything that is not a camera: finite vectors of about unit length, a field of view between 5 and 140 degrees
  if (!Vec3Ok(eye, 0.0, 1e6) || !Vec3Ok(fwd, 0.5, 1.5) || !Vec3Ok(up, 0.5, 1.5)) return false;
  if (!std::isfinite(hfov) || hfov < 0.09 || hfov > 2.45) return false;
  const double dot = fwd[0] * up[0] + fwd[1] * up[1] + fwd[2] * up[2];
  if (std::fabs(dot) > 0.25) return false;
  for (int k = 0; k < 3; ++k) {
    out->eye[k] = eye[k];
    out->fwd[k] = fwd[k];
    out->up[k] = up[k];
  }
  out->hfov = hfov;
  out->ok = true;
  return true;
}

GhostResult SetGhostBoxes(const std::vector<std::array<double, 6>>& boxes, uint32_t addr) {
  GhostResult out;
  if (boxes.size() > kGhostLightMaxBoxes) {
    out.why = fmt::format("{} boxes: the table holds {}", boxes.size(), kGhostLightMaxBoxes);
    return out;
  }
  for (const auto& bx : boxes) {
    for (double v : bx) {
      if (!std::isfinite(v)) {
        out.why = "a box has a value that is not finite";
        return out;
      }
    }
    if (!(bx[0] < bx[3] && bx[1] < bx[4] && bx[2] < bx[5])) {
      out.why = "a box is not min < max on every axis";
      return out;
    }
  }
  const uint64_t bytes = 4 + 24ull * boxes.size();
  if (addr < kGhostLightTab || uint64_t(addr) + bytes > kGhostLightEnd) {
    out.why = fmt::format("address 0x{:08X} (+{} bytes) is outside the table 0x{:08X}..0x{:08X}", addr, bytes, kGhostLightTab,
                          kGhostLightEnd);
    return out;
  }
  Emulator* emu = g_emulator.load();
  if (!emu || !emu->memory()) {
    out.why = "no emulator";
    return out;
  }
  Memory* memory = emu->memory();
  auto ok = std::make_shared<bool>(false);
  auto why = std::make_shared<std::string>();
  auto verified = std::make_shared<bool>(false);
  auto count_back = std::make_shared<uint32_t>(0);
  std::vector<std::array<double, 6>> copy = boxes;
  uint32_t rc = AtSafePoint([memory, ok, why, verified, count_back, copy, addr]() {
    std::string err;
    uint8_t zero[4] = {0, 0, 0, 0};
    // count 0 first (no box is on while the rest is written), then the boxes, then the count
    if (!WriteBytes(memory, addr, zero, 4, &err)) {
      *why = err;
      return;
    }
    std::vector<uint8_t> body(24 * copy.size());
    for (size_t i = 0; i < copy.size(); ++i) {
      for (int k = 0; k < 6; ++k) {
        float f = float(copy[i][k]);
        uint32_t bits;
        std::memcpy(&bits, &f, 4);
        PutU32BE(&body[24 * i + 4 * k], bits);
      }
    }
    if (!body.empty() && !WriteBytes(memory, addr + 4, body.data(), uint32_t(body.size()), &err)) {
      *why = err;
      return;
    }
    uint8_t cnt[4];
    PutU32BE(cnt, uint32_t(copy.size()));
    if (!WriteBytes(memory, addr, cnt, 4, &err)) {
      *why = err;
      return;
    }
    // read back: the count, and the first box's first word
    PhysicalHeap* ph = nullptr;
    const char* w = "";
    const uint8_t* p = Resolve(memory, addr, 4 + (copy.empty() ? 0 : 24), false, &ph, &w);
    if (!p) {
      *why = std::string("read back: ") + w;
      return;
    }
    *count_back = xe::load_and_swap<uint32_t>(p);
    bool same = *count_back == copy.size();
    if (same && !copy.empty()) {
      float f = float(copy[0][0]);
      uint32_t bits;
      std::memcpy(&bits, &f, 4);
      same = xe::load_and_swap<uint32_t>(p + 4) == bits;
    }
    *verified = same;
    *ok = true;
  }, nullptr);
  if (rc != xdr_xcall::kRcOk) {
    out.why = RcText(rc);
    return out;
  }
  if (!*ok) {
    out.why = *why;
    return out;
  }
  out.ok = true;
  out.count = uint32_t(copy.size());
  out.verified = *verified;
  return out;
}

WhereResult Where() {
  WhereResult out;
  Emulator* emu = g_emulator.load();
  if (!emu || !emu->memory()) {
    out.why = "no emulator";
    return out;
  }
  auto result = std::make_shared<Chain>();
  auto ok = std::make_shared<bool>(false);
  auto why = std::make_shared<std::string>();
  auto check = std::make_shared<std::string>();
  auto detail = std::make_shared<std::string>();
  Memory* memory = emu->memory();
  uint32_t rc = AtSafePoint([memory, result, ok, why, check, detail]() {
    Mem m{memory, {}};
    *ok = ReadChain(m, result.get());
    *why = m.why;
    if (!*ok) return;
    Eye e;
    ReadEye(m, &e);
    *check = CheckChain(result->pos, e, detail.get());
  }, nullptr);
  if (rc != xdr_xcall::kRcOk) {
    out.why = RcText(rc);
    return out;
  }
  if (!*ok) {
    out.why = *why;
    return out;
  }
  if (*check == "stale") {
    out.why = "stale: " + *detail + " (PT5-F: not answered)";
    out.check = "stale";
    return out;
  }
  out.ok = true;
  out.check = *check;
  out.pos = {result->pos.x, result->pos.y, result->pos.z};
  RememberPos(out.pos);
  out.datum = result->datum;
  out.controller = int(result->controller);
  return out;
}

TeleportResult Teleport(const Vec3& target, double max_m) {
  TeleportResult out;
  if (!std::isfinite(target.x) || !std::isfinite(target.y) || !std::isfinite(target.z)) {
    out.why = "target is not finite";
    return out;
  }
  Emulator* emu = g_emulator.load();
  if (!emu || !emu->memory()) {
    out.why = "no emulator";
    return out;
  }
  Memory* memory = emu->memory();
  for (int attempt = 1; attempt <= kTries; ++attempt) {
    out.tries = attempt;
    // 1. read, guard, write both copies at one safe point
    auto chain = std::make_shared<Chain>();
    auto ok = std::make_shared<bool>(false);
    auto why = std::make_shared<std::string>();
    auto guard_why = std::make_shared<std::string>();
    auto wrote = std::make_shared<bool>(false);
    Vec3 t = target;
    double limit = max_m;
    uint32_t rc = AtSafePoint([memory, chain, ok, why, guard_why, wrote, t, limit]() {
      Mem m{memory, {}};
      *ok = ReadChain(m, chain.get());
      *why = m.why;
      if (!*ok) return;
      Eye e;
      ReadEye(m, &e);
      std::string detail;
      if (std::string(CheckChain(chain->pos, e, &detail)) == "stale") {
        *guard_why = detail + "; nothing written (PT5-F)";
        return;
      }
      if (chain->datum < kNodeRangeStart || uint64_t(chain->datum) + 0x100 > uint64_t(kNodeRangeStart) + kNodeRangeSize) {
        *guard_why = fmt::format("the player node 0x{:08X} is outside NODE_POSITION_RANGE (0x{:08X}+0x{:X})", chain->datum,
                                 kNodeRangeStart, kNodeRangeSize);
        return;
      }
      if (Dist3(chain->pos, chain->copy) > 0.05) {
        *guard_why = "the node's position copies differ (layout changed or a move is in progress): nothing written";
        return;
      }
      if (Dist3(chain->pos, t) > limit) {
        *guard_why = fmt::format("the target is {:.0f} m away (limit {:.0f} m)", Dist3(chain->pos, t), limit);
        return;
      }
      *wrote = m.WriteVec(chain->datum + kPosCopy, t) && m.WriteVec(chain->datum + kPos, t);
      if (!*wrote) *guard_why = m.why;
    }, nullptr);
    if (rc != xdr_xcall::kRcOk) {
      out.rc = rc;
      out.why = RcText(rc);
      return out;
    }
    out.rc = rc;
    if (!*ok) {
      out.why = *why;
      return out;
    }
    if (!guard_why->empty()) {
      out.why = *guard_why;
      return out;
    }
    if (attempt == 1) {
      out.before = {chain->pos.x, chain->pos.y, chain->pos.z};
      out.distance = Dist3(out.before, target);
    }
    if (out.distance < kMinVerifyM) {
      out.ok = true;
      break;
    }
    // 2. the position must hold (the physics puts a snapped-back body where it was)
    std::this_thread::sleep_for(std::chrono::milliseconds(kSettleMs));
    WhereResult now = Where();
    if (!now.ok) {
      out.why = "read after the write failed: " + now.why;
      return out;
    }
    if (Dist2(now.pos, target) <= kHoldTolM) {
      out.ok = true;
      out.after = now.pos;
      return out;
    }
    out.why = fmt::format("the position did not hold after write %d (now %.1f %.1f %.1f)", attempt, now.pos.x, now.pos.y, now.pos.z);
    out.after = now.pos;
  }
  if (!out.ok) {
    out.why = out.why.empty() ? "the position did not hold" : out.why;
    return out;
  }
  WhereResult fin = Where();
  if (fin.ok) out.after = fin.pos;
  return out;
}

}  // namespace xdr_notice
}  // namespace xe
