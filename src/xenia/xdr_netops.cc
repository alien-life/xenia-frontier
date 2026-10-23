/**
 * XeniaDestiny (NETOPS-1): see xdr_netops.h. Every guest access is checked (one heap, readable pages; the same rule as
 * xdr_fireteam's ReadU32) and runs on the game thread at the xcall safe point. The layouts are the ones the agent tooling
 * verified live (tools/xops/units.py, kill.py; destiny_re/tools/sensor_dump.py; FINDINGS X305 / X390; NOTES_W3):
 *
 *   object handle h -> record = OBJECTS.base + (h & 0x1FFF) * stride, object = record - (u32(record + 8) & mask)
 *   vitality component: an object of type 0x80AABF2C whose node handle (+0x1C) is the unit's (or the player's) node
 *   tag handle -> body: the tag table at *TABLE_PTR (sensor_dump.Reader.resolve)
 *   health / shield: the definition's vitality rows and instances, fraction slots at o + 0x290 + rel + 0x10 + 4 k
 *   squads: the sensor registry's type-1 slots; each slot's replication record (+0x104) carries the wire key (bundle, type, index)
 */
#include "xenia/xdr_netops.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/byte_order.h"
#include "xenia/base/logging.h"
#include "xenia/cpu/processor.h"
#include "xenia/emulator.h"
#include "xenia/memory.h"
#include "xenia/xdr_notice.h"
#include "xenia/xdr_notice_player.h"
#include "xenia/xdr_xcall.h"

namespace xe {
namespace xdr_notice {
namespace {

// ---- 360 build 41375 addresses (tools/symbols_41375.json, tools/symbols.d/kill.json) ---------------------------------------------
constexpr uint32_t kLocalPlayersPtr = 0x835B9F40u;  // LOCAL_PLAYERS_PTR: *(ptr) + 0xD8 + 4 * controller = the local player handle
constexpr uint32_t kPlayersPtr = 0x835B9E78u;       // PLAYERS_PTR: *(*(ptr) + 4) + (handle & 0xFFFF) * 0x27B0 = the player record
constexpr uint32_t kPlayerSize = 0x27B0u, kPlayerObject = 0x644u, kLocalHandleOff = 0xD8u;
constexpr uint32_t kObjects = 0x83346A10u;          // OBJECTS: +8 base, +0xC stride, +0x10 capacity, +0x24 mask
constexpr uint32_t kTablePtr = 0x8347C860u;         // TABLE_PTR: the tag table holder
constexpr uint32_t kHealthTypePtr = 0x833ADED0u;    // HEALTH_TYPE_PTR: **ptr = the death-vitality entry type (0x80802375)
constexpr uint32_t kPools = 0x833F5680u;            // POOLS
constexpr uint32_t kRegistryHandle = 0x833469B0u;   // REGISTRY_HANDLE: u16 pool handle of the sensor registry
constexpr uint32_t kActorsBase = 0x83348008u, kActorsStride = 0x8334800Cu;
constexpr uint32_t kNodesBase = 0x83346718u, kNodesStride = 0x8334671Cu;
constexpr uint32_t kSimPlayers = 0x833462A0u;       // SIMPLAYERS: +8 base, +0xC stride
constexpr uint32_t kNullSourcePtr = 0x83353248u;    // NULL_SOURCE_PTR (INFERRED; the block is checked before use)
constexpr uint32_t kFnObjectCtx = 0x824D4AD0u;      // FN_OBJECT_CTX (VERIFIED): r3 = out ctx, r4 = vitality component
constexpr uint32_t kFnObjectKill = 0x8273BF20u;     // FN_OBJECT_KILL (VERIFIED): r3 = ctx, r4 = damage source (0x30 bytes)
constexpr uint32_t kFnLocalSimPlayer = 0x82418858u; // FN_LOCAL_SIMPLAYER (VERIFIED): r3 = out u32

constexpr uint32_t kVitalityType = 0x80AABF2Cu;
constexpr uint32_t kObjDeadFlags = 0x2A0u, kObjFractionRel = 0x290u, kObjScale = 0x2B0u, kObjMaxBit1 = 0x9Cu, kObjMaxBit2 = 0x24u;
constexpr uint32_t kObjSize = 0x2C0u;
// sensor registry (sensor_dump.py; same members on 360, symbols_41375 REGISTRY_HANDLE evidence)
constexpr uint32_t kRSlots = 0x510u, kRSlotSize = 0x1Cu, kRTypeIndex = 0x15510u, kRTypeTable = 0x16D10u, kMaxSlots = 3072;
constexpr uint32_t kSRecord = 0x104u, kSqActorCount = 0x1D8u, kSqActors = 0x1E0u, kSqSense = 0x108u;
constexpr uint32_t kActorNode = 0x2Cu, kActorObject = 0x30u;

constexpr uint32_t kSafeTimeoutMs = 2000;
constexpr size_t kMaxWatches = 8, kMaxUnitsPerWatch = 32, kMaxThresholds = 8;
constexpr int kLogCap = 200;
constexpr uint32_t kScratchTail = 0x200;  // the last 0x200 bytes of the xcall scratch area (xguest allocates from its start)

std::atomic<int> g_log{0};
void Log(const std::string& s) {
  if (g_log.fetch_add(1) < kLogCap) XELOGI("XDR: netops {}", s);
}

double NowS() {
  static const auto t0 = std::chrono::steady_clock::now();
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

std::string Esc(const std::string& s) {
  std::string out;
  for (char c : s) out.push_back(c == '"' || c == '\\' ? '\'' : (c == '\n' || c == '\r' ? ' ' : c));
  return out;
}

// ---- checked guest reads (game thread) ---------------------------------------------------------------------------------------------
struct G {
  Memory* mem;
  bool Readable(uint32_t addr, uint32_t n) {
    if (addr < 0x10000 || n == 0 || uint64_t(addr) + n > 0x100000000ull) return false;
    BaseHeap* heap = mem->LookupHeap(addr);
    if (!heap || heap != mem->LookupHeap(addr + n - 1)) return false;
    for (uint64_t page = addr & ~0xFFFull; page <= uint64_t(addr + n - 1); page += 0x1000) {
      uint32_t p = 0;
      const uint32_t a = page < addr ? addr : uint32_t(page);
      if (!heap->QueryProtect(a, &p) || !(p & kMemoryProtectRead)) return false;
    }
    return true;
  }
  const uint8_t* P(uint32_t addr) { return mem->TranslateVirtual<const uint8_t*>(addr); }
  bool U32(uint32_t a, uint32_t* v) {
    if (!Readable(a, 4)) return false;
    *v = xe::load_and_swap<uint32_t>(P(a));
    return true;
  }
  bool S32(uint32_t a, int32_t* v) {
    uint32_t u = 0;
    if (!U32(a, &u)) return false;
    *v = int32_t(u);
    return true;
  }
  bool U16(uint32_t a, uint16_t* v) {
    if (!Readable(a, 2)) return false;
    *v = xe::load_and_swap<uint16_t>(P(a));
    return true;
  }
  bool U8(uint32_t a, uint8_t* v) {
    if (!Readable(a, 1)) return false;
    *v = *P(a);
    return true;
  }
  bool F32(uint32_t a, float* f) {
    uint32_t u = 0;
    if (!U32(a, &u)) return false;
    std::memcpy(f, &u, 4);
    return true;
  }
};

// object handle -> object address (0 when it does not resolve to an object whose own handle at +0x14 is h)
uint32_t ResolveObject(G& g, uint32_t h, bool check_own = true) {
  if (h == 0 || h == 0xFFFFFFFFu) return 0;
  uint32_t base = 0, stride = 0, mask = 0, tail = 0;
  if (!g.U32(kObjects + 8, &base) || !g.U32(kObjects + 0xC, &stride) || !g.U32(kObjects + 0x24, &mask)) return 0;
  const uint32_t rec = base + (h & 0x1FFF) * stride;
  if (!g.U32(rec + 8, &tail)) return 0;
  const uint32_t o = rec - (tail & mask);
  if (check_own) {
    uint32_t own = 0;
    if (!g.U32(o + 0x14, &own) || own != h) return 0;
  }
  return o;
}

// tag handle -> body (sensor_dump.Reader.resolve), 0 when unreadable
uint32_t TagBody(G& g, uint32_t h) {
  if (h == 0 || h == 0xFFFFFFFFu) return 0;
  const uint32_t hi = h >> 13;
  const uint32_t index = hi & ((h & 0x80000000u) ? 0x3FFFu : 0x3FFu);
  uint32_t holder = 0, table = 0, data = 0, stride = 0, emask = 0, tail = 0;
  if (!g.U32(kTablePtr, &holder) || !g.U32(holder, &table)) return 0;
  const uint32_t ent = table + index * 0x40;
  if (!g.U32(ent + 0x10, &data) || !g.U32(ent + 0x30, &stride) || !g.U32(ent + 0x34, &emask)) return 0;
  const uint32_t rec = data + (h & 0x1FFF) * stride;
  if (!g.U32(rec + 8, &tail)) return 0;
  return rec - (tail & emask);
}

struct Vit {
  bool ok = false;
  bool dead = false;
  uint8_t flags = 0;
  bool has_health = false, has_shield = false, has_death_row = false;
  double health = 0, health_max = 0, shield = 0, shield_max = 0;  // fractions and maxima
};

// tools/xops/units.py parse_object + death_vitality, read only
Vit ParseVitality(G& g, uint32_t o, uint32_t death_type) {
  Vit v;
  if (!g.Readable(o, kObjSize)) return v;
  uint32_t typ = 0, tag = 0, off = 0, rel = 0;
  g.U32(o + 8, &typ);
  if (typ != kVitalityType) return v;
  g.U8(o + kObjDeadFlags, &v.flags);
  v.dead = (v.flags & 1) != 0;
  g.U32(o, &tag);
  g.U32(o + 4, &off);
  g.U32(o + kObjFractionRel, &rel);
  float scale = 0, mx1 = 0, mx2 = 0;
  g.F32(o + kObjScale, &scale);
  g.F32(o + kObjMaxBit1, &mx1);
  g.F32(o + kObjMaxBit2, &mx2);
  const uint32_t body = TagBody(g, tag);
  if (!body) return v;
  const uint32_t d = body + off;
  int32_t n = 0, ninst = 0;
  uint32_t rrel = 0, irel = 0;
  if (!g.S32(d + 0x110, &n) || n < 0 || n > 16 || !g.U32(d + 0x114, &rrel) || !g.S32(d + 0x1CC, &ninst) || !g.U32(d + 0x1D0, &irel)) {
    return v;
  }
  int death_row = -1;
  struct Row { int kind; double frac, max; };
  std::vector<std::pair<int, Row>> rows;
  for (int i = 0; i < n; ++i) {
    const uint32_t row = d + 0x114 + rrel + 0x10 + uint32_t(i) * 0x8C;
    uint8_t kind_u = 0;
    int32_t j = -1;
    if (!g.U8(row + 0x6C, &kind_u) || !g.S32(row + 0x70, &j)) return v;
    // the death vitality (sub_3DE1C8): a sub-block entry of the health type with bit 0
    if (death_row < 0 && death_type) {
      int32_t nsub = 0;
      uint32_t srel = 0;
      if (g.S32(row + 0x44, &nsub) && g.U32(row + 0x48, &srel)) {
        for (int s = 0; s < std::min(nsub, 16) && death_row < 0; ++s) {
          const uint32_t sub = row + 0x48 + srel + 0x10 + uint32_t(s) * 0x88;
          int32_t nent = 0;
          uint32_t erel = 0;
          if (!g.S32(sub + 0x7C, &nent) || !g.U32(sub + 0x80, &erel)) break;
          for (int k = 0; k < std::min(nent, 32); ++k) {
            const uint32_t slot = sub + 0x80 + erel + 0x10 + 4 * uint32_t(k);
            uint32_t r = 0, t = 0;
            uint8_t b = 0;
            if (!g.U32(slot, &r) || r == 0) continue;
            const uint32_t tgt = slot + r;
            if (g.U32(tgt - 4, &t) && t == death_type && g.U8(tgt, &b) && (b & 1)) {
              death_row = i;
              break;
            }
          }
        }
      }
    }
    if (j < 0 || j >= ninst) continue;
    const uint32_t inst = d + 0x1D0 + irel + 0x10 + uint32_t(j) * 0x3C;
    uint32_t k = 0;
    float base = 0, frac = 0;
    uint8_t fl = 0;
    if (!g.U32(inst, &k) || k > 63 || !g.F32(inst + 4, &base) || !g.U8(inst + 0xC, &fl)) continue;
    if (!g.F32(o + kObjFractionRel + rel + 0x10 + 4 * k, &frac)) continue;
    const double mx = (fl & 2) ? mx1 : ((fl & 4) ? mx2 : double(base) * scale);
    rows.push_back({i, Row{int(int8_t(kind_u)), frac, mx}});
  }
  v.has_death_row = death_row >= 0;
  for (const auto& r : rows) {
    if (r.second.kind == 0 && !v.has_health) {
      v.has_health = true;
      v.health = r.second.frac;
      v.health_max = r.second.max;
    }
  }
  if (!v.has_health && death_row >= 0) {
    for (const auto& r : rows) {
      if (r.first == death_row) {
        v.has_health = true;
        v.health = r.second.frac;
        v.health_max = r.second.max;
      }
    }
  }
  double sv = 0, sm = 0;
  for (const auto& r : rows) {
    if (r.second.kind == 1 || r.second.kind == 2) {
      v.has_shield = true;
      sv += r.second.frac * r.second.max;
      sm += r.second.max;
    }
  }
  if (v.has_shield) {
    v.shield_max = sm;
    v.shield = sm > 0 ? sv / sm : 0;
  }
  v.ok = !rows.empty();
  return v;
}

uint32_t DeathType(G& g) {
  uint32_t p = 0, t = 0;
  if (!g.U32(kHealthTypePtr, &p) || !g.U32(p, &t)) return 0;
  return t;
}

// node handle -> its vitality component (the one with a death row when there are several: the raid Praetorian has two, W8-25).
// One pass over the OBJECTS records for every wanted node. Game thread.
void FindVitality(G& g, const std::set<uint32_t>& nodes, uint32_t death_type, std::map<uint32_t, uint32_t>* out) {
  uint32_t base = 0, stride = 0, cap = 0, mask = 0;
  if (nodes.empty() || !g.U32(kObjects + 8, &base) || !g.U32(kObjects + 0xC, &stride) || !g.U32(kObjects + 0x10, &cap) ||
      !g.U32(kObjects + 0x24, &mask)) {
    return;
  }
  if (stride < 0x18 || stride > 0x40 || cap == 0 || cap > 0x4000 || !g.Readable(base, cap * stride)) return;
  const uint8_t* arr = g.P(base);
  std::map<uint32_t, bool> with_death;
  for (uint32_t i = 0; i < cap; ++i) {
    const uint8_t* rec = arr + size_t(i) * stride;
    if (xe::load_and_swap<uint32_t>(rec) == 0) continue;
    const uint32_t o = (base + i * stride) - (xe::load_and_swap<uint32_t>(rec + 8) & mask);
    if (!g.Readable(o, 0x20)) continue;
    const uint8_t* hdr = g.P(o);
    if (xe::load_and_swap<uint32_t>(hdr + 8) != kVitalityType) continue;
    const uint32_t node = xe::load_and_swap<uint32_t>(hdr + 0x1C);
    if (!nodes.count(node)) continue;
    auto it = with_death.find(node);
    if (it != with_death.end() && it->second) continue;  // already the one with a death row
    Vit v = ParseVitality(g, o, death_type);
    if (!v.ok) continue;
    (*out)[node] = o;
    with_death[node] = v.has_death_row;
  }
}

// the local player's object node handle; 0 + why when there is none
uint32_t LocalPlayerNode(G& g, std::string* why) {
  uint32_t table = 0;
  if (!g.U32(kLocalPlayersPtr, &table) || table == 0) {
    *why = "no local player table (not in a game world)";
    return 0;
  }
  uint32_t handle = 0xFFFFFFFFu;
  for (uint32_t c = 0; c < 4; ++c) {
    uint32_t h = 0;
    if (g.U32(table + kLocalHandleOff + 4 * c, &h) && h != 0xFFFFFFFFu) {
      handle = h;
      break;
    }
  }
  if (handle == 0xFFFFFFFFu) {
    *why = "no local player";
    return 0;
  }
  uint32_t pb = 0, players = 0, obj_h = 0;
  if (!g.U32(kPlayersPtr, &pb) || !g.U32(pb + 4, &players) || !g.U32(players + (handle & 0xFFFF) * kPlayerSize + kPlayerObject, &obj_h)) {
    *why = "player record unreadable";
    return 0;
  }
  if (obj_h == 0xFFFFFFFFu) {
    *why = "the player has no object (dead or not spawned)";
    return 0;
  }
  const uint32_t obj = ResolveObject(g, obj_h, false);
  uint32_t node = 0;
  if (!obj || !g.U32(obj + 0x1C, &node) || node == 0xFFFFFFFFu) {
    *why = "the player's object has no node";
    return 0;
  }
  return node;
}

// a vitality component is still what it was: tag, type, node (re-checked right before a call; X390's stale-object crash)
bool StillVitality(G& g, uint32_t o, uint32_t node, uint32_t* tag) {
  uint32_t t = 0, typ = 0, n = 0;
  if (!g.Readable(o, kObjSize) || !g.U32(o, &t) || t == 0 || t == 0xFFFFFFFFu || !g.U32(o + 8, &typ) || typ != kVitalityType ||
      !g.U32(o + 0x1C, &n) || n != node) {
    return false;
  }
  *tag = t;
  return true;
}

uint32_t NodeFlags(G& g, uint32_t node) {
  uint32_t base = 0, stride = 0, f = 0;
  if (!g.U32(kNodesBase, &base) || !g.U32(kNodesStride, &stride) || stride == 0 || stride > 0x400) return 0;
  if (!g.U32(base + (node & 0x1FFF) * stride + 4, &f)) return 0;
  return f;
}

uint32_t SafeWork(std::function<void()> fn) {
  xdr_xcall::CallResult rs;
  xdr_xcall::SubmitWork(std::move(fn), kSafeTimeoutMs, &rs);
  return rs.rc;
}

std::string RcWhy(uint32_t rc) {
  switch (rc) {
    case xdr_xcall::kRcDisabled: return "no_safe_point (xcall off: --pine xenia)";
    case xdr_xcall::kRcNoSafePoint: return "no_safe_point";
    case xdr_xcall::kRcTimeout: return "busy (no safe point in time)";
    case xdr_xcall::kRcQueueFull: return "busy (safe-point queue full)";
    default: return fmt::format("safe point rc {}", rc);
  }
}

std::string F(double v) { return std::isfinite(v) ? fmt::format("{:.4f}", v) : "null"; }

}  // namespace

// ---- XeniaDestiny (NETOPS-2): vitality rows, definition edits, the vitality-change path, the hit hook --------------------------------
namespace {

// 360 build 41375 (research/netops/NOTES_NETOPS2.md; PS3 names from destiny_re/game/decomp)
constexpr uint32_t kFnVitalityCtx = 0x824482E8u;   // FN_VITALITY_CTX (PS3 sub_3ECBAC): r3 = out 0x10, r4 = ctx, r5 = instance index (row +0x70)
constexpr uint32_t kFnInfoInit = 0x8273F5D0u;      // damage info init (FN_OBJECT_KILL's first step): r3 = info, r4 = 2, r5 = -1, f1..f3 = 1.0
constexpr uint32_t kFnInfoSource = 0x8241C8E0u;    // r3 = result block, r4 = source, r5 = info
constexpr uint32_t kFnNodeRef = 0x8271E140u;       // r3 = out, r4 = node, r5 = -1 -> r3 = pointer (its word goes to info +0x188 - 0x1A0)
constexpr uint32_t kFnInfoScale = 0x82412800u;     // r3 = info -> f1 (multiplies the result block +0x30)
constexpr uint32_t kFnVitalityChanged = 0x824AA728u;  // PS3 sub_3E66D8: f1 = old, f2 = new (absolute), r3 = ctx, r4 = row, r7 = result block
constexpr uint32_t kFnSourceIsLocal = 0x826EC820u; // FN_SOURCE_IS_LOCAL
constexpr uint32_t kFnCommit = 0x827EB6D8u;        // r3 = ctx, r4 = info, r5 = result block, r6 = source is local
constexpr uint32_t kFnResultDone = 0x825334A8u;    // r3 = result block

// the damage-type scale (PS3 sub_3F2BFC): r3 = vitality ROW, r4 = damage info; f1 = row +0x80 unless a filter entry matches
constexpr uint32_t kHitSite = 0x82413D70u, kHitSiteOld = 0x7D8802A6u /* mflr r12 */, kHitResume = 0x82413D74u;
// the hook's code: a zero area at the end of the image's code (0x83325800-0x83330000 is zero in the image); this 0x400 is in no
// patch / poke / research use (grep of XeniaDestiny tools, server, research, patches, content: 2026-10-23). RAID3-M's diagnostic is
// 0x8332B000 / 0x83703800, the Ghost light table 0x83702B00-0x83703000: not touched.
constexpr uint32_t kHitCave = 0x8332D000u, kHitCaveMax = 0x400u;
// the host-allocated guest block (never freed): +0 hit count, +0x10 the watched vitality tags [4], +0x100 filter entries (16 x 0x60),
// +0x1000 the hit ring (64 x 0x40)
constexpr uint32_t kBlkSize = 0x2000u, kBlkTags = 0x10u, kBlkEntries = 0x100u, kEntryStride = 0x60u, kMaxEntries = 16u, kBlkRing = 0x1000u;
constexpr uint32_t kRingN = 64u, kRecSize = 0x40u;
constexpr size_t kMaxHitTags = 4;
constexpr uint32_t kSetArea = 0x800u;   // unit_set's scratch: the last 0x800 .. 0x200 bytes of the xcall scratch (kill_player has the last 0x200)

struct RowInfo {
  uint32_t addr = 0, name = 0;
  int index = 0, kind = -1, inst = -1, nflt = 0;
  uint32_t k = 0;
  uint8_t fl = 0;
  double base = 0, frac = NAN, max = 0;
  float def_scale = 0;
};
struct VitDef {
  bool ok = false;
  uint32_t tag = 0, D = 0, node = 0;
  bool dead = false;
  std::vector<RowInfo> rows;
};

VitDef ReadRows(G& g, uint32_t o) {
  VitDef vd;
  if (!g.Readable(o, kObjSize)) return vd;
  uint32_t typ = 0, tag = 0, off = 0, rel = 0;
  g.U32(o + 8, &typ);
  if (typ != kVitalityType) return vd;
  g.U32(o, &tag);
  g.U32(o + 4, &off);
  g.U32(o + 0x1C, &vd.node);
  g.U32(o + kObjFractionRel, &rel);
  uint8_t flags = 0;
  g.U8(o + kObjDeadFlags, &flags);
  vd.dead = (flags & 1) != 0;
  float scale = 0, mx1 = 0, mx2 = 0;
  g.F32(o + kObjScale, &scale);
  g.F32(o + kObjMaxBit1, &mx1);
  g.F32(o + kObjMaxBit2, &mx2);
  const uint32_t body = TagBody(g, tag);
  if (!body) return vd;
  const uint32_t d = body + off;
  int32_t n = 0, ninst = 0;
  uint32_t rrel = 0, irel = 0;
  if (!g.S32(d + 0x110, &n) || n < 0 || n > 16 || !g.U32(d + 0x114, &rrel) || !g.S32(d + 0x1CC, &ninst) || !g.U32(d + 0x1D0, &irel)) {
    return vd;
  }
  vd.tag = tag;
  vd.D = d;
  for (int i = 0; i < n; ++i) {
    RowInfo r;
    r.addr = d + 0x114 + rrel + 0x10 + uint32_t(i) * 0x8C;
    r.index = i;
    uint8_t kind = 0;
    int32_t j = -1, nf = 0;
    if (!g.Readable(r.addr, 0x8C) || !g.U8(r.addr + 0x6C, &kind) || !g.S32(r.addr + 0x70, &j) || !g.U32(r.addr + 0xC, &r.name) ||
        !g.F32(r.addr + 0x80, &r.def_scale) || !g.S32(r.addr + 0x84, &nf)) {
      return vd;
    }
    r.kind = int(int8_t(kind));
    r.nflt = nf;
    if (j >= 0 && j < ninst) {
      const uint32_t inst = d + 0x1D0 + irel + 0x10 + uint32_t(j) * 0x3C;
      uint32_t k = 0;
      float base = 0, frac = 0;
      if (g.U32(inst, &k) && k <= 63 && g.F32(inst + 4, &base) && g.U8(inst + 0xC, &r.fl)) {
        r.inst = j;
        r.k = k;
        r.base = base;
        if (g.F32(o + kObjFractionRel + rel + 0x10 + 4 * k, &frac)) r.frac = frac;
        r.max = (r.fl & 2) ? mx1 : ((r.fl & 4) ? mx2 : double(base) * scale);
      }
    }
    vd.rows.push_back(r);
  }
  vd.ok = true;
  return vd;
}

// a guest write: the page must be readable; a read-only page is made writable for the write and put back
bool WriteBytes(Memory* mem, uint32_t addr, const void* data, uint32_t n) {
  if (n == 0 || addr < 0x10000 || uint64_t(addr) + n > 0x100000000ull) return false;
  BaseHeap* h = mem->LookupHeap(addr);
  if (!h || h != mem->LookupHeap(addr + n - 1)) return false;
  const uint32_t ps = h->page_size() ? h->page_size() : 0x1000;
  std::vector<std::pair<uint32_t, uint32_t>> restore;
  bool ok = true;
  for (uint64_t a = addr & ~uint64_t(ps - 1); a <= uint64_t(addr + n - 1); a += ps) {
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
  if (ok) std::memcpy(mem->TranslateVirtual<uint8_t*>(addr), data, n);
  for (auto it = restore.rbegin(); it != restore.rend(); ++it) h->Protect(it->first, ps, it->second);
  return ok;
}
bool WU32(Memory* mem, uint32_t addr, uint32_t v) {
  uint8_t b[4];
  xe::store_and_swap<uint32_t>(b, v);
  return WriteBytes(mem, addr, b, 4);
}
bool WF32(Memory* mem, uint32_t addr, float f) {
  uint32_t u = 0;
  std::memcpy(&u, &f, 4);
  return WU32(mem, addr, u);
}
uint32_t FBits(float f) {
  uint32_t u = 0;
  std::memcpy(&u, &f, 4);
  return u;
}

// ---- state (g_set_mu) --------------------------------------------------------------------------------------------------------------------
struct RowEdit {          // a definition row we changed (default scale +0x80, filter count +0x84, filter rel +0x88)
  uint32_t tag = 0, row = 0;
  uint32_t o_def = 0, o_n = 0, o_rel = 0;   // the values before our first change
  uint32_t w_def = 0, w_n = 0, w_rel = 0;   // what we wrote last
};
struct ScaleEdit {        // a component's max-health scale (+0x2B0) we changed
  uint32_t vo = 0, tag = 0, node = 0;
  uint32_t orig = 0, written = 0;
};
std::mutex g_set_mu;
std::map<uint32_t, RowEdit> g_row_edits;      // by row address
std::map<uint32_t, ScaleEdit> g_scale_edits;  // by component address
std::map<uint32_t, uint32_t> g_entry_slot;    // except-type mask -> filter entry slot (in the block)
uint32_t g_blk = 0;                           // the guest block (0 until first needed)
bool g_hook = false;                          // the damage_scale hook is in place
std::atomic<bool> g_hook_on{false};           // its lock-free mirror (the tick's "remove it" check)
uint32_t g_hook_tags[kMaxHitTags] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
uint32_t g_hit_seen = 0;                      // the last hit count read
std::atomic<int> g_set_log{0};

uint32_t Block(Memory* mem) {
  if (!g_blk) {
    g_blk = mem->SystemHeapAlloc(kBlkSize, 0x1000, kSystemHeapVirtual);
    if (g_blk) {
      for (size_t i = 0; i < kMaxHitTags; ++i) WU32(mem, g_blk + kBlkTags + 4 * uint32_t(i), 0xFFFFFFFFu);
      Log(fmt::format("block {:08X}+{:X} (filter entries, hit ring)", g_blk, kBlkSize));
    }
  }
  return g_blk;
}

// the filter entry for "allowed damage types = mask" with scale 1.0 (the matcher 0x8245C730: +0 allowed types, +4 excluded, +8 any-of
// flags, +0x28 none-of flags, bytes +0x48..+0x4B skip each test, +0x50 the scale; the form RAID3-M's sword filter used live, X704)
uint32_t EntryFor(Memory* mem, uint32_t mask) {
  auto it = g_entry_slot.find(mask);
  if (it != g_entry_slot.end()) return g_blk + kBlkEntries + it->second * kEntryStride;
  if (g_entry_slot.size() >= kMaxEntries || !Block(mem)) return 0;
  const uint32_t slot = uint32_t(g_entry_slot.size());
  uint8_t e[0x54] = {};
  xe::store_and_swap<uint32_t>(e + 0, mask);
  e[0x48] = 0;   // test the allowed types
  e[0x49] = 1;   // skip the excluded types
  e[0x4A] = 1;   // skip any-of flags
  e[0x4B] = 1;   // skip none-of flags
  xe::store_and_swap<uint32_t>(e + 0x50, FBits(1.0f));
  const uint32_t a = g_blk + kBlkEntries + slot * kEntryStride;
  if (!WriteBytes(mem, a, e, sizeof(e))) return 0;
  g_entry_slot[mask] = slot;
  return a;
}

// immunity on one definition row. -> "" or why not
std::string RowImmune(G& g, Memory* mem, uint32_t tag, const RowInfo& r, bool on, uint32_t mask) {
  uint32_t cur_def = 0, cur_n = 0, cur_rel = 0, row_tag = 0;
  if (!g.U32(r.addr, &row_tag) || !g.U32(r.addr + 0x80, &cur_def) || !g.U32(r.addr + 0x84, &cur_n) || !g.U32(r.addr + 0x88, &cur_rel)) {
    return "row unreadable";
  }
  if (row_tag != tag) return fmt::format("row tag {:08X} is not the component's {:08X}", row_tag, tag);
  auto it = g_row_edits.find(r.addr);
  if (!on) {
    if (it == g_row_edits.end()) return "";
    const RowEdit e = it->second;
    g_row_edits.erase(it);
    if (e.tag != tag || cur_def != e.w_def || cur_n != e.w_n || cur_rel != e.w_rel) return "changed since our write (definition reloaded?): left";
    if (!WU32(mem, r.addr + 0x88, e.o_rel) || !WU32(mem, r.addr + 0x84, e.o_n) || !WU32(mem, r.addr + 0x80, e.o_def)) return "write failed";
    return "";
  }
  RowEdit e;
  if (it != g_row_edits.end() && it->second.tag == tag && cur_def == it->second.w_def && cur_n == it->second.w_n &&
      cur_rel == it->second.w_rel) {
    e = it->second;   // already ours: keep the originals
  } else {
    e.tag = tag;
    e.row = r.addr;
    e.o_def = cur_def;
    e.o_n = cur_n;
    e.o_rel = cur_rel;
  }
  e.w_def = FBits(0.0f);
  e.w_n = 0;
  e.w_rel = e.o_rel;
  if (mask) {
    const uint32_t ea = EntryFor(mem, mask);
    if (!ea) return "no filter entry slot";
    e.w_n = 1;
    e.w_rel = ea - (r.addr + 0x88) - 0x10;   // damage_scale: entry = row + 0x88 + rel + 0x10 (32-bit address arithmetic)
  }
  // the count last on the way in (a hit between the stores sees n = 0 or a complete entry)
  if (!WU32(mem, r.addr + 0x80, e.w_def) || !WU32(mem, r.addr + 0x88, e.w_rel) || !WU32(mem, r.addr + 0x84, e.w_n)) return "write failed";
  g_row_edits[r.addr] = e;
  return "";
}

std::string ScaleSet(G& g, Memory* mem, uint32_t vo, const VitDef& vd, double factor) {
  uint32_t cur = 0;
  if (!g.U32(vo + kObjScale, &cur)) return "scale unreadable";
  auto it = g_scale_edits.find(vo);
  if (it != g_scale_edits.end() && (it->second.tag != vd.tag || it->second.node != vd.node || cur != it->second.written)) {
    g_scale_edits.erase(it);   // another unit (or the game re-initialised it): start from what is there now
    it = g_scale_edits.end();
  }
  ScaleEdit e;
  if (it != g_scale_edits.end()) {
    e = it->second;
  } else {
    e.vo = vo;
    e.tag = vd.tag;
    e.node = vd.node;
    e.orig = cur;
  }
  float orig = 0;
  std::memcpy(&orig, &e.orig, 4);
  if (std::fabs(factor - 1.0) < 1e-6) {
    if (it == g_scale_edits.end()) return "";
    g_scale_edits.erase(vo);
    return WU32(mem, vo + kObjScale, e.orig) ? "" : "write failed";
  }
  if (!std::isfinite(orig) || orig <= 0) return "the unit's scale is not a positive number";
  e.written = FBits(float(double(orig) * factor));
  if (!WU32(mem, vo + kObjScale, e.written)) return "write failed";
  g_scale_edits[vo] = e;
  return "";
}

// the null damage source (as kill_player "ambient") into dst (0x30 bytes)
void NullSource(G& g, uint8_t* dst) {
  std::memset(dst, 0xFF, 0x30);
  uint32_t np = 0;
  if (g.U32(kNullSourcePtr, &np) && g.Readable(np, 0x30)) {
    const uint8_t* s = g.P(np);
    bool no_id = true;
    for (int i = 8; i < 16; ++i) no_id = no_id && s[i] == 0xFF;
    if (no_id) std::memcpy(dst, s, 0x30);
  }
}

// a vitality row to a FRACTION through the game's own vitality-change path: the steps of FN_OBJECT_KILL 0x8273BF20 (VERIFIED live,
// NETOPS1-1) with the row and the value chosen instead of the death row and its threshold: damage info init, the result block
// from the (null) source, one row result {row, value}, the row's change responses (0x824AA728), the commit (0x827EB6D8, which
// replicates), the result block's release. Game thread, at the safe point. -> "" or why not
std::string VitalitySet(G& g, Memory* mem, uint32_t vo, const RowInfo& r, double value, uint32_t area) {
  // the values are fractions of the row (PS3 sub_3E6F88: the result entry and sub_3E66D8's old / new are the current fraction and the
  // fraction after the hit; live nx2-a: an absolute value 75 of a 150-hp row left the health at 1.0, a 0 worked)
  if (!std::isfinite(r.frac) || r.max <= 0) return "row has no value";
  const double old_abs = r.frac;
  const double new_abs = std::max(0.0, std::min(1.0, value));
  if (std::fabs(new_abs - old_abs) < 1e-5) return "";
  const uint32_t ctx = area, src = area + 0x20, S = area + 0x80;
  uint8_t zero[0x260] = {};
  if (!WriteBytes(mem, S, zero, sizeof(zero))) return "scratch";
  uint8_t sb[0x30];
  NullSource(g, sb);
  if (!WriteBytes(mem, src, sb, 0x30)) return "scratch";
  uint64_t r3 = 0;
  double f1 = 0;
  {
    uint64_t a[2] = {ctx, vo};
    if (!xdr_xcall::CallHere(kFnObjectCtx, a, 2, &r3)) return "call FN_OBJECT_CTX";
  }
  uint8_t flags = 0;
  if (!g.U8(vo + kObjDeadFlags, &flags) || (flags & 1)) return "dead";
  const double ones[3] = {1.0, 1.0, 1.0};
  {
    uint64_t a[3] = {S + 0x1A0, 2, ~0ull};
    if (!xdr_xcall::CallHereF(kFnInfoInit, a, 3, ones, 3, &r3, nullptr)) return "call info init";
  }
  WU32(mem, S + 0xB4, 0);
  WU32(mem, S + 0x184, 0x811C9DC5u);
  {
    uint64_t a[3] = {S + 0x70, src, S + 0x1A0};
    if (!xdr_xcall::CallHere(kFnInfoSource, a, 3, &r3)) return "call info source";
  }
  {
    uint32_t obj = 0, node = 0;
    g.U32(ctx + 4, &obj);
    if (!g.U32(obj + 0x1C, &node)) return "ctx object unreadable";
    uint64_t a[3] = {S + 0x50, node, ~0ull};
    if (!xdr_xcall::CallHere(kFnNodeRef, a, 3, &r3)) return "call node ref";
    uint32_t w = 0;
    if (!g.U32(uint32_t(r3), &w)) return "node ref unreadable";
    WU32(mem, S + 0x188, w);
  }
  {
    uint64_t a[1] = {S + 0x1A0};
    if (!xdr_xcall::CallHereF(kFnInfoScale, a, 1, nullptr, 0, &r3, &f1)) return "call info scale";
    float v = 0;
    g.F32(S + 0xA0, &v);
    WF32(mem, S + 0xA0, float(double(v) * f1));
  }
  {
    uint32_t count = 0;
    g.U32(S + 0xB4, &count);
    if (count > 16) return "result block count";
    const uint32_t e = S + 0xB8 + count * 0xC;
    uint8_t b0 = 0;
    g.U8(e, &b0);
    b0 |= 1;
    WriteBytes(mem, e, &b0, 1);
    WU32(mem, e + 4, uint32_t(r.index));
    WF32(mem, e + 8, float(new_abs));
    WU32(mem, S + 0xB4, count + 1);
  }
  {
    uint64_t a[3] = {S + 0x60, ctx, uint64_t(int64_t(r.inst))};
    if (!xdr_xcall::CallHere(kFnVitalityCtx, a, 3, &r3)) return "call vitality ctx";
  }
  {
    uint64_t a[5] = {ctx, r.addr, 0, 0, S + 0x70};
    const double fv[2] = {old_abs, new_abs};
    if (!xdr_xcall::CallHereF(kFnVitalityChanged, a, 5, fv, 2, &r3, nullptr)) return "call vitality changed";
  }
  uint64_t is_local = 0;
  {
    uint64_t a[1] = {src};
    if (!xdr_xcall::CallHere(kFnSourceIsLocal, a, 1, &is_local)) return "call source is local";
  }
  {
    uint64_t a[4] = {ctx, S + 0x1A0, S + 0x70, is_local & 0xFF};
    if (!xdr_xcall::CallHere(kFnCommit, a, 4, &r3)) return "call commit";
  }
  {
    uint64_t a[1] = {S + 0x70};
    xdr_xcall::CallHere(kFnResultDone, a, 1, &r3);
  }
  return "";
}

// ---- the hit hook ------------------------------------------------------------------------------------------------------------------------
uint32_t P_lis(int rd, uint32_t imm) { return (15u << 26) | (uint32_t(rd) << 21) | (imm & 0xFFFF); }
uint32_t P_ori(int ra, int rs, uint32_t imm) { return (24u << 26) | (uint32_t(rs) << 21) | (uint32_t(ra) << 16) | (imm & 0xFFFF); }
uint32_t P_addi(int rd, int ra, int imm) { return (14u << 26) | (uint32_t(rd) << 21) | (uint32_t(ra) << 16) | (uint32_t(imm) & 0xFFFF); }
uint32_t P_lwz(int rd, int d, int ra) { return (32u << 26) | (uint32_t(rd) << 21) | (uint32_t(ra) << 16) | (uint32_t(d) & 0xFFFF); }
uint32_t P_lbz(int rd, int d, int ra) { return (34u << 26) | (uint32_t(rd) << 21) | (uint32_t(ra) << 16) | (uint32_t(d) & 0xFFFF); }
uint32_t P_stw(int rs, int d, int ra) { return (36u << 26) | (uint32_t(rs) << 21) | (uint32_t(ra) << 16) | (uint32_t(d) & 0xFFFF); }
uint32_t P_add(int rd, int ra, int rb) { return (31u << 26) | (uint32_t(rd) << 21) | (uint32_t(ra) << 16) | (uint32_t(rb) << 11) | (266u << 1); }
uint32_t P_cmpw(int crf, int ra, int rb) { return (31u << 26) | (uint32_t(crf) << 23) | (uint32_t(ra) << 16) | (uint32_t(rb) << 11); }
uint32_t P_cmpwi(int crf, int ra, int imm) { return (11u << 26) | (uint32_t(crf) << 23) | (uint32_t(ra) << 16) | (uint32_t(imm) & 0xFFFF); }
uint32_t P_rlwinm(int ra, int rs, int sh, int mb, int me) {
  return (21u << 26) | (uint32_t(rs) << 21) | (uint32_t(ra) << 16) | (uint32_t(sh) << 11) | (uint32_t(mb) << 6) | (uint32_t(me) << 1);
}
uint32_t P_mftb(int rd) { return (31u << 26) | (uint32_t(rd) << 21) | (12u << 16) | (8u << 11) | (371u << 1); }
constexpr uint32_t P_lwsync = 0x7C2004ACu, P_mflr_r12 = 0x7D8802A6u;
uint32_t P_b(uint32_t from, uint32_t to) { return (18u << 26) | ((to - from) & 0x03FFFFFCu); }
uint32_t P_bc(uint32_t from, uint32_t to, int bo, int bi) {
  return (16u << 26) | (uint32_t(bo) << 21) | (uint32_t(bi) << 16) | ((to - from) & 0xFFFCu);
}

// the hook: at damage_scale's entry (r3 = row, r4 = info; r0 / r11 / r12 / cr6 are free there: volatile, and r12 is the displaced
// mflr's). A row of a watched vitality tag (row +0 = the tag handle) whose kind (+0x6C) is 0 (the health row: one record per hit)
// gets one 0x40 record in the ring: +0 seq (written last), +4 row tag, +8 row name, +0xC row default scale, +0x10 info +0 (damage
// hash), +0x14 info +4 (attacker object), +0x18 / +0x1C info +8 / +0xC (the attacker's sim-player id), +0x20 info +0x20, +0x24 info
// +0x24 (the damage type is its byte 2: info +0x26), +0x28..+0x34 info +0x28..+0x34 (flag words 0-3), +0x38 the time base.
std::vector<uint32_t> CaveWords(uint32_t blk) {
  std::vector<uint32_t> w;
  const uint32_t base = kHitCave;
  w.push_back(P_lwz(11, 0, 3));
  w.push_back(P_lis(12, blk >> 16));
  w.push_back(P_ori(12, 12, blk & 0xFFFF));
  std::vector<size_t> beq_at;
  for (size_t k = 0; k < kMaxHitTags; ++k) {
    w.push_back(P_lwz(0, int(kBlkTags + 4 * k), 12));
    w.push_back(P_cmpw(6, 11, 0));
    beq_at.push_back(w.size());
    w.push_back(0);   // beq cr6, hit
  }
  const size_t b_out_at = w.size();
  w.push_back(0);     // b out
  const size_t hit = w.size();
  w.push_back(P_lbz(0, 0x6C, 3));
  w.push_back(P_cmpwi(6, 0, 0));
  const size_t bne_at = w.size();
  w.push_back(0);     // bne cr6, out
  w.push_back(P_lwz(11, 0, 12));
  w.push_back(P_addi(11, 11, 1));
  w.push_back(P_stw(11, 0, 12));
  w.push_back(P_rlwinm(0, 11, 6, 20, 25));   // (seq & 63) << 6
  w.push_back(P_add(12, 12, 0));
  const int R = int(kBlkRing);
  w.push_back(P_lwz(0, 0, 3));
  w.push_back(P_stw(0, R + 0x04, 12));
  w.push_back(P_lwz(0, 0xC, 3));
  w.push_back(P_stw(0, R + 0x08, 12));
  w.push_back(P_lwz(0, 0x80, 3));
  w.push_back(P_stw(0, R + 0x0C, 12));
  const int src[] = {0x0, 0x4, 0x8, 0xC, 0x20, 0x24, 0x28, 0x2C, 0x30, 0x34};
  for (int i = 0; i < 10; ++i) {
    w.push_back(P_lwz(0, src[i], 4));
    w.push_back(P_stw(0, R + 0x10 + 4 * i, 12));
  }
  w.push_back(P_mftb(0));
  w.push_back(P_stw(0, R + 0x38, 12));
  w.push_back(P_lwsync);
  w.push_back(P_stw(11, R + 0x00, 12));
  const size_t out = w.size();
  w.push_back(P_mflr_r12);
  w.push_back(P_b(base + 4 * uint32_t(w.size()), kHitResume));
  for (size_t at : beq_at) w[at] = P_bc(base + 4 * uint32_t(at), base + 4 * uint32_t(hit), 12, 4 * 6 + 2);   // beq cr6 (BO=12, BI=cr6.eq)
  w[b_out_at] = P_b(base + 4 * uint32_t(b_out_at), base + 4 * uint32_t(out));
  w[bne_at] = P_bc(base + 4 * uint32_t(bne_at), base + 4 * uint32_t(out), 4, 4 * 6 + 2);   // bne cr6 (BO=4)
  return w;
}

void Invalidate(uint32_t addr, uint32_t len) {
  Emulator* emu = CurrentEmulator();
  if (emu && emu->processor()) emu->processor()->XdrInvalidateCode(addr, len);
}

// game thread. -> "" or why not
std::string HookInstall(G& g, Memory* mem) {
  if (g_hook) return "";
  if (!Block(mem)) return "no guest block";
  uint32_t site = 0;
  if (!g.U32(kHitSite, &site)) return "site unreadable";
  const uint32_t br = P_b(kHitSite, kHitCave);
  if (site != kHitSiteOld && site != br) return fmt::format("site {:08X} holds {:08X} (another patch?)", kHitSite, site);
  const std::vector<uint32_t> words = CaveWords(g_blk);
  if (words.size() * 4 > kHitCaveMax) return "cave too small";
  bool same = true, zero = true;
  for (size_t i = 0; i < words.size(); ++i) {
    uint32_t v = 0;
    if (!g.U32(kHitCave + 4 * uint32_t(i), &v)) return "cave unreadable";
    same = same && v == words[i];
    zero = zero && v == 0;
  }
  if (!same && !zero) return fmt::format("cave {:08X} is not free", kHitCave);
  if (!same) {
    std::vector<uint8_t> b(words.size() * 4);
    for (size_t i = 0; i < words.size(); ++i) xe::store_and_swap<uint32_t>(b.data() + 4 * i, words[i]);
    if (!WriteBytes(mem, kHitCave, b.data(), uint32_t(b.size()))) return "cave write failed";
    Invalidate(kHitCave, uint32_t(b.size()));
  }
  uint32_t cnt = 0;
  g.U32(g_blk, &cnt);
  g_hit_seen = cnt;
  if (site != br) {
    if (!WU32(mem, kHitSite, br)) return "site write failed";
    Invalidate(kHitSite, 4);
  }
  g_hook = true;
  g_hook_on.store(true);
  Log(fmt::format("hit hook on: {:08X} -> {:08X} ({} words), ring {:08X}", kHitSite, kHitCave, words.size(), g_blk + kBlkRing));
  return "";
}

void HookRemove(G& g, Memory* mem) {
  if (!g_hook) return;
  uint32_t site = 0;
  if (g.U32(kHitSite, &site) && site == P_b(kHitSite, kHitCave)) {
    WU32(mem, kHitSite, kHitSiteOld);
    Invalidate(kHitSite, 4);
  }
  for (size_t i = 0; i < kMaxHitTags; ++i) {
    g_hook_tags[i] = 0xFFFFFFFFu;
    WU32(mem, g_blk + kBlkTags + 4 * uint32_t(i), 0xFFFFFFFFu);
  }
  g_hook = false;
  g_hook_on.store(false);
  Log("hit hook off");
}

void HookTags(Memory* mem, const std::vector<uint32_t>& tags) {
  for (size_t i = 0; i < kMaxHitTags; ++i) {
    const uint32_t t = i < tags.size() ? tags[i] : 0xFFFFFFFFu;
    if (g_hook_tags[i] != t) {
      g_hook_tags[i] = t;
      WU32(mem, g_blk + kBlkTags + 4 * uint32_t(i), t);
    }
  }
}

struct HitRec {
  uint32_t seq = 0, tag = 0, row_name = 0, info0 = 0, attacker_obj = 0, info20 = 0, info24 = 0, tb = 0;
  uint64_t attacker = 0;
  uint32_t flags[4] = {};
  float row_default = 0;
  int type = 0;
};

// the records since the last read (game thread); lost = overwritten / torn ones
void HookRead(G& g, std::vector<HitRec>* out, uint32_t* lost) {
  uint32_t cnt = 0;
  if (!g_hook || !g.U32(g_blk, &cnt)) return;
  uint32_t from = g_hit_seen + 1;
  if (cnt - g_hit_seen > kRingN) {
    *lost += (cnt - g_hit_seen) - kRingN;
    from = cnt - kRingN + 1;
  }
  for (uint32_t s = from; s != cnt + 1; ++s) {
    const uint32_t a = g_blk + kBlkRing + (s & (kRingN - 1)) * kRecSize;
    if (!g.Readable(a, kRecSize)) break;
    const uint8_t* p = g.P(a);
    auto w = [&](int o) { return xe::load_and_swap<uint32_t>(p + o); };
    if (w(0) != s) {
      ++*lost;
      continue;
    }
    HitRec h;
    h.seq = s;
    h.tag = w(4);
    h.row_name = w(8);
    uint32_t d = w(0xC);
    std::memcpy(&h.row_default, &d, 4);
    h.info0 = w(0x10);
    h.attacker_obj = w(0x14);
    h.attacker = (uint64_t(w(0x18)) << 32) | w(0x1C);
    h.info20 = w(0x20);
    h.info24 = w(0x24);
    h.type = int((h.info24 >> 8) & 0xFF);
    for (int i = 0; i < 4; ++i) h.flags[i] = w(0x28 + 4 * i);
    h.tb = w(0x38);
    out->push_back(h);
  }
  g_hit_seen = cnt;
}

// the local player's sim-player id (the +8 of its damage source; FN_SOURCE_IS_LOCAL compares a source's +8 with it), 0 when none
uint64_t LocalSimId(G& g, uint32_t out_addr) {
  uint64_t a[1] = {out_addr};
  uint64_t r3 = 0;
  uint32_t sh = 0xFFFFFFFFu, base = 0, stride = 0;
  if (!xdr_xcall::CallHere(kFnLocalSimPlayer, a, 1, &r3) || !g.U32(out_addr, &sh) || sh == 0xFFFFFFFFu || !g.U32(kSimPlayers + 8, &base) ||
      !g.U32(kSimPlayers + 0xC, &stride)) {
    return 0;
  }
  const uint32_t el = base + (sh & 0x1FFF) * stride + 0x10;
  uint32_t hi = 0, lo = 0;
  if (!g.U32(el + 8, &hi) || !g.U32(el + 0xC, &lo)) return 0;
  return (uint64_t(hi) << 32) | lo;
}

}  // namespace

namespace {

// ---- kill_player ------------------------------------------------------------------------------------------------------------------
std::mutex g_kill_mu;
double g_last_kill = -1e9;
constexpr double kKillMinGapS = 2.0;

struct KillStep {
  bool found = false, dead_before = false, called = false, ran_ctx = false, ran_kill = false;
  std::string why;
  uint32_t node = 0, vo = 0;
  Vit before;
};

}  // namespace

std::string NetopsKillPlayer(long long req, const std::string& source_in) {
  const std::string source = source_in.empty() ? "ambient" : source_in;
  auto reply = [&](bool ok, const std::string& why, const std::string& extra) {
    std::string line = fmt::format("{{\"reply\":\"kill_player\",\"req\":{},\"ok\":{},\"why\":\"{}\",\"source\":\"{}\"{}}}\n", req,
                                   ok ? "true" : "false", Esc(why), Esc(source), extra);
    Log(fmt::format("kill_player req={} ok={} why={} source={}{}", req, ok ? "true" : "false", why, source, extra));
    return line;
  };
  if (source != "ambient" && source != "self") return reply(false, "bad_source (ambient | self)", "");
  {
    std::lock_guard<std::mutex> lock(g_kill_mu);
    const double now = NowS();
    if (now - g_last_kill < kKillMinGapS) return reply(false, "rate_limited (one kill per 2 s)", "");
    g_last_kill = now;
  }
  Emulator* emu = CurrentEmulator();
  if (!emu || !emu->memory()) return reply(false, "no_emulator", "");
  uint32_t src_rc = 0, sbase = 0, ssize = 0;
  xdr_xcall::GetScratch(&src_rc, &sbase, &ssize);
  if (src_rc != xdr_xcall::kRcOk || ssize < kScratchTail) return reply(false, RcWhy(xdr_xcall::kRcDisabled), "");
  const uint32_t area = sbase + ssize - kScratchTail;  // ctx +0 (0x20), source +0x40 (0x30), out +0x80
  Memory* memory = emu->memory();
  Vit first;
  bool have_first = false;
  int attempts = 0;
  for (attempts = 1; attempts <= 2; ++attempts) {
    auto st = std::make_shared<KillStep>();
    const std::string src_kind = source;
    uint32_t rc = SafeWork([memory, st, area, src_kind]() {
      G g{memory};
      st->node = LocalPlayerNode(g, &st->why);
      if (!st->node) return;
      const uint32_t dt = DeathType(g);
      std::map<uint32_t, uint32_t> found;
      FindVitality(g, {st->node}, dt, &found);
      if (!found.count(st->node)) {
        st->why = "no vitality component with the player's node";
        return;
      }
      st->vo = found[st->node];
      st->found = true;
      st->before = ParseVitality(g, st->vo, dt);
      if (st->before.dead || (st->before.has_health && st->before.health <= 0)) {
        st->dead_before = true;
        return;
      }
      if (!st->before.has_death_row) {
        st->why = "the player's vitality has no death row";
        return;
      }
      // the damage source block at area + 0x40
      uint8_t* dst = memory->TranslateVirtual<uint8_t*>(area + 0x40);
      if (src_kind == "self") {
        uint64_t a[1] = {area + 0x80};
        uint64_t r3 = 0;
        uint32_t sh = 0xFFFFFFFFu, base = 0, stride = 0;
        if (!xdr_xcall::CallHere(kFnLocalSimPlayer, a, 1, &r3) || !g.U32(area + 0x80, &sh) || sh == 0xFFFFFFFFu ||
            !g.U32(kSimPlayers + 8, &base) || !g.U32(kSimPlayers + 0xC, &stride)) {
          st->why = "no local sim-player (source self)";
          return;
        }
        const uint32_t el = base + (sh & 0x1FFF) * stride + 0x10;
        if (!g.Readable(el, 0x30)) {
          st->why = "sim-player element unreadable";
          return;
        }
        std::memcpy(dst, g.P(el), 0x30);
      } else {
        // the null source: no attacker (the +8 id all 0xFF); the pointed block is used only when it says so
        std::memset(dst, 0xFF, 0x30);
        uint32_t np = 0;
        if (g.U32(kNullSourcePtr, &np) && g.Readable(np, 0x30)) {
          const uint8_t* s = g.P(np);
          bool no_id = true;
          for (int i = 8; i < 16; ++i) no_id = no_id && s[i] == 0xFF;
          if (no_id) std::memcpy(dst, s, 0x30);
        }
      }
      uint32_t tag = 0;
      if (!StillVitality(g, st->vo, st->node, &tag)) {
        st->why = "the vitality component changed before the call";
        return;
      }
      uint64_t a1[2] = {area, st->vo};
      uint64_t r3 = 0;
      st->called = true;
      st->ran_ctx = xdr_xcall::CallHere(kFnObjectCtx, a1, 2, &r3);
      if (!st->ran_ctx) return;
      uint64_t a2[2] = {area, area + 0x40};
      st->ran_kill = xdr_xcall::CallHere(kFnObjectKill, a2, 2, &r3);
    });
    if (rc != xdr_xcall::kRcOk) return reply(false, RcWhy(rc), fmt::format(",\"attempts\":{}", attempts));
    if (!have_first && st->found) {
      first = st->before;
      have_first = true;
    }
    if (st->dead_before) {
      if (attempts == 1) return reply(false, "already_dead", fmt::format(",\"health_before\":{}", F(st->before.health)));
      return reply(true, "", fmt::format(",\"dead\":true,\"attempts\":{},\"health_before\":{}", attempts - 1, F(first.health)));
    }
    if (!st->why.empty() && !st->called) return reply(false, st->why, fmt::format(",\"attempts\":{}", attempts));
    if (!st->ran_ctx || !st->ran_kill) return reply(false, "call_failed", fmt::format(",\"attempts\":{}", attempts));
    // the death follows from the game's update: read again a few times
    bool dead = false;
    for (int k = 0; k < 6 && !dead; ++k) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      auto d = std::make_shared<bool>(false);
      const uint32_t node = st->node;
      SafeWork([memory, d, node]() {
        G g{memory};
        std::string why;
        const uint32_t n2 = LocalPlayerNode(g, &why);
        if (!n2 || n2 != node) {   // no object any more / a new body: the death went through
          *d = true;
          return;
        }
        std::map<uint32_t, uint32_t> found;
        const uint32_t dt = DeathType(g);
        FindVitality(g, {node}, dt, &found);
        if (!found.count(node)) {
          *d = true;
          return;
        }
        Vit v = ParseVitality(g, found[node], dt);
        *d = v.dead || (v.has_health && v.health <= 0);
      });
      dead = *d;
    }
    if (dead) {
      return reply(true, "", fmt::format(",\"dead\":true,\"attempts\":{},\"health_before\":{},\"shield_before\":{}", attempts,
                                         F(first.health), F(first.has_shield ? first.shield : NAN)));
    }
  }
  return reply(false, "still_alive (protected or respawning?)", fmt::format(",\"dead\":false,\"attempts\":{},\"health_before\":{}",
                                                                            attempts - 1, F(have_first ? first.health : NAN)));
}

// ---- unit_watch ---------------------------------------------------------------------------------------------------------------------
namespace {

struct UnitState {
  uint32_t node = 0, actor = 0, object = 0, vo = 0;
  bool seen = false, dead = false, gone = false;
  double missing_since = -1;   // left the squad's list at this time (its death is decided within kGoneWindowS)
  int alive_before = -1;       // the squad's alive count before it left
  double health = NAN, shield = NAN;
  std::set<int> fired_h, fired_s;   // threshold indices already reported (re-armed when the fraction rises 0.02 above)
  uint32_t vtag = 0;                // XeniaDestiny (NETOPS-2): its vitality definition tag (what the hit hook matches)
  uint32_t flags = 0;               // its node flags at the last poll (0x00080000: this console simulates it)
  double hit_abs = NAN;             // its absolute health at the last hit read (the amount of the next hits)
};

struct Watch {
  WatchSpec spec;
  double until = 0;
  double next_poll = 0;
  double next_scan = 0;
  std::map<uint32_t, UnitState> units;   // by node
  uint32_t squad_sensor = 0;             // cached sensor object of the squad (re-checked each poll)
  int events = 0;
  int last_alive = -1;                   // the squad's alive count at the last poll
  double hit_window = 0;                 // XeniaDestiny (NETOPS-2): the hit-event rate window (1 s) and its count
  int hit_events = 0, hits_dropped = 0;
};

std::mutex g_w_mu;
std::map<std::string, Watch> g_watches;
std::atomic<bool> g_watching{false};
constexpr int kMaxEventsPerWatch = 2000;
constexpr double kGoneWindowS = 2.5;   // live nw1: the squad's alive count drops a few polls AFTER the unit leaves the actor list

struct Reading {
  uint32_t node = 0, actor = 0, object = 0, vo = 0, flags = 0;
  bool listed = true;   // in the squad's actor list (or a named node)
  bool vit = false;
  Vit v;
  uint32_t vtag = 0;    // XeniaDestiny (NETOPS-2): the component's definition tag
};

struct PollOut {
  bool squad_found = false;
  uint32_t sensor = 0;
  int alive = -1;
  std::vector<Reading> rows;
};

// the squad sensor of a wire key (bundle, type, index): the registry's type-`type` slots, matched by their replication record
uint32_t FindSquad(G& g, uint32_t bundle, int type, int index) {
  uint16_t h = 0;
  if (!g.U16(kRegistryHandle, &h) || h == 0) return 0;
  uint32_t p0 = 0, pstride = 0, reg = 0;
  if (!g.U32(kPools, &p0) || !g.U32(kPools + 8, &pstride)) return 0;
  if (!g.U32(kPools + p0 + uint32_t(h) * pstride + 0x30, &reg) || !reg) return 0;
  if (type < 0 || type >= 64) return 0;
  if (!g.Readable(reg + kRTypeTable + 4 * uint32_t(type), 4)) return 0;
  const int16_t first = int16_t(xe::load_and_swap<uint16_t>(g.P(reg + kRTypeTable + 4 * uint32_t(type))));
  const int16_t count = int16_t(xe::load_and_swap<uint16_t>(g.P(reg + kRTypeTable + 4 * uint32_t(type) + 2)));
  for (int k = 0; k < std::min<int>(count, 512); ++k) {
    uint16_t gi = 0;
    if (!g.U16(reg + kRTypeIndex + 2 * uint32_t(first + k), &gi)) continue;
    const int16_t slot = int16_t(gi);
    if (slot < 0 || slot >= int(kMaxSlots)) continue;
    uint32_t oh = 0, off = 0;
    const uint32_t ent = reg + kRSlots + uint32_t(slot) * kRSlotSize;
    if (!g.U32(ent, &oh) || !g.U32(ent + 4, &off)) continue;
    const uint32_t obj = TagBody(g, oh);
    if (!obj) continue;
    const uint32_t s = obj + off;
    uint32_t rh = 0;
    if (!g.U32(s + kSRecord, &rh)) continue;
    const uint32_t rec = TagBody(g, rh);
    if (!rec || !g.Readable(rec, 0x44)) continue;
    const uint8_t* rr = g.P(rec);
    if (xe::load_and_swap<uint32_t>(rr) == bundle && int(int8_t(rr[4])) == type &&
        int(int16_t(xe::load_and_swap<uint16_t>(rr + 6))) == index) {
      return s;
    }
  }
  return 0;
}

// one poll of a watch at the safe point. known: node -> cached vitality component (updated in place)
// extra: nodes seen before; one that left the squad's list is still read through its cached component (a unit removed right after its
// death: the death is then still reported)
void PollWatch(G& g, const WatchSpec& spec, uint32_t cached_sensor, std::map<uint32_t, uint32_t>* known, bool allow_scan,
               const std::set<uint32_t>& extra, PollOut* out) {
  std::vector<std::pair<uint32_t, std::pair<uint32_t, uint32_t>>> list;  // node -> (actor, object)
  if (spec.by_squad) {
    uint32_t s = cached_sensor;
    if (s) {   // still the same squad? its record reference again
      uint32_t rh = 0;
      const uint32_t rec = g.U32(s + kSRecord, &rh) ? TagBody(g, rh) : 0;
      if (!rec || !g.Readable(rec, 8) || xe::load_and_swap<uint32_t>(g.P(rec)) != spec.bundle ||
          int(int16_t(xe::load_and_swap<uint16_t>(g.P(rec) + 6))) != spec.index) {
        s = 0;
      }
    }
    if (!s) s = FindSquad(g, spec.bundle, spec.type, spec.index);
    if (!s) return;
    out->squad_found = true;
    out->sensor = s;
    int32_t alive = -1, n = 0;
    g.S32(s + kSqSense + 0xC, &alive);
    out->alive = alive;
    uint32_t abase = 0, astride = 0;
    if (!g.S32(s + kSqActorCount, &n) || n < 0 || n > 64 || !g.U32(kActorsBase, &abase) || !g.U32(kActorsStride, &astride)) return;
    for (int i = 0; i < n && list.size() < kMaxUnitsPerWatch; ++i) {
      uint32_t ah = 0, node = 0, oh = 0;
      if (!g.U32(s + kSqActors + 8 * uint32_t(i), &ah) || ah == 0xFFFFFFFFu) continue;
      const uint32_t a = abase + (ah & 0x1FFF) * astride;
      if (!g.U32(a + kActorNode, &node) || !g.U32(a + kActorObject, &oh) || node == 0xFFFFFFFFu || node == 0) continue;
      list.push_back({node, {ah, oh}});
    }
  } else {
    for (uint32_t n : spec.nodes) list.push_back({n, {0, 0}});
  }
  const uint32_t dt = DeathType(g);
  std::set<uint32_t> missing;
  for (auto& e : list) {
    auto it = known->find(e.first);
    uint32_t tag = 0;
    if (it == known->end() || !StillVitality(g, it->second, e.first, &tag)) missing.insert(e.first);
  }
  if (!missing.empty() && allow_scan) {
    std::map<uint32_t, uint32_t> found;
    FindVitality(g, missing, dt, &found);
    for (auto& f : found) (*known)[f.first] = f.second;
  }
  for (auto& e : list) {
    Reading r;
    r.node = e.first;
    r.actor = e.second.first;
    r.object = e.second.second;
    r.flags = NodeFlags(g, r.node);
    auto it = known->find(r.node);
    uint32_t tag = 0;
    if (it != known->end() && StillVitality(g, it->second, r.node, &tag)) {
      r.vo = it->second;
      r.v = ParseVitality(g, r.vo, dt);
      r.vit = r.v.ok;
      g.U32(r.vo, &r.vtag);
    }
    out->rows.push_back(r);
  }
  std::set<uint32_t> listed;
  for (auto& e : list) listed.insert(e.first);
  for (uint32_t node : extra) {
    if (listed.count(node)) continue;
    Reading r;
    r.node = node;
    r.listed = false;
    r.flags = NodeFlags(g, node);
    auto it = known->find(node);
    uint32_t tag = 0;
    if (it != known->end() && StillVitality(g, it->second, node, &tag)) {
      r.vo = it->second;
      r.v = ParseVitality(g, r.vo, dt);
      r.vit = r.v.ok;
      g.U32(r.vo, &r.vtag);
    }
    out->rows.push_back(r);
  }
}

std::string KeyJson(const WatchSpec& s) {
  if (s.by_squad) return fmt::format("[\"{:08X}\",{},{}]", s.bundle, s.type, s.index);
  return "null";
}

std::string UnitEvent(const Watch& w, const Reading& r, const std::string& kind, double fraction, double crossed, const std::string& dir) {
  return fmt::format(
      "{{\"event\":\"unit_watch\",\"id\":\"{}\",\"squad\":{},\"kind\":\"{}\",\"node\":\"{:08X}\",\"actor\":\"{:08X}\",\"object\":\"{:08X}\","
      "\"fraction\":{},\"crossed\":{},\"dir\":\"{}\",\"health\":{},\"health_max\":{},\"shield\":{},\"local\":{},\"flags\":\"{:08X}\",\"t\":{:.3f}}}\n",
      Esc(w.spec.id), KeyJson(w.spec), kind, r.node, r.actor, r.object, F(fraction), F(crossed), dir, F(r.vit ? r.v.health : NAN),
      r.vit ? fmt::format("{:.1f}", r.v.health_max) : "null", F(r.vit && r.v.has_shield ? r.v.shield : NAN),
      (r.flags & 0x00080000u) ? "true" : "false", r.flags, NowS());
}

// threshold crossings of one fraction. -> events (appended)
void Cross(const Watch& w, const Reading& r, const char* kind, double prev, double cur, std::set<int>* fired, std::vector<std::string>* ev) {
  if (!std::isfinite(cur)) return;
  for (size_t i = 0; i < w.spec.thresholds.size(); ++i) {
    const double t = w.spec.thresholds[i];
    if (fired->count(int(i))) {
      if (cur > t + 0.02) fired->erase(int(i));   // re-armed (a shield that came back)
      continue;
    }
    if (cur <= t && (!std::isfinite(prev) || prev > t)) {
      fired->insert(int(i));
      ev->push_back(UnitEvent(w, r, kind, cur, t, "down"));
    }
  }
}

}  // namespace

std::string NetopsWatch(long long req, const WatchSpec& in) {
  auto bad = [&](const std::string& why) {
    Log(fmt::format("unit_watch req={} id={} refused: {}", req, in.id, why));
    return fmt::format("{{\"reply\":\"unit_watch\",\"req\":{},\"ok\":false,\"id\":\"{}\",\"why\":\"{}\"}}\n", req, Esc(in.id), Esc(why));
  };
  if (in.id.empty() || in.id.size() > 48) return bad("bad_id (1..48 chars)");
  if (!in.by_squad && in.nodes.empty()) return bad("no_target (squad or nodes)");
  if (in.nodes.size() > kMaxUnitsPerWatch) return bad("too_many_nodes (32)");
  if (in.by_squad && (in.type < 0 || in.type >= 64 || in.index < 0 || in.index > 0x7FFF)) return bad("bad_squad_key");
  if (in.thresholds.size() > kMaxThresholds) return bad("too_many_thresholds (8)");
  WatchSpec spec = in;
  for (double t : spec.thresholds) {
    if (!std::isfinite(t) || t < 0 || t > 1) return bad("thresholds are fractions 0..1");
  }
  std::sort(spec.thresholds.begin(), spec.thresholds.end(), std::greater<double>());
  spec.ttl_s = std::isfinite(spec.ttl_s) ? std::min(3600.0, std::max(5.0, spec.ttl_s)) : 600.0;
  spec.poll_ms = std::min(2000, std::max(100, spec.poll_ms));
  Emulator* emu = CurrentEmulator();
  if (!emu || !emu->memory()) return bad("no_emulator");
  {
    std::lock_guard<std::mutex> lock(g_w_mu);
    if (!g_watches.count(spec.id) && g_watches.size() >= kMaxWatches) return bad("too_many_watches (8)");
  }
  // the first read: what this console sees of the target now
  Memory* memory = emu->memory();
  auto out = std::make_shared<PollOut>();
  auto known = std::make_shared<std::map<uint32_t, uint32_t>>();
  // XeniaDestiny (NETOPS-2): a watch with hits installs the damage_scale hook (once) and adds its units' definition tags
  auto hook_why = std::make_shared<std::string>();
  auto local_id = std::make_shared<uint64_t>(0);
  uint32_t hsb = 0, hss = 0, hrc = 0;
  xdr_xcall::GetScratch(&hrc, &hsb, &hss);
  const uint32_t id_out = (hrc == xdr_xcall::kRcOk && hss >= kSetArea) ? hsb + hss - kSetArea + 0x5F0 : 0;
  uint32_t rc = SafeWork([memory, spec, out, known, hook_why, local_id, id_out]() {
    G g{memory};
    PollWatch(g, spec, 0, known.get(), true, {}, out.get());
    if (spec.hits) {
      std::lock_guard<std::mutex> lock(g_set_mu);
      *hook_why = HookInstall(g, memory);
      if (hook_why->empty()) {
        std::vector<uint32_t> tags;
        for (uint32_t t : g_hook_tags) {
          if (t != 0xFFFFFFFFu) tags.push_back(t);
        }
        for (const Reading& r : out->rows) {
          if (r.vtag && std::find(tags.begin(), tags.end(), r.vtag) == tags.end() && tags.size() < kMaxHitTags) tags.push_back(r.vtag);
        }
        HookTags(memory, tags);
      }
      if (id_out) *local_id = LocalSimId(g, id_out);
    }
  });
  if (rc != xdr_xcall::kRcOk) return bad(RcWhy(rc));
  if (spec.hits && !hook_why->empty()) return bad("hits: " + *hook_why);
  Watch w;
  w.spec = spec;
  w.until = NowS() + spec.ttl_s;
  w.next_poll = NowS() + spec.poll_ms / 1000.0;
  w.next_scan = NowS() + 1.0;
  w.squad_sensor = out->sensor;
  w.last_alive = out->squad_found ? out->alive : -1;
  std::string units;
  int local = 0;
  for (const Reading& r : out->rows) {
    UnitState u;
    u.node = r.node;
    u.actor = r.actor;
    u.object = r.object;
    u.vo = r.vo;
    u.seen = true;
    u.vtag = r.vtag;
    u.flags = r.flags;
    if (r.vit) {
      u.health = r.v.health;
      u.shield = r.v.has_shield ? r.v.shield : NAN;
      u.dead = r.v.dead || (r.v.has_health && r.v.health <= 0);
      for (size_t i = 0; i < spec.thresholds.size(); ++i) {   // thresholds already passed count as fired
        if (std::isfinite(u.health) && u.health <= spec.thresholds[i]) u.fired_h.insert(int(i));
        if (std::isfinite(u.shield) && u.shield <= spec.thresholds[i]) u.fired_s.insert(int(i));
      }
    }
    if (r.flags & 0x00080000u) ++local;
    w.units[r.node] = u;
    if (units.size() < 3000) {
      units += fmt::format("{}{{\"node\":\"{:08X}\",\"health\":{},\"health_max\":{},\"shield\":{},\"dead\":{},\"local\":{},\"flags\":\"{:08X}\"}}",
                           units.empty() ? "" : ",", r.node, F(r.vit ? r.v.health : NAN), r.vit ? fmt::format("{:.1f}", r.v.health_max) : "null",
                           F(r.vit && r.v.has_shield ? r.v.shield : NAN), u.dead ? "true" : "false",
                           (r.flags & 0x00080000u) ? "true" : "false", r.flags);
    }
  }
  {
    std::lock_guard<std::mutex> lock(g_w_mu);
    g_watches[spec.id] = std::move(w);
    g_watching.store(true);
  }
  Log(fmt::format("unit_watch req={} id={} squad={} nodes={} found={} units={} local={} thresholds={} shield={} ttl_s={:.0f} hits={}{}", req,
                  spec.id, KeyJson(spec), spec.nodes.size(), out->squad_found ? "true" : "false", out->rows.size(), local,
                  spec.thresholds.size(), spec.shield ? "true" : "false", spec.ttl_s, spec.hits ? "true" : "false",
                  spec.hits_only ? " (hits only)" : ""));
  return fmt::format("{{\"reply\":\"unit_watch\",\"req\":{},\"ok\":true,\"id\":\"{}\",\"squad\":{},\"squad_found\":{},\"alive\":{},\"units\":[{}],"
                     "\"local\":{},\"poll_ms\":{},\"ttl_s\":{:.0f},\"hits\":{},\"hits_only\":{},\"local_id\":\"{:016X}\"}}\n",
                     req, Esc(spec.id), KeyJson(spec), out->squad_found ? "true" : "false", out->alive, units, local, spec.poll_ms, spec.ttl_s,
                     spec.hits ? "true" : "false", spec.hits_only ? "true" : "false", *local_id);
}

std::string NetopsUnwatch(long long req, const std::string& id) {
  size_t n = 0;
  {
    std::lock_guard<std::mutex> lock(g_w_mu);
    if (id == "*") {
      n = g_watches.size();
      g_watches.clear();
    } else {
      n = g_watches.erase(id);
    }
    g_watching.store(!g_watches.empty());
  }
  Log(fmt::format("unit_unwatch req={} id={} removed={}", req, id, n));
  return fmt::format("{{\"reply\":\"unit_unwatch\",\"req\":{},\"ok\":true,\"id\":\"{}\",\"removed\":{}}}\n", req, Esc(id), n);
}

// ---- XeniaDestiny (NETOPS-2): unit_set ----------------------------------------------------------------------------------------------
namespace {
std::mutex g_rate_mu;
double g_set_times[10] = {-1e9, -1e9, -1e9, -1e9, -1e9, -1e9, -1e9, -1e9, -1e9, -1e9};
int g_set_next = 0;

// the live vitality components with this definition tag (an immunity on a definition covers all of them)
int CountWithTag(G& g, uint32_t tag) {
  uint32_t base = 0, stride = 0, cap = 0, mask = 0;
  if (!g.U32(kObjects + 8, &base) || !g.U32(kObjects + 0xC, &stride) || !g.U32(kObjects + 0x10, &cap) || !g.U32(kObjects + 0x24, &mask)) return -1;
  if (stride < 0x18 || stride > 0x40 || cap == 0 || cap > 0x4000 || !g.Readable(base, cap * stride)) return -1;
  const uint8_t* arr = g.P(base);
  int n = 0;
  for (uint32_t i = 0; i < cap; ++i) {
    const uint8_t* rec = arr + size_t(i) * stride;
    if (xe::load_and_swap<uint32_t>(rec) == 0) continue;
    const uint32_t o = (base + i * stride) - (xe::load_and_swap<uint32_t>(rec + 8) & mask);
    if (!g.Readable(o, 0x20)) continue;
    const uint8_t* hdr = g.P(o);
    if (xe::load_and_swap<uint32_t>(hdr + 8) == kVitalityType && xe::load_and_swap<uint32_t>(hdr) == tag) ++n;
  }
  return n;
}

// health / shield summary of a definition read (the watch's rules: the first kind-0 row, kinds 1-2 summed)
void Summary(const VitDef& vd, double* h, double* hmax, double* sh, bool* immune) {
  *h = NAN;
  *hmax = NAN;
  *sh = NAN;
  *immune = false;
  double sv = 0, sm = 0;
  bool any_s = false;
  for (const RowInfo& r : vd.rows) {
    if (r.kind == 0 && !std::isfinite(*h)) {
      *h = r.frac;
      *hmax = r.max;
      *immune = g_row_edits.count(r.addr) != 0;
    }
    if ((r.kind == 1 || r.kind == 2) && std::isfinite(r.frac)) {
      any_s = true;
      sv += r.frac * r.max;
      sm += r.max;
    }
  }
  if (any_s) *sh = sm > 0 ? sv / sm : 0;
}

std::string UnitJson(uint32_t node, const VitDef& vd) {
  double h, hm, s;
  bool im;
  Summary(vd, &h, &hm, &s, &im);
  std::string rows;
  for (const RowInfo& r : vd.rows) {
    rows += fmt::format("{}{{\"i\":{},\"name\":\"{:08X}\",\"kind\":{},\"frac\":{},\"max\":{:.1f},\"scale\":{:.3f},\"filters\":{}}}", rows.empty() ? "" : ",",
                        r.index, r.name, r.kind, F(r.frac), r.max, r.def_scale, r.nflt);
  }
  return fmt::format("{{\"node\":\"{:08X}\",\"tag\":\"{:08X}\",\"health\":{},\"health_max\":{},\"shield\":{},\"immune\":{},\"dead\":{},\"rows\":[{}]}}",
                     node, vd.tag, F(h), std::isfinite(hm) ? fmt::format("{:.1f}", hm) : "null", F(s), im ? "true" : "false",
                     vd.dead ? "true" : "false", rows);
}

struct SetOut {
  bool found = false;
  int units = 0;
  std::string json;     // the units array
  std::vector<std::string> errors;
};

}  // namespace

std::string NetopsUnitSet(long long req, const UnitSetSpec& in) {
  auto bad = [&](const std::string& why) {
    Log(fmt::format("unit_set req={} refused: {}", req, why));
    return fmt::format("{{\"reply\":\"unit_set\",\"req\":{},\"ok\":false,\"why\":\"{}\"}}\n", req, Esc(why));
  };
  if (!in.by_squad && in.nodes.empty()) return bad("no_target (squad or nodes)");
  if (in.nodes.size() > kMaxUnitsPerWatch) return bad("too_many_nodes (32)");
  if (in.by_squad && (in.type < 0 || in.type >= 64 || in.index < 0 || in.index > 0x7FFF)) return bad("bad_squad_key");
  if (in.immune < -1 || in.immune > 1) return bad("bad immune");
  uint32_t mask = 0;
  if (in.except_types.size() > 8) return bad("too many except types (8)");
  for (int t : in.except_types) {
    if (t < 0 || t > 31) return bad("except types are 0..31");
    mask |= 1u << t;
  }
  std::vector<int> kinds = in.kinds.empty() ? std::vector<int>{0, 1, 2} : in.kinds;
  if (kinds.size() > 8) return bad("too many kinds");
  for (int k : kinds) {
    if (k < 0 || k > 7) return bad("kinds are 0..7");
  }
  if (std::isfinite(in.health_scale) && (in.health_scale < 0.05 || in.health_scale > 20)) return bad("health_scale is 0.05..20");
  if (!std::isnan(in.health_scale) && !std::isfinite(in.health_scale)) return bad("health_scale");
  if (!std::isnan(in.health) && !(in.health >= 0.01 && in.health <= 1.0)) return bad("health is a fraction 0.01..1 (kill_player / FN_OBJECT_KILL kill)");
  if (!std::isnan(in.shield) && !(in.shield >= 0.0 && in.shield <= 1.0)) return bad("shield is a fraction 0..1");
  if (in.immune < 0 && std::isnan(in.health_scale) && std::isnan(in.health) && std::isnan(in.shield) && !in.stagger && !in.restore) {
    return bad("nothing to do (immune, health_scale, health, shield, stagger, restore)");
  }
  {
    std::lock_guard<std::mutex> lock(g_rate_mu);
    const double now = NowS();
    if (now - g_set_times[g_set_next] < 1.0) return bad("rate_limited (10 per second)");
    g_set_times[g_set_next] = now;
    g_set_next = (g_set_next + 1) % 10;
  }
  Emulator* emu = CurrentEmulator();
  if (!emu || !emu->memory()) return bad("no_emulator");
  uint32_t src_rc = 0, sbase = 0, ssize = 0;
  xdr_xcall::GetScratch(&src_rc, &sbase, &ssize);
  if (src_rc != xdr_xcall::kRcOk || ssize < kSetArea + kScratchTail) return bad(RcWhy(xdr_xcall::kRcDisabled));
  const uint32_t area = sbase + ssize - kSetArea;
  Memory* memory = emu->memory();
  WatchSpec ws;
  ws.by_squad = in.by_squad;
  ws.bundle = in.bundle;
  ws.type = in.type;
  ws.index = in.index;
  ws.nodes = in.nodes;
  auto out = std::make_shared<SetOut>();
  const UnitSetSpec spec = in;
  uint32_t rc = SafeWork([memory, ws, out, spec, mask, kinds, area]() {
    G g{memory};
    PollOut po;
    std::map<uint32_t, uint32_t> known;
    PollWatch(g, ws, 0, &known, true, {}, &po);
    out->found = ws.by_squad ? po.squad_found : true;
    std::lock_guard<std::mutex> lock(g_set_mu);
    std::set<uint32_t> tags_done;
    std::map<uint32_t, int> shared;
    for (const Reading& r : po.rows) {
      if (!r.vit || !r.vo) continue;
      VitDef vd = ReadRows(g, r.vo);
      if (!vd.ok) continue;
      ++out->units;
      const std::string before = UnitJson(r.node, vd);
      std::vector<std::string> done, why;
      auto note = [&](const std::string& what, const std::string& err) {
        if (err.empty()) {
          done.push_back(what);
        } else {
          why.push_back(what + ": " + err);
        }
      };
      const bool first_of_tag = tags_done.insert(vd.tag).second;
      if (first_of_tag) shared[vd.tag] = CountWithTag(g, vd.tag);
      if (spec.restore && first_of_tag) {
        for (const RowInfo& row : vd.rows) {
          if (g_row_edits.count(row.addr)) note(fmt::format("restore row {}", row.index), RowImmune(g, memory, vd.tag, row, false, 0));
        }
      }
      if (spec.restore && g_scale_edits.count(r.vo)) note("restore health_scale", ScaleSet(g, memory, r.vo, vd, 1.0));
      if (spec.immune >= 0 && first_of_tag) {
        int n = 0;
        for (const RowInfo& row : vd.rows) {
          if (std::find(kinds.begin(), kinds.end(), row.kind) == kinds.end()) continue;
          const std::string e = RowImmune(g, memory, vd.tag, row, spec.immune == 1, mask);
          if (!e.empty()) why.push_back(fmt::format("immune row {}: {}", row.index, e));
          ++n;
        }
        done.push_back(fmt::format("immune {} ({} rows{})", spec.immune == 1 ? "on" : "off", n,
                                   spec.immune == 1 && mask ? fmt::format(", except mask {:08X}", mask) : std::string()));
      }
      if (std::isfinite(spec.health_scale)) note(fmt::format("health_scale {:.3f}", spec.health_scale), ScaleSet(g, memory, r.vo, vd, spec.health_scale));
      if (std::isfinite(spec.health) || std::isfinite(spec.shield) || spec.stagger) {
        VitDef v2 = ReadRows(g, r.vo);   // after a scale change: the new maxima
        if (std::isfinite(spec.health)) {
          const RowInfo* hr = nullptr;
          for (const RowInfo& row : v2.rows) {
            if (row.kind == 0) {
              hr = &row;
              break;
            }
          }
          note(fmt::format("health {:.3f}", spec.health), hr ? VitalitySet(g, memory, r.vo, *hr, spec.health, area) : "no health row");
        }
        if (std::isfinite(spec.shield)) {
          int n = 0;
          for (const RowInfo& row : v2.rows) {
            if (row.kind != 1 && row.kind != 2) continue;
            note(fmt::format("shield row {} {:.3f}", row.index, spec.shield), VitalitySet(g, memory, r.vo, row, spec.shield, area));
            ++n;
          }
          if (!n) why.push_back("shield: no shield row (kind 1 / 2) on this unit");
        }
        if (spec.stagger) {
          const RowInfo* sr = nullptr;
          for (const RowInfo& row : v2.rows) {
            if (spec.stagger_row ? row.name == spec.stagger_row : (row.kind == 3 && (!sr || row.base < sr->base))) sr = &row;
          }
          note(fmt::format("stagger row {}", sr ? sr->index : -1), sr ? VitalitySet(g, memory, r.vo, *sr, 0.0, area) : "no stagger row");
        }
      }
      VitDef after = ReadRows(g, r.vo);
      std::string d, w;
      for (auto& s : done) d += fmt::format("{}\"{}\"", d.empty() ? "" : ",", Esc(s));
      for (auto& s : why) w += fmt::format("{}\"{}\"", w.empty() ? "" : ",", Esc(s));
      for (auto& s : why) out->errors.push_back(s);
      if (out->json.size() < 6000) {
        out->json += fmt::format("{}{{\"node\":\"{:08X}\",\"local\":{},\"shared\":{},\"done\":[{}],\"failed\":[{}],\"before\":{},\"after\":{}}}",
                                 out->json.empty() ? "" : ",", r.node, (r.flags & 0x00080000u) ? "true" : "false", shared[vd.tag], d, w, before,
                                 after.ok ? UnitJson(r.node, after) : "null");
      }
    }
  });
  if (rc != xdr_xcall::kRcOk) return bad(RcWhy(rc));
  const bool ok = out->units > 0 && out->errors.empty();
  std::string why = out->units == 0 ? (out->found ? "no unit with a vitality component" : "squad not found here") : "";
  if (!out->errors.empty()) why = out->errors[0];
  const int n = g_set_log.fetch_add(1);
  if (n < 100) {
    Log(fmt::format("unit_set req={} ok={} units={} immune={} except={:08X} scale={} health={} shield={} stagger={} restore={} why={}", req,
                    ok ? "true" : "false", out->units, spec.immune, mask, F(spec.health_scale), F(spec.health), F(spec.shield),
                    spec.stagger ? 1 : 0, spec.restore ? 1 : 0, why));
  }
  return fmt::format("{{\"reply\":\"unit_set\",\"req\":{},\"ok\":{},\"why\":\"{}\",\"squad_found\":{},\"units\":[{}]}}\n", req, ok ? "true" : "false",
                     Esc(why), out->found ? "true" : "false", out->json);
}

// XeniaDestiny (NETOPS-2): also while the hit hook is still in place (the next tick removes it)
bool NetopsWatching() { return g_watching.load(std::memory_order_relaxed) || g_hook_on.load(std::memory_order_relaxed); }

void NetopsReset() {
  {
    std::lock_guard<std::mutex> lock(g_w_mu);
    if (!g_watches.empty()) Log(fmt::format("link closed: {} watches end", g_watches.size()));
    g_watches.clear();
    g_watching.store(false);
  }
  // XeniaDestiny (NETOPS-2): a server that is gone cannot end an immunity: every definition / scale change is undone, the hook removed
  bool any = false;
  {
    std::lock_guard<std::mutex> lock(g_set_mu);
    any = g_hook || !g_row_edits.empty() || !g_scale_edits.empty();
  }
  Emulator* emu = CurrentEmulator();
  if (!any || !emu || !emu->memory()) return;
  Memory* memory = emu->memory();
  SafeWork([memory]() {
    G g{memory};
    std::lock_guard<std::mutex> lock(g_set_mu);
    HookRemove(g, memory);
    int rows = 0, scales = 0;
    const auto edits = g_row_edits;
    for (const auto& kv : edits) {
      RowInfo r;
      r.addr = kv.first;
      if (RowImmune(g, memory, kv.second.tag, r, false, 0).empty()) ++rows;
    }
    g_row_edits.clear();
    const auto sc = g_scale_edits;
    for (const auto& kv : sc) {
      uint32_t cur = 0;
      if (g.U32(kv.first + kObjScale, &cur) && cur == kv.second.written && WU32(memory, kv.first + kObjScale, kv.second.orig)) ++scales;
    }
    g_scale_edits.clear();
    Log(fmt::format("link closed: {} immunity rows and {} health scales restored", rows, scales));
  });
}

void NetopsTick(const std::function<bool(const std::string&)>& send) {
  Emulator* emu = CurrentEmulator();
  if (!emu || !emu->memory()) return;
  Memory* memory = emu->memory();
  const double now = NowS();
  std::vector<std::string> ev;
  // the due watches (copied out: the safe-point work must not hold the lock)
  struct Due {
    std::string id;
    WatchSpec spec;
    uint32_t sensor;
    std::map<uint32_t, uint32_t> known;
    bool scan;
    std::set<uint32_t> extra;   // seen units not yet gone
  };
  std::vector<Due> due;
  {
    std::lock_guard<std::mutex> lock(g_w_mu);
    for (auto it = g_watches.begin(); it != g_watches.end();) {
      Watch& w = it->second;
      if (now >= w.until) {
        ev.push_back(fmt::format("{{\"event\":\"unit_watch\",\"id\":\"{}\",\"squad\":{},\"kind\":\"expired\",\"t\":{:.3f}}}\n", Esc(w.spec.id),
                                 KeyJson(w.spec), now));
        it = g_watches.erase(it);
        continue;
      }
      if (now >= w.next_poll) {
        Due d{it->first, w.spec, w.squad_sensor, {}, now >= w.next_scan, {}};
        for (auto& u : w.units) {
          if (u.second.vo) d.known[u.first] = u.second.vo;
          if (w.spec.by_squad && !u.second.gone) d.extra.insert(u.first);
        }
        due.push_back(std::move(d));
        w.next_poll = now + w.spec.poll_ms / 1000.0;
      }
      ++it;
    }
    g_watching.store(!g_watches.empty());
  }
  if (!due.empty()) {
    auto outs = std::make_shared<std::vector<PollOut>>(due.size());
    auto dues = std::make_shared<std::vector<Due>>(std::move(due));
    uint32_t rc = SafeWork([memory, outs, dues]() {
      G g{memory};
      for (size_t i = 0; i < dues->size(); ++i) {
        PollWatch(g, (*dues)[i].spec, (*dues)[i].sensor, &(*dues)[i].known, (*dues)[i].scan, (*dues)[i].extra, &(*outs)[i]);
      }
    });
    if (rc == xdr_xcall::kRcOk) {
      std::lock_guard<std::mutex> lock(g_w_mu);
      for (size_t i = 0; i < dues->size(); ++i) {
        auto it = g_watches.find((*dues)[i].id);
        if (it == g_watches.end()) continue;
        Watch& w = it->second;
        const PollOut& po = (*outs)[i];
        const size_t ev0 = ev.size();
        bool missing_vit = false;
        if (w.spec.by_squad) w.squad_sensor = po.sensor;
        std::set<uint32_t> listed;
        for (const Reading& r : po.rows) {
          if (r.listed) listed.insert(r.node);
          if (!r.listed && (!r.vit || !w.units.count(r.node))) continue;   // left the list and its component is gone: below
          UnitState& u = w.units[r.node];
          if (!u.seen) {   // a unit that appeared after the arm: its current fractions are the start (thresholds below them count as passed)
            u.seen = true;
            u.node = r.node;
            u.actor = r.actor;
            u.object = r.object;
            if (r.vit) {
              u.health = r.v.health;
              u.shield = r.v.has_shield ? r.v.shield : NAN;
              for (size_t k = 0; k < w.spec.thresholds.size(); ++k) {
                if (std::isfinite(u.health) && u.health <= w.spec.thresholds[k]) u.fired_h.insert(int(k));
                if (std::isfinite(u.shield) && u.shield <= w.spec.thresholds[k]) u.fired_s.insert(int(k));
              }
            }
            ev.push_back(UnitEvent(w, r, "seen", r.vit ? r.v.health : NAN, NAN, ""));
          }
          u.gone = false;
          if (r.listed) u.missing_since = -1;
          if (!r.vit) {
            missing_vit = true;
            if (u.vo && !u.dead) {   // the component is gone: the unit died and was cleaned up, or it moved away
              u.vo = 0;
            }
            continue;
          }
          u.vo = r.vo;
          u.vtag = r.vtag;
          u.flags = r.flags;
          const double h = r.v.health;
          const double s = r.v.has_shield ? r.v.shield : NAN;
          if (r.v.has_health) Cross(w, r, "health", u.health, h, &u.fired_h, &ev);
          if (w.spec.shield && r.v.has_shield) Cross(w, r, "shield", u.shield, s, &u.fired_s, &ev);
          const bool dead = r.v.dead || (r.v.has_health && h <= 0);
          if (dead && !u.dead) ev.push_back(UnitEvent(w, r, "death", h, NAN, ""));
          u.dead = dead;
          u.health = h;
          u.shield = s;
        }
        if (w.spec.by_squad && po.squad_found) {
          for (auto& u : w.units) {
            if (!listed.count(u.first) && !u.second.gone) {
              Reading r;
              r.node = u.first;
              r.actor = u.second.actor;
              r.object = u.second.object;
              if (u.second.dead) {
                u.second.gone = true;
                ev.push_back(UnitEvent(w, r, "gone", NAN, NAN, ""));
                continue;
              }
              // its component is gone too (the game removed the unit right after it died): a drop of the squad's alive count
              // within kGoneWindowS of its leaving the list is its death; no drop by then = it left alive (despawned / a transfer)
              if (u.second.missing_since < 0) {
                u.second.missing_since = now;
                u.second.alive_before = w.last_alive;
                continue;
              }
              if (u.second.alive_before >= 0 && po.alive >= 0 && po.alive < u.second.alive_before) {
                ev.push_back(UnitEvent(w, r, "death", 0.0, NAN, "inferred"));
                u.second.dead = true;
                u.second.gone = true;
                for (auto& o : w.units) {   // one drop accounts for one unit
                  if (o.first != u.first && o.second.missing_since >= 0 && !o.second.gone) o.second.alive_before -= 1;
                }
                ev.push_back(UnitEvent(w, r, "gone", NAN, NAN, ""));
              } else if (now - u.second.missing_since >= kGoneWindowS) {
                u.second.gone = true;
                ev.push_back(UnitEvent(w, r, "gone_alive", NAN, NAN, ""));
              }
            }
          }
        }
        if (w.spec.hits_only) ev.resize(ev0);   // XeniaDestiny (NETOPS-2): a hits-only watch reports nothing else
        if (po.squad_found) w.last_alive = po.alive;
        if ((*dues)[i].scan || !missing_vit) w.next_scan = NowS() + 1.0;   // a rescan at most once a second while one is missing
        w.events += int(ev.size() - ev0);
        if (w.events > kMaxEventsPerWatch) {
          ev.push_back(fmt::format("{{\"event\":\"unit_watch\",\"id\":\"{}\",\"kind\":\"ended\",\"why\":\"event cap\"}}\n", Esc(w.spec.id)));
          g_watches.erase(it);
        }
      }
      g_watching.store(!g_watches.empty());
    }
  }
  // XeniaDestiny (NETOPS-2): the hits on watched units: the damage_scale hook's ring, read at the safe point while a watch with hits is
  // armed; the hook is removed when the last one ends. One relaxed load when nothing asks for hits.
  {
    std::vector<uint32_t> tags;
    std::map<uint32_t, uint32_t> vo_tag;   // vo -> its definition tag
    bool any = false;
    {
      std::lock_guard<std::mutex> lock(g_w_mu);
      for (auto& kv : g_watches) {
        if (!kv.second.spec.hits) continue;
        any = true;
        for (auto& u : kv.second.units) {
          if (!u.second.vtag || !u.second.vo || u.second.gone) continue;
          vo_tag[u.second.vo] = u.second.vtag;
          if (std::find(tags.begin(), tags.end(), u.second.vtag) == tags.end() && tags.size() < kMaxHitTags) tags.push_back(u.second.vtag);
        }
      }
    }
    if (any || g_hook_on.load(std::memory_order_relaxed)) {
      uint32_t hsb = 0, hss = 0, hrc = 0;
      xdr_xcall::GetScratch(&hrc, &hsb, &hss);
      const uint32_t id_out = (hrc == xdr_xcall::kRcOk && hss >= kSetArea) ? hsb + hss - kSetArea + 0x5F0 : 0;
      auto recs = std::make_shared<std::vector<HitRec>>();
      auto lost = std::make_shared<uint32_t>(0);
      auto lid = std::make_shared<uint64_t>(0);
      auto vit = std::make_shared<std::map<uint32_t, std::pair<double, double>>>();
      uint32_t rc = SafeWork([memory, any, tags, vo_tag, recs, lost, lid, vit, id_out]() {
        G g{memory};
        std::lock_guard<std::mutex> lock(g_set_mu);
        if (!any) {
          HookRemove(g, memory);
          return;
        }
        if (!g_hook && !HookInstall(g, memory).empty()) return;
        HookTags(memory, tags);
        HookRead(g, recs.get(), lost.get());
        if (recs->empty()) return;
        if (id_out) *lid = LocalSimId(g, id_out);
        const uint32_t dt = DeathType(g);
        for (const auto& kv : vo_tag) {
          bool used = false;
          for (const HitRec& h : *recs) used = used || h.tag == kv.second;
          if (!used) continue;
          Vit v = ParseVitality(g, kv.first, dt);
          if (v.ok && v.has_health) (*vit)[kv.first] = {v.health, v.health_max};
        }
      });
      if (rc == xdr_xcall::kRcOk && (!recs->empty() || *lost)) {
        std::lock_guard<std::mutex> lock(g_w_mu);
        for (auto& kv : g_watches) {
          Watch& w = kv.second;
          if (!w.spec.hits) continue;
          if (now - w.hit_window >= 1.0) {
            if (w.hits_dropped) {
              ev.push_back(fmt::format("{{\"event\":\"unit_watch\",\"id\":\"{}\",\"squad\":{},\"kind\":\"hits_dropped\",\"n\":{},\"t\":{:.3f}}}\n",
                                       Esc(w.spec.id), KeyJson(w.spec), w.hits_dropped, now));
            }
            w.hit_window = now;
            w.hit_events = 0;
            w.hits_dropped = 0;
          }
          // the units per tag, their health now and the amount lost since the last read
          std::map<uint32_t, std::vector<UnitState*>> by_tag;
          for (auto& u : w.units) {
            if (u.second.vtag && !u.second.gone) by_tag[u.second.vtag].push_back(&u.second);
          }
          for (auto& bt : by_tag) {
            int n = 0;
            for (const HitRec& h : *recs) n += h.tag == bt.first;
            if (!n) continue;
            UnitState* who = bt.second.size() == 1 ? bt.second[0] : nullptr;
            std::vector<UnitState*> dropped;
            double cur_frac = NAN, cur_max = NAN;   // several units with one tag: the one whose health fell takes the hits
            for (UnitState* u : bt.second) {
              auto it = vit->find(u->vo);
              if (it == vit->end()) continue;
              const double abs_now = it->second.first * it->second.second;
              if (std::isfinite(u->hit_abs) && abs_now < u->hit_abs - 1e-3) dropped.push_back(u);
              u->hit_abs = abs_now;
            }
            if (!who && dropped.size() == 1) who = dropped[0];
            if (who) {
              auto it = vit->find(who->vo);
              if (it != vit->end()) {
                cur_frac = it->second.first;
                cur_max = it->second.second;
              }
            }
            for (const HitRec& h : *recs) {
              if (h.tag != bt.first) continue;
              if (w.hit_events >= 20) {
                ++w.hits_dropped;
                continue;
              }
              ++w.hit_events;
              ev.push_back(fmt::format(
                  "{{\"event\":\"unit_watch\",\"id\":\"{}\",\"squad\":{},\"kind\":\"hit\",\"node\":\"{:08X}\",\"object\":\"{:08X}\",\"shared\":{},"
                  "\"type\":{},\"damage\":\"{:08X}\",\"attacker\":\"{:016X}\",\"attacker_obj\":\"{:08X}\",\"attacker_local\":{},\"local_id\":\"{:016X}\","
                  "\"flags\":[\"{:08X}\",\"{:08X}\",\"{:08X}\",\"{:08X}\"],\"info20\":\"{:08X}\",\"row_scale\":{:.3f},\"health\":{},\"health_max\":{},"
                  "\"window_hits\":{},\"seq\":{},\"lost\":{},\"local\":{},\"t\":{:.3f}}}\n",
                  Esc(w.spec.id), KeyJson(w.spec), who ? who->node : 0, who ? who->object : 0, int(bt.second.size()), h.type, h.info0, h.attacker,
                  h.attacker_obj, (*lid && h.attacker == *lid) ? "true" : "false", *lid, h.flags[0], h.flags[1], h.flags[2], h.flags[3], h.info20,
                  h.row_default, F(cur_frac), std::isfinite(cur_max) ? fmt::format("{:.1f}", cur_max) : "null", n, h.seq, *lost,
                  who ? ((who->flags & 0x00080000u) ? "true" : "false") : "null", now));
            }
          }
        }
      }
    }
  }
  for (const std::string& line : ev) {
    send(line);
    Log(line.substr(0, std::min<size_t>(line.size() - 1, 400)));
  }
}

}  // namespace xdr_notice
}  // namespace xe
