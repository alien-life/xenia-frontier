/**
 * XeniaDestiny (PT2-A follow-up): the player's position for the notice channel. The server asks for it ("where") and asks for a
 * teleport to a point ("teleport"); both run on the game thread at the xcall safe point (xdr_xcall::SubmitWork), as the PINE
 * teleport of tools/xops/teleport.py does (one write of node+0x90 and node+0xB0 together). Narrow on purpose: a read of the local
 * player's position and a move of the local player to an XYZ point (at most 500 m away, the NODE_POSITION_RANGE guard). No other
 * memory access, no facing (yaw is not mapped: W2-17).
 */
#ifndef XENIA_XDR_NOTICE_PLAYER_H_
#define XENIA_XDR_NOTICE_PLAYER_H_

#include <cstdint>
#include <string>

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
// Reads the local player's position at a safe point (blocks up to ~2 s; the caller is the notice client thread).
WhereResult Where();
// Moves the local player to `target`, refused beyond max_m metres. Verifies the position held (a snap-back retries, 3 writes at most).
TeleportResult Teleport(const Vec3& target, double max_m);

}  // namespace xdr_notice
}  // namespace xe

#endif  // XENIA_XDR_NOTICE_PLAYER_H_
