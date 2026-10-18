/**
 * XeniaDestiny (PLAN_ROSTER section 3 X, XeniaDestiny/research/mp360/PLAN_ROSTER.md): the in-game Roster.
 *
 *  X1  the online list: every console signed in to the world, from the notice link
 *      ({"type":"roster","v":N,"players":[{"xuid":"0009...","gt":"Alice","state":3,"xnkid":"0011..","rp":"Tower"}]})
 *      or from XDR_ROSTER_FILE (the same JSON object, re-read when its mtime changes). XLiveBase 0x58020
 *      (XFriendsCreateEnumerator) answers it as XONLINE_FRIEND records; without a roster: the old X_E_FAIL.
 *  X2  XInviteSend (XLiveBase 0x50002): {"event":"invite_send","to":["<xuid16>",...],"text":"..."} on the notice
 *      link, or one line appended to XDR_INVITE_OUTBOX when the link is down.
 *  X3  {"type":"invite","xinvite_hex":"<168 hex>"} on the notice link: the 0x54-byte XINVITE_INFO goes to the
 *      invite slot (mp::OfferInvite) and XN_LIVE_INVITE_ACCEPTED is posted; the title takes it through 0x58023.
 *
 * Inert unless the notice link or XDR_ROSTER_FILE is set up. The notice client (xenia-core) and this module
 * (xenia-kernel) do not link each other: the app wires them with SetSender / HandleNoticeLine.
 */
#ifndef XENIA_KERNEL_XAM_XDR_ROSTER_H_
#define XENIA_KERNEL_XAM_XDR_ROSTER_H_

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace xe {
namespace kernel {
namespace xam {
namespace xdr {
namespace roster {

constexpr uint32_t kFriendSize = 0xC4;       // XONLINE_FRIEND
constexpr uint32_t kMaxBuffer = 0x4C90;      // the title refuses a larger *pcbBuffer (100 records)
constexpr uint32_t kDestinyTitleId = 0x415608F8;

struct Player {
  uint64_t xuid = 0;
  std::string gamertag;     // <= 15 characters
  uint32_t state = 0x3;     // XONLINE_FRIENDSTATE: 0x1 online, 0x2 playing, 0x10 joinable
  uint64_t xnkid = 0;       // the player's session id (0: none)
  uint32_t title_id = kDestinyTitleId;
  std::u16string rich;      // rich presence, <= 63 characters
};

// The app's link to the notice client: sends one JSON line (ending in "\n"); false when no link is up.
void SetSender(std::function<bool(const std::string& line)> fn);
// XLiveBaseApp's posters: XN_FRIENDS_PRESENCE_CHANGED on a new roster version, XN_LIVE_INVITE_ACCEPTED on an offered invite.
void SetPosters(std::function<void()> presence_changed, std::function<void()> invite_accepted);
// The caps to add to the notice hello ("roster", "invite_send", "invite").
std::vector<std::string> Caps();
// A notice line the client did not handle itself: "roster" and "invite" are taken here. True when consumed.
bool HandleNoticeLine(const std::string& type, const std::string& line);

// X1: a roster is known (a "roster" line arrived, or XDR_ROSTER_FILE is set). The console's own XUID is not listed.
bool Enabled();
std::vector<Player> Snapshot();
// Parses a roster JSON object (the notice line or the file). false on a malformed object (the old list stays).
bool SetFromJson(const std::string& json);
// One XONLINE_FRIEND (big-endian) into rec[kFriendSize].
void WriteFriend(const Player& p, uint8_t* rec);

// X2: the 0x50002 wire {u32 user, u32 n, n x u64 xuid, u32 cch, cch x UTF-16BE}. false when malformed.
bool ParseInviteWire(const uint8_t* wire, uint32_t len, std::vector<uint64_t>* to, std::u16string* text);
// Sends invite_send for these targets (the link, else XDR_INVITE_OUTBOX). True when it left this process.
bool SendInvite(const std::vector<uint64_t>& to, const std::u16string& text);

// X4 (NOTES_R3 R3-12): XUserFindUsers. The title's wrapper 0x82C77400 sends XMsgInProcessCall(0xFC, 0x58017) first (a
// pre-check, answered with success) and then XMsgStartIORequest(0xFC, 0x5000E, ov, buf, 0x28): buf+0 -> a request header
// {u32 0xA03, ..., +0x18 wire ptr, +0x1C wire length, +0x2C results ptr, +0x30 cbResults}; the wire is little-endian with
// the user count at +0x28 and count x {u64 xuid (LE), char gamertag[16]} from +0x2C. The answer is the native
// FIND_USERS_RESPONSE in the results buffer: {u32 count, u32 ptr -> results+8, count x {u64 xuid (BE), char gamertag[16]}}.
constexpr uint32_t kFindUsersRequestId = 0xA03;
constexpr uint32_t kFindUserInfoSize = 0x18;
// The XUIDs asked for (at most 100). false when malformed.
bool ParseFindUsersWire(const uint8_t* wire, uint32_t len, std::vector<uint64_t>* xuids);
// The gamertag of a listed player ("" when not listed).
std::string GamertagOf(uint64_t xuid);
// Writes the response for the players name_of() knows (others are left out, as Live does for unknown XUIDs) into
// results[cb] at guest address results_guest. Returns the number of users written, or -1 when cb is too small.
int WriteFindUsersResponse(const std::vector<uint64_t>& xuids, const std::function<std::string(uint64_t)>& name_of,
                           uint32_t results_guest, uint8_t* results, uint32_t cb);

// Logs "XDR: roster selftest N checks PASS|FAIL" (XDR_PINE_SELFTEST=1 runs it at boot).
void SelfTest();

}  // namespace roster
}  // namespace xdr
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_XDR_ROSTER_H_
