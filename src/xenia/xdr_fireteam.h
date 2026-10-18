/**
 * XeniaDestiny (SA2, research/admin/NOTES_SA2.md): the notice op "fireteam". The server (admin layer) asks THIS console, the fireteam
 * leader's, to run the title's own Promote to Leader on a member; the console's fireteam can be read too.
 *
 *   server -> Xenia  {"type":"fireteam","op":"promote","xuid":"<16 hex>","req":n}
 *                    {"type":"fireteam","op":"state","req":n}               (the console's fireteam: leader, members)
 *                    {"type":"fireteam","op":"watch","on":true|false,"req":n}  (an "event" line when the fireteam / leader changes)
 *   Xenia -> server  {"reply":"fireteam","req":n,"op":"...","ok":true|false,"why":"...", ...}
 *                    {"event":"fireteam","leader":"<xuid>","members":["<xuid>",...]}   (only while watching)
 *
 * The title's facts (360 build 41375, NOTES_SA2): the fireteam is network session 0 (manager *0x8353A740, slot +8 + 0x11B08 * i,
 * session = slot + 8 + 0x8D80 * *(slot)); its membership is at session+0x10: +0x18 update number (-1 = none), +0x1C the LEADER's peer,
 * +0x20 the host's peer, +0x5D14 the local peer, +0x7FA0 the session state (4-9 established), +0x1D04 the player mask, players at
 * +0x1D08 (0xE0 each, 20 at most: +0x48 u64 XUID, +0xC peer, +0x20 the gamertag in UTF-16; +4 is a
 * per-player id that is NOT the XUID - live set sa2b). The roster's Promote to Leader (action 3, 0x82B74400) ends in
 * 0x82BACE88(session 0, player index) = network_session_delegate_leadership, which refuses unless this console is the leader. A
 * console that is not the leader cannot claim it: the host accepts a delegate-leadership message only from the current leader's
 * channel (0x82C1C818).
 *
 * Every guest access runs at the xcall safe point (game thread). Nothing runs until a "fireteam" line arrives.
 */
#ifndef XENIA_XDR_FIRETEAM_H_
#define XENIA_XDR_FIRETEAM_H_

#include <cstdint>
#include <functional>
#include <string>

namespace xe {
namespace xdr_notice {

// One request -> one reply line (with its newline). `xuid_hex` may be empty (state / watch). Blocks the caller (the notice client
// thread) for at most ~5 s (promote waits for the leader change to show in the local membership).
std::string FireteamRequest(const std::string& op, const std::string& xuid_hex, long long req, bool watch_on);

// true after a "watch" with on=true (one relaxed load: the notice read loop calls FireteamTick only then).
bool FireteamWatching();
// Called by the notice read loop while watching: every 2 s a state read; `send` gets an event line when leader / members changed.
void FireteamTick(const std::function<bool(const std::string&)>& send);
// The link closed: watching stops (the server asks again after a reconnect).
void FireteamReset();

}  // namespace xdr_notice
}  // namespace xe

#endif  // XENIA_XDR_FIRETEAM_H_
