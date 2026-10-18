/**
 * XeniaDestiny (PT2-A follow-up): the player's position for the notice channel. The server asks for it ("where") and asks for a
 * teleport to a point ("teleport"); both run on the game thread at the xcall safe point (xdr_xcall::SubmitWork), as the PINE
 * teleport of tools/xops/teleport.py does (one write of node+0x90 and node+0xB0 together). Narrow on purpose: a read of the local
 * player's position and a move of the local player to an XYZ point (at most 500 m away, the NODE_POSITION_RANGE guard). No other
 * memory access, no facing (yaw is not mapped: W2-17).
 */
#ifndef XENIA_XDR_NOTICE_PLAYER_H_
#define XENIA_XDR_NOTICE_PLAYER_H_

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace xe {
class Emulator;
namespace xdr_notice {

struct Vec3 {
  double x = 0, y = 0, z = 0;
};

struct WhereResult {
  bool ok = false;
  std::string why;
  Vec3 pos;
  uint32_t datum = 0;
  int controller = -1;
  std::string check;  // PT5-F: the camera cross-check of the chain: agree | third_person | unchecked (a stale read is ok = false)
};

struct TeleportResult {
  bool ok = false;
  std::string why;
  Vec3 before, after;
  double distance = 0;  // metres from the position before the first write to the target
  int tries = 0;
  uint32_t rc = 0;      // the safe point's return code of the last write
};

// Set once by the emulator window (the notice feature only).
void SetEmulator(Emulator* emulator);
// XeniaDestiny (SA2): the emulator SetEmulator stored (nullptr before), for xdr_fireteam.cc.
Emulator* CurrentEmulator();
// Reads the local player's position at a safe point (blocks up to ~2 s; the caller is the notice client thread).
WhereResult Where();
// Moves the local player to `target`, refused beyond max_m metres. Verifies the position held (a snap-back retries, 3 writes at most).
TeleportResult Teleport(const Vec3& target, double max_m);

// XeniaDestiny (PT5-E1b): the local player's position as the last safe-point read saw it (Where: the server polls it every 0.4 s
// while beacons are on), for the marker distances; no guest memory access (callable on the UI thread every frame). false when no
// read succeeded in the last 3 s.
bool PlayerPositionNow(Vec3* out);

// PT5-E1b: the Ghost light box table (research/playtest/pt5_b/make_ghost_light_v2.py: TAB = count u32 BE, then 6 f32 BE per box,
// [x0, y0, z0, x1, y1, z1] with min < max, at most kGhostLightMaxBoxes). Written at the xcall safe point: count 0 first, then the
// boxes, then the count; read back to verify. Refused: an address outside [kGhostLightTab, kGhostLightEnd), more boxes than the
// table holds, a box that is not six finite numbers in min < max order, no safe point.
constexpr uint32_t kGhostLightTab = 0x83702B00u;
constexpr uint32_t kGhostLightEnd = 0x83703000u;
constexpr size_t kGhostLightMaxBoxes = 52;
struct GhostResult {
  bool ok = false;
  std::string why;
  uint32_t count = 0;
  bool verified = false;   // the count and the first box read back as written
};
GhostResult SetGhostBoxes(const std::vector<std::array<double, 6>>& boxes, uint32_t addr);

// PT5-E1b: the game's camera (research/playtest/pt5_e1a/CAMERA.md): G = *(u32 BE)0x835BA060; eye = 3 f32 at G+0x0C; forward at
// G+0x44; up at G+0x50; hfov (radians) at G+0x2E0. Read on the caller's (UI) thread every frame; G is checked through Resolve / QueryProtect
// when it changes and at most once a second, and the vectors are rejected unless finite and about unit length.
struct CameraState {
  bool ok = false;
  double eye[3] = {0, 0, 0};
  double fwd[3] = {0, 0, 1};
  double up[3] = {0, 1, 0};
  double hfov = 0;   // radians
};
bool ReadCameraState(CameraState* out);

}  // namespace xdr_notice
}  // namespace xe

#endif  // XENIA_XDR_NOTICE_PLAYER_H_
