/**
 * XeniaDestiny: a PINE-compatible memory IPC server inside Xenia (DESIGN_PORT.md
 * 2.3 / 3.4, WP2.3). Not part of upstream Xenia.
 *
 * Speaks RPCS3's PINE wire format (destiny_re/tools/pine.py) on a Unix socket
 * named by XDR_PINE_SOCK, so the PS3 workspace's PINE tools read and write the
 * 360 game's memory. XDR_PINE_SELFTEST=1 runs a self-test at start.
 */

#ifndef XENIA_XDR_PINE_H_
#define XENIA_XDR_PINE_H_

namespace xe {
class Emulator;
namespace xdr_pine {

// Starts the server when XDR_PINE_SOCK is set (after memory initialisation).
void StartFromEnv(Emulator* emulator);
// Stops the server and removes the socket (before memory is torn down).
void Stop();

}  // namespace xdr_pine
}  // namespace xe

#endif  // XENIA_XDR_PINE_H_
