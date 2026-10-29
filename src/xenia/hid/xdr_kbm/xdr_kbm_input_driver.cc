/**
 * XeniaDestiny (KBM, XeniaDestiny/research/kbm/PLAN_KBM.md): the mouse-and-keyboard input driver; see xdr_kbm_input_driver.h.
 */

#include "xenia/hid/xdr_kbm/xdr_kbm_input_driver.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>

#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/memory.h"
#include "xenia/hid/input_system.h"
#include "xenia/hid/xdr_kbm/xdr_kbm_hid.h"
#include "xenia/ui/window.h"
#include "xenia/ui/windowed_app_context.h"

DEFINE_bool(xdr_kbm, false,
            "XeniaDestiny: mouse and keyboard (research/kbm/PLAN_KBM.md). Needs --hid=any; mouse look without aim assist needs the "
            "patch file patches/game/kbm_look.json. Click into the window to capture the mouse, F9 releases / captures it.",
            "HID");
DEFINE_double(xdr_kbm_sens, 0.04, "XeniaDestiny KBM: mouse look, degrees per mouse count at --xdr_kbm_fov_ref.", "HID");
DEFINE_bool(xdr_kbm_invert_y, false, "XeniaDestiny KBM: invert the mouse's vertical look.", "HID");
DEFINE_bool(xdr_kbm_fov_scale, true,
            "XeniaDestiny KBM: scale the mouse with the zoom (aiming down sights, scopes) so a count moves the picture the same "
            "distance on screen.",
            "HID");
DEFINE_double(xdr_kbm_fov_ref, 105.0,
              "XeniaDestiny KBM: the horizontal FOV in degrees at which --xdr_kbm_sens applies unscaled (the play default is 105).",
              "HID");
DEFINE_double(xdr_kbm_ads_mult, 1.0, "XeniaDestiny KBM: an extra sensitivity multiplier while zoomed in.", "HID");
DEFINE_double(xdr_kbm_menu_counts, 18.0,
              "XeniaDestiny KBM: mouse counts per frame that push the left stick fully (the menu fallback while no game cursor "
              "is published - patch kbm_menu_cursor - and the right stick without the look patch).",
              "HID");
DEFINE_double(xdr_kbm_menu_gain, 1.0,
              "XeniaDestiny KBM: menu cursor speed, screen pixels (of the game's 1280x720) per mouse count.", "HID");
DEFINE_string(xdr_kbm_bindings, "",
              "XeniaDestiny KBM: a bindings file (lines `action = KEY KEY`, research/kbm/kbm_bindings.txt); empty = the built-in "
              "layout.",
              "HID");

namespace xe {
namespace hid {
namespace xdr_kbm {

namespace {

// The look patch (research/kbm/make_kbm_look_patch.py, NOTES_KBM_R KR-8 / KR-9): its site in the look update 0x8298A2A8, cave A
// and the data words. Units (run 20261028T031738Z-kbm-r1e): the deltas are radians per frame; +yaw turns left, +pitch looks down.
constexpr uint32_t kSiteA = 0x8298A8C0, kSiteABranch = 0x489A2C40;
constexpr uint32_t kCaveA = 0x8332D500, kCaveAWord0 = 0x3D608370;
constexpr uint32_t kData = 0x837027C0;
constexpr uint32_t kLookGate = kData + 0x00, kConsume = kData + 0x04, kDYaw = kData + 0x08, kDPitch = kData + 0x0C;
constexpr uint32_t kFollowOff = kData + 0x10, kACount = kData + 0x14;
// The game's camera (FINDINGS X627): G = *(u32)0x835BA060, the horizontal FOV in radians at G+0x2E0.
constexpr uint32_t kCameraPtr = 0x835BA060, kCameraHfov = 0x2E0;
// The menu cursor (NOTES_KBM_R KR-10): the patch kbm_menu_cursor (cave C in the cursor's update 0x829CDE98) publishes the object of
// each update past its early-out and counts them. The object starts with its class's vtable 0x82047DD0; the position (x, y) in the
// game's 1280x720 screen is at +0x230. The game keeps a written position (run kbm-r5d) while the stick is still.
constexpr uint32_t kSiteC = 0x829CDF7C, kSiteCBranch = 0x4895F684;
constexpr uint32_t kCursorObj = kData + 0x20, kCursorCount = kData + 0x24;
constexpr uint32_t kCursorVtable = 0x82047DD0, kCursorPos = 0x230;
constexpr int kCursorIdleFrames = 4;  // frames without a cursor update before the mouse falls back to the stick

// The raid sword in hand (NOTES_KBM_R KR-14): the HUD's record of the held weapon, in the image's data (memory diff over pickups and
// drops, runs kbm-sword4 / kbm-sword5): its definition handle (the rifle 80AA2BFE in both sessions, the Sword of Crota relic 80AA9D0F)
// and its magazine as shown (a float; -1 = the infinite ammo of a relic).
constexpr uint32_t kHudWeaponDef = 0x8353FCA8, kHudWeaponMag = 0x8353FCC4;
constexpr uint32_t kSwordDef = 0x80AA9D0F;

constexpr double kPi = 3.14159265358979323846;
constexpr int kMenuAfterFrames = 4;  // frames without the look update before the controls switch to the menu layout

std::mutex g_memory_mutex;
std::function<uint8_t*(uint32_t)> g_translate;
std::function<bool(uint32_t, uint32_t)> g_readable;
std::mutex g_mode_mutex;
std::function<void(bool)> g_mode_listener;
constexpr uint64_t kModeRepeatFrames = 1800;  // the mode is told again about once a minute (a reconnected link learns it)

struct KeyName {
  const char* name;
  uint16_t code;
};
// evdev codes (linux/input-event-codes.h) and the mouse codes.
const KeyName kKeyNames[] = {
    {"ESC", 1},         {"1", 2},           {"2", 3},          {"3", 4},          {"4", 5},           {"5", 6},
    {"6", 7},           {"7", 8},           {"8", 9},          {"9", 10},         {"0", 11},          {"MINUS", 12},
    {"EQUAL", 13},      {"BACKSPACE", 14},  {"TAB", 15},       {"Q", 16},         {"W", 17},          {"E", 18},
    {"R", 19},          {"T", 20},          {"Y", 21},         {"U", 22},         {"I", 23},          {"O", 24},
    {"P", 25},          {"LBRACKET", 26},   {"RBRACKET", 27},  {"ENTER", 28},     {"LCTRL", 29},      {"A", 30},
    {"S", 31},          {"D", 32},          {"F", 33},         {"G", 34},         {"H", 35},          {"J", 36},
    {"K", 37},          {"L", 38},          {"SEMICOLON", 39}, {"APOSTROPHE", 40}, {"GRAVE", 41},     {"LSHIFT", 42},
    {"BACKSLASH", 43},  {"Z", 44},          {"X", 45},         {"C", 46},         {"V", 47},          {"B", 48},
    {"N", 49},          {"M", 50},          {"COMMA", 51},     {"DOT", 52},       {"SLASH", 53},      {"RSHIFT", 54},
    {"KPASTERISK", 55}, {"LALT", 56},       {"SPACE", 57},     {"CAPSLOCK", 58},  {"F1", 59},         {"F2", 60},
    {"F3", 61},         {"F4", 62},         {"F5", 63},        {"F6", 64},        {"F7", 65},         {"F8", 66},
    {"F9", 67},         {"F10", 68},        {"KP7", 71},       {"KP8", 72},       {"KP9", 73},        {"KPMINUS", 74},
    {"KP4", 75},        {"KP5", 76},        {"KP6", 77},       {"KPPLUS", 78},    {"KP1", 79},        {"KP2", 80},
    {"KP3", 81},        {"KP0", 82},        {"F11", 87},       {"F12", 88},       {"KPENTER", 96},    {"RCTRL", 97},
    {"RALT", 100},      {"HOME", 102},      {"UP", 103},       {"PAGEUP", 104},   {"LEFT", 105},      {"RIGHT", 106},
    {"END", 107},       {"DOWN", 108},      {"PAGEDOWN", 109}, {"INSERT", 110},   {"DELETE", 111},    {"MOUSE1", kCodeMouse1},
    {"MOUSE2", kCodeMouse2}, {"MOUSE3", kCodeMouse3}, {"MOUSE4", kCodeMouse4}, {"MOUSE5", kCodeMouse5},
    {"WHEELUP", kCodeWheelUp}, {"WHEELDOWN", kCodeWheelDown},
};

const char* const kActionNames[] = {
    "move_forward", "move_back",  "move_left",  "move_right", "walk",          "fire",       "aim",
    "jump",         "crouch",     "sprint",     "reload",     "interact",      "grenade",    "melee",
    "super",        "weapon_switch", "heavy",   "ghost",      "emote_up",      "emote_down", "emote_left",
    "emote_right",  "menu",       "highlight",  "pad_x",         "pad_y",      "pad_b",      "pad_start",
    "sword_light",  "sword_heavy", "capture_toggle",
};
static_assert(std::size(kActionNames) == kActionCount, "one entry per Action");

// The settings page's names for the actions (kActionNames are the file's).
const char* const kActionLabels[] = {
    "Move forward",  "Move back",     "Move left",       "Move right",     "Walk (hold)",     "Fire",
    "Aim down sights", "Jump",        "Crouch",          "Sprint",         "Reload",          "Interact (hold)",
    "Grenade",       "Melee",         "Super",           "Switch weapon",  "Heavy weapon",    "Ghost",
    "Emote up",      "Emote down",    "Emote left",      "Emote right",    "Menu (character; back in menus)", "Highlight / inspect (R3)",
    "X button (as on screen)", "Y button (as on screen)", "B button (as on screen)", "Start (character menu, also in orbit)",
    "Sword: light swing", "Sword: heavy attack", "Release / capture the mouse",
};
static_assert(std::size(kActionLabels) == kActionCount, "one entry per Action");

uint16_t CodeOf(std::string name) {
  for (char& c : name) {
    c = char(std::toupper(static_cast<unsigned char>(c)));
  }
  if (name.size() > 1 && name[0] == '#') {  // a key without a name, by its code (the settings page writes these)
    long v = std::strtol(name.c_str() + 1, nullptr, 10);
    return v > 0 && v < kCodeCount ? uint16_t(v) : 0;
  }
  for (const KeyName& k : kKeyNames) {
    if (name == k.name) {
      return k.code;
    }
  }
  return 0;
}

std::string FileNameOf(uint16_t code) {
  for (const KeyName& k : kKeyNames) {
    if (k.code == code) {
      return k.name;
    }
  }
  return "#" + std::to_string(code);
}

// ---- the live settings (xdr_kbm_settings.h) ----
std::mutex g_settings_mutex;
Settings g_settings;                          // guarded by g_settings_mutex
Settings g_defaults;                          // guarded by g_settings_mutex
std::filesystem::path g_settings_path;        // guarded by g_settings_mutex
std::atomic<uint64_t> g_settings_version{1};  // bumped by every change; the driver re-reads its snapshot
std::atomic<int> g_rebind_action{-1}, g_rebind_slot{-1};
std::atomic<bool> g_ui_wants_mouse{false};
std::atomic<bool> g_driver_active{false};
std::mutex g_capture_mutex;
std::function<void(bool)> g_capture_listener;
std::function<void(bool)> g_page_request;  // guarded by g_capture_mutex: the settings page's open / close (test scripts)

void NotifyCapture(bool captured) {
  std::function<void(bool)> listener;
  {
    std::lock_guard<std::mutex> lock(g_capture_mutex);
    listener = g_capture_listener;
  }
  if (listener) {
    listener(captured);
  }
}

// The built-in layout (PLAN_KBM 3.6, the user's 2026-10-28 list: E interact, R reload, F super, Esc / F1 menu; 2026-10-29: F1 is
// Start everywhere, orbit included, Esc stays the menu key that is B in menus).
void BindDefaults(Settings& s) {
  s.bindings = {};
  auto bind = [&s](Action a, std::initializer_list<uint16_t> codes) {
    size_t i = 0;
    for (uint16_t c : codes) {
      if (i < kMaxBind) {
        s.bindings[a][i++] = c;
      }
    }
  };
  bind(kMoveForward, {17});          // W
  bind(kMoveBack, {31});             // S
  bind(kMoveLeft, {30});             // A
  bind(kMoveRight, {32});            // D
  bind(kWalk, {56});                 // left Alt
  bind(kFire, {kCodeMouse1});
  bind(kAim, {kCodeMouse2});
  bind(kJump, {57});                 // Space
  bind(kCrouch, {29, 46});           // left Ctrl, C
  bind(kSprint, {42});               // left Shift
  bind(kReload, {19});               // R
  bind(kInteract, {18});             // E
  bind(kGrenade, {16});              // Q
  bind(kMelee, {47, kCodeMouse4});   // V, side button
  bind(kSuper, {33});                // F
  bind(kWeaponSwitch, {2, 3, kCodeWheelUp, kCodeWheelDown});  // 1, 2, the wheel
  bind(kHeavy, {4});                 // 3
  bind(kGhost, {15});                // Tab
  bind(kEmoteUp, {103});
  bind(kEmoteDown, {108});
  bind(kEmoteLeft, {105});
  bind(kEmoteRight, {106});
  bind(kMenu, {1});                  // Esc
  bind(kHighlight, {kCodeMouse3, 23, kCodeMouse5});  // middle button, I, side button (R3: inspect a player in the Tower)
  // The pad's buttons by their letters, as the game's prompts show them: Y (orbit, the subclass / perk screens), X, B.
  bind(kPadX, {45});                 // X
  bind(kPadY, {21});                 // Y
  bind(kPadB, {48});                 // B
  bind(kPadStart, {59});             // F1: Start in every mode (orbit is a menu, where the menu key is B)
  bind(kSwordLight, {kCodeMouse1});  // the raid sword: light swing (RB) on the left button
  bind(kSwordHeavy, {kCodeMouse2});  //                 heavy attack (RT) on the right button
  bind(kCaptureToggle, {67});        // F9
}

// A bindings / settings file: `action = KEY KEY` lines (names as in kKeyNames, or #code) and the mouse lines `sens = 0.04`,
// `ads_mult = 1`, `menu_gain = 1`, `invert_y = true|false`. Returns the lines taken.
int ParseSettingsFile(const std::filesystem::path& path, Settings& s) {
  std::ifstream in(path);
  if (!in) {
    return -1;
  }
  std::string line;
  int n = 0;
  while (std::getline(in, line)) {
    auto hash = line.find('#');
    auto eq = line.find('=');
    if (hash != std::string::npos && (eq == std::string::npos || hash < eq)) {
      continue;  // a comment line ("#" after the "=" is a key code)
    }
    if (eq == std::string::npos) {
      continue;
    }
    std::string name = line.substr(0, eq);
    name.erase(std::remove_if(name.begin(), name.end(), [](unsigned char c) { return std::isspace(c); }), name.end());
    std::string value = line.substr(eq + 1);
    std::istringstream vs(value);
    if (name == "sens" || name == "ads_mult" || name == "menu_gain") {
      double v = 0.0;
      if (vs >> v && v > 0.0 && v < 100.0) {
        (name == "sens" ? s.sens : name == "ads_mult" ? s.ads_mult : s.menu_gain) = v;
        ++n;
      }
      continue;
    }
    if (name == "invert_y") {
      std::string v;
      vs >> v;
      s.invert_y = v == "true" || v == "1" || v == "on";
      ++n;
      continue;
    }
    int action = -1;
    for (int a = 0; a < kActionCount; ++a) {
      if (name == kActionNames[a]) {
        action = a;
      }
    }
    if (action < 0) {
      XELOGW("XDR: kbm: settings: unknown action '{}' in '{}'", name, xe::path_to_utf8(path));
      continue;
    }
    s.bindings[action] = {};
    std::string key;
    size_t i = 0;
    while (vs >> key) {
      if (key[0] == '#' && (key.size() == 1 || !std::isdigit(static_cast<unsigned char>(key[1])))) {
        break;  // a trailing comment ("#123" is a key by its code)
      }
      uint16_t code = CodeOf(key);
      if (!code) {
        XELOGW("XDR: kbm: settings: unknown key '{}' for {}", key, name);
      } else if (i < kMaxBind) {
        s.bindings[action][i++] = code;
      }
    }
    ++n;
  }
  return n;
}

// Only what differs from the defaults is written, so an action the player never touched follows the defaults of later builds;
// "Reset to defaults" leaves the header alone.
bool WriteSettingsFile(const std::filesystem::path& path, const Settings& s, const Settings& d) {
  if (path.empty()) {
    return false;
  }
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::filesystem::path tmp = path;
  tmp += ".tmp";
  {
    std::ofstream out(tmp, std::ios::trunc);
    if (!out) {
      return false;
    }
    out << "# THE FRONTIER - mouse and keyboard settings (written by the settings page: the gear at the top right while the mouse is free)\n";
    out << "# Only the changes from the defaults are kept here.\n";
    if (s.sens != d.sens) out << "sens = " << s.sens << "\n";
    if (s.ads_mult != d.ads_mult) out << "ads_mult = " << s.ads_mult << "\n";
    if (s.menu_gain != d.menu_gain) out << "menu_gain = " << s.menu_gain << "\n";
    if (s.invert_y != d.invert_y) out << "invert_y = " << (s.invert_y ? "true" : "false") << "\n";
    for (int a = 0; a < kActionCount; ++a) {
      if (s.bindings[a] == d.bindings[a]) {
        continue;
      }
      out << kActionNames[a] << " =";
      for (uint16_t c : s.bindings[a]) {
        if (c) {
          out << " " << FileNameOf(c);
        }
      }
      out << "\n";
    }
    if (!out) {
      return false;
    }
  }
  std::filesystem::rename(tmp, path, ec);
  return !ec;
}

// XINPUT_GAMEPAD button bits.
constexpr uint16_t kDpadUp = 0x0001, kDpadDown = 0x0002, kDpadLeft = 0x0004, kDpadRight = 0x0008, kStart = 0x0010,
                   kBack = 0x0020, kL3 = 0x0040, kR3 = 0x0080, kLB = 0x0100, kRB = 0x0200, kA = 0x1000, kB = 0x2000,
                   kX = 0x4000, kY = 0x8000;

uint32_t ReadU32(uint32_t address) {
  std::lock_guard<std::mutex> lock(g_memory_mutex);
  if (!g_translate) {
    return 0;
  }
  return xe::load_and_swap<uint32_t>(g_translate(address));
}

float ReadF32(uint32_t address) {
  std::lock_guard<std::mutex> lock(g_memory_mutex);
  if (!g_translate) {
    return 0.0f;
  }
  return xe::load_and_swap<float>(g_translate(address));
}

void WriteU32(uint32_t address, uint32_t value) {
  std::lock_guard<std::mutex> lock(g_memory_mutex);
  if (g_translate) {
    xe::store_and_swap<uint32_t>(g_translate(address), value);
  }
}

void WriteF32(uint32_t address, float value) {
  std::lock_guard<std::mutex> lock(g_memory_mutex);
  if (g_translate) {
    xe::store_and_swap<float>(g_translate(address), value);
  }
}

int16_t Axis(float v) { return int16_t(std::clamp(v, -1.0f, 1.0f) * 32767.0f); }

bool Readable(uint32_t address, uint32_t length) {
  std::lock_guard<std::mutex> lock(g_memory_mutex);
  return g_translate && g_readable && g_readable(address, length);
}

// The published cursor object if it is a live cursor: committed memory that starts with the class's vtable (a freed object's
// pointer stays in the data word after its menu closed).
bool CursorObjectValid(uint32_t obj) {
  return obj && Readable(obj, kCursorPos + 8) && ReadU32(obj) == kCursorVtable;
}

}  // namespace

// State shared between the UI thread (events), the script thread and the game thread (Frame).
struct XdrKbmInputDriver::Shared {
  std::atomic<bool> alive{true};
  xe::ui::Window* window = nullptr;
  std::array<std::atomic<uint64_t>, (kCodeCount + 63) / 64> down = {};
  std::atomic<int64_t> motion_x{0}, motion_y{0};  // raw counts * 256
  std::atomic<int32_t> wheel_up{0}, wheel_down{0};
  std::atomic<uint64_t> input_events{0};  // key presses, clicks and motion (the active-device choice)
  std::atomic<bool> captured{false};
  std::atomic<bool> test_mode{false};     // XDR_KBM_TEST: captured without a platform grab (headless lanes)

  void SetDown(uint16_t code, bool on) {
    if (code >= kCodeCount) {
      return;
    }
    uint64_t bit = uint64_t(1) << (code & 63);
    if (on) {
      down[code >> 6].fetch_or(bit, std::memory_order_relaxed);
    } else {
      down[code >> 6].fetch_and(~bit, std::memory_order_relaxed);
    }
  }
  bool IsDown(uint16_t code) const {
    return code < kCodeCount && (down[code >> 6].load(std::memory_order_relaxed) >> (code & 63)) & 1;
  }
  void ClearAll() {
    for (auto& word : down) {
      word.store(0, std::memory_order_relaxed);
    }
  }
  void AddMotion(float dx, float dy) {
    motion_x.fetch_add(int64_t(dx * 256.0f), std::memory_order_relaxed);
    motion_y.fetch_add(int64_t(dy * 256.0f), std::memory_order_relaxed);
    input_events.fetch_add(1, std::memory_order_relaxed);
  }
};

void SetGuestMemory(std::function<uint8_t*(uint32_t)> translate) {
  std::lock_guard<std::mutex> lock(g_memory_mutex);
  g_translate = std::move(translate);
}

void SetGuestReadable(std::function<bool(uint32_t, uint32_t)> readable) {
  std::lock_guard<std::mutex> lock(g_memory_mutex);
  g_readable = std::move(readable);
}

void SetModeListener(std::function<void(bool)> listener) {
  std::lock_guard<std::mutex> lock(g_mode_mutex);
  g_mode_listener = std::move(listener);
}

const char* ActionName(int action) { return action >= 0 && action < kActionCount ? kActionNames[action] : ""; }

const char* ActionLabel(int action) { return action >= 0 && action < kActionCount ? kActionLabels[action] : ""; }

std::string KeyLabel(uint16_t code) {
  static const std::pair<const char*, const char*> kPretty[] = {
      {"MOUSE1", "Mouse 1"},        {"MOUSE2", "Mouse 2"},        {"MOUSE3", "Mouse 3"},           {"MOUSE4", "Mouse 4"},
      {"MOUSE5", "Mouse 5"},        {"WHEELUP", "Wheel up"},      {"WHEELDOWN", "Wheel down"},     {"LSHIFT", "Left Shift"},
      {"RSHIFT", "Right Shift"},    {"LCTRL", "Left Ctrl"},       {"RCTRL", "Right Ctrl"},         {"LALT", "Left Alt"},
      {"RALT", "Right Alt"},        {"SPACE", "Space"},           {"ESC", "Esc"},                  {"TAB", "Tab"},
      {"ENTER", "Enter"},           {"BACKSPACE", "Backspace"},   {"CAPSLOCK", "Caps Lock"},       {"UP", "Arrow up"},
      {"DOWN", "Arrow down"},       {"LEFT", "Arrow left"},       {"RIGHT", "Arrow right"},        {"GRAVE", "`"},
      {"MINUS", "-"},               {"EQUAL", "="},               {"LBRACKET", "["},               {"RBRACKET", "]"},
      {"SEMICOLON", ";"},           {"APOSTROPHE", "'"},          {"BACKSLASH", "\\"},             {"COMMA", ","},
      {"DOT", "."},                 {"SLASH", "/"},               {"PAGEUP", "Page Up"},           {"PAGEDOWN", "Page Down"},
      {"HOME", "Home"},             {"END", "End"},               {"INSERT", "Insert"},            {"DELETE", "Delete"},
      {"KPENTER", "Num Enter"},     {"KPPLUS", "Num +"},          {"KPMINUS", "Num -"},            {"KPASTERISK", "Num *"},
  };
  if (!code) {
    return "";
  }
  std::string name = FileNameOf(code);
  for (const auto& p : kPretty) {
    if (name == p.first) {
      return p.second;
    }
  }
  if (name.size() == 3 && name[0] == 'K' && name[1] == 'P') {
    return std::string("Num ") + name[2];
  }
  return name;
}

Settings GetSettings() {
  std::lock_guard<std::mutex> lock(g_settings_mutex);
  return g_settings;
}

Settings DefaultSettings() {
  std::lock_guard<std::mutex> lock(g_settings_mutex);
  return g_defaults;
}

void SetSettings(const Settings& settings) {
  std::filesystem::path path;
  Settings defaults;
  {
    std::lock_guard<std::mutex> lock(g_settings_mutex);
    g_settings = settings;
    path = g_settings_path;
    defaults = g_defaults;
  }
  g_settings_version.fetch_add(1);
  if (!WriteSettingsFile(path, settings, defaults)) {
    XELOGW("XDR: kbm: settings file '{}' not written", xe::path_to_utf8(path));
  }
}

void ApplySettings(const Settings& settings) {
  {
    std::lock_guard<std::mutex> lock(g_settings_mutex);
    g_settings = settings;
  }
  g_settings_version.fetch_add(1);
}

void SetSettingsPath(const std::filesystem::path& path) {
  std::lock_guard<std::mutex> lock(g_settings_mutex);
  g_settings_path = path;
}

std::filesystem::path SettingsPath() {
  std::lock_guard<std::mutex> lock(g_settings_mutex);
  return g_settings_path;
}

void BeginRebind(int action, int slot) {
  if (action < 0 || action >= kActionCount || slot < 0 || slot >= int(kMaxBind)) {
    return;
  }
  g_rebind_slot.store(slot);
  g_rebind_action.store(action);
}

void CancelRebind() { g_rebind_action.store(-1); }

bool RebindPending(int* action, int* slot) {
  int a = g_rebind_action.load();
  if (a < 0) {
    return false;
  }
  if (action) *action = a;
  if (slot) *slot = g_rebind_slot.load();
  return true;
}

bool DriverActive() { return g_driver_active.load(); }

bool MouseCaptured() { return XdrKbmCaptured(); }

void SetUiWantsMouse(bool want) { g_ui_wants_mouse.store(want); }

void SetCaptureListener(std::function<void(bool)> listener) {
  std::lock_guard<std::mutex> lock(g_capture_mutex);
  g_capture_listener = std::move(listener);
}

void SetPageRequestHandler(std::function<void(bool)> handler) {
  std::lock_guard<std::mutex> lock(g_capture_mutex);
  g_page_request = std::move(handler);
}

namespace {
// A pending rebind takes this code (UI thread): Esc cancels, Backspace / Delete clears the slot. The code leaves the other actions
// and slots alone (a key may serve several actions, as the defaults do).
bool TakeRebind(uint16_t code) {
  int action = g_rebind_action.load();
  if (action < 0) {
    return false;
  }
  int slot = g_rebind_slot.load();
  g_rebind_action.store(-1);
  if (code == kCodeEscape) {
    return true;
  }
  Settings s = GetSettings();
  s.bindings[action][slot] = (code == kCodeBackspace || code == kCodeDelete) ? 0 : code;
  SetSettings(s);
  XELOGI("XDR: kbm: {} slot {} = {}", kActionNames[action], slot + 1, s.bindings[action][slot] ? FileNameOf(code) : "(none)");
  return true;
}
}  // namespace

std::unique_ptr<InputDriver> Create(xe::ui::Window* window, size_t window_z_order) {
  return std::make_unique<XdrKbmInputDriver>(window, window_z_order);
}

XdrKbmInputDriver::XdrKbmInputDriver(xe::ui::Window* window, size_t window_z_order)
    : InputDriver(window, window_z_order), shared_(std::make_shared<Shared>()), listener_(*this) {
  shared_->window = window;
}

XdrKbmInputDriver::~XdrKbmInputDriver() {
  shared_->alive.store(false);
  if (script_thread_.joinable()) {
    script_thread_.join();
  }
  if (listening_) {
    window()->XdrSetRawMotionCallback(nullptr);
    window()->RemoveInputListener(&listener_);
    window()->RemoveListener(&listener_);
  }
  XdrSetKbmCaptured(false);
  g_driver_active.store(false);
}

X_STATUS XdrKbmInputDriver::Setup() {
  if (!cvars::xdr_kbm) {
    return X_STATUS_UNSUCCESSFUL;
  }
  LoadBindings();
  std::weak_ptr<Shared> weak = shared_;
  window()->XdrSetRawMotionCallback([weak](float dx, float dy) {
    if (auto s = weak.lock()) {
      s->AddMotion(dx, dy);
    }
  });
  window()->AddInputListener(&listener_, window_z_order());
  window()->AddListener(&listener_);
  listening_ = true;
  const char* test = std::getenv("XDR_KBM_TEST");
  if (test && *test && std::strcmp(test, "0") != 0) {
    shared_->test_mode.store(true);
    shared_->captured.store(true);
    XdrSetKbmCaptured(true);
  }
  // XDR_KBM_DIAG=1 (research/kbm/drift_probe.py): one log line per frame with what the driver sent the look patch
  const char* diag = std::getenv("XDR_KBM_DIAG");
  diag_ = diag && *diag && std::strcmp(diag, "0") != 0;
  const char* script = std::getenv("XDR_KBM_SCRIPT");
  if (script && *script) {
    script_thread_ = std::thread(&XdrKbmInputDriver::ScriptThread, this, std::string(script));
  }
  g_driver_active.store(true);
  Settings cfg = GetSettings();
  XELOGI("XDR: kbm: on (sens {} deg/count, fov ref {}, invert {}, bindings '{}'{}{}{})", cfg.sens, cvars::xdr_kbm_fov_ref,
         cfg.invert_y, cvars::xdr_kbm_bindings,
         shared_->test_mode.load() ? ", test mode" : "", script && *script ? ", script" : "", diag_ ? ", diag" : "");
  return X_STATUS_SUCCESS;
}

void XdrKbmInputDriver::LoadBindings() {
  // The defaults: the built-in layout, the --xdr_kbm_* mouse options and a --xdr_kbm_bindings file; the page's "Reset" returns here.
  Settings d;
  BindDefaults(d);
  d.sens = cvars::xdr_kbm_sens;
  d.ads_mult = cvars::xdr_kbm_ads_mult;
  d.menu_gain = cvars::xdr_kbm_menu_gain;
  d.invert_y = cvars::xdr_kbm_invert_y;
  const std::string& bindings = cvars::xdr_kbm_bindings;
  if (!bindings.empty()) {
    int n = ParseSettingsFile(bindings, d);
    if (n < 0) {
      XELOGW("XDR: kbm: bindings file '{}' not readable: the built-in layout stays", bindings);
    } else {
      XELOGI("XDR: kbm: {} bindings from '{}'", n, bindings);
    }
  }
  // The player's own settings (the settings page) override them.
  Settings live = d;
  std::filesystem::path path = SettingsPath();
  int n = path.empty() ? -1 : ParseSettingsFile(path, live);
  {
    std::lock_guard<std::mutex> lock(g_settings_mutex);
    g_defaults = d;
    g_settings = live;
  }
  g_settings_version.fetch_add(1);
  if (n >= 0) {
    XELOGI("XDR: kbm: {} settings from '{}'", n, xe::path_to_utf8(path));
  } else {
    XELOGI("XDR: kbm: no settings file yet ('{}'): the defaults", xe::path_to_utf8(path));
  }
}

bool XdrKbmInputDriver::Bound(Action action) const {
  for (uint16_t code : cfg_.bindings[action]) {
    if (code && code != kCodeWheelUp && code != kCodeWheelDown && shared_->IsDown(code)) {
      return true;
    }
  }
  return false;
}

// ---- UI thread ----

void XdrKbmInputDriver::SetCapture(bool on) {
  if (shared_->test_mode.load()) {
    return;
  }
  if (on && (!window()->HasFocus() || XdrKeyboardCaptured())) {
    return;
  }
  bool ok = window()->XdrSetRelativeMouse(on);
  bool now = window()->XdrRelativeMouse();
  shared_->captured.store(now);
  XdrSetKbmCaptured(now);
  NotifyCapture(now);
  if (on && !ok) {
    XELOGW("XDR: kbm: the mouse could not be captured on this platform");
  } else {
    XELOGI("XDR: kbm: mouse {}", now ? "captured (F9 releases it)" : "released (click into the window to capture it)");
  }
}

void XdrKbmInputDriver::RequestCapture(bool on) {
  std::weak_ptr<Shared> weak = shared_;
  window()->app_context().CallInUIThreadDeferred([this, weak, on] {
    auto s = weak.lock();
    if (s && s->alive.load()) {
      SetCapture(on);
    }
  });
}

void XdrKbmInputDriver::InputListener::OnKeyDown(xe::ui::KeyEvent& e) {
  uint16_t code = e.xdr_scancode();
  if (code && !e.prev_state() && TakeRebind(code)) {  // the settings page is waiting for a key
    e.set_handled(true);
    return;
  }
  if (!code || XdrKeyboardCaptured()) {
    return;
  }
  for (uint16_t c : GetSettings().bindings[kCaptureToggle]) {
    if (c && c == code) {
      if (!e.prev_state()) {
        driver_.SetCapture(!driver_.window()->XdrRelativeMouse());
      }
      return;
    }
  }
  driver_.shared_->SetDown(code, true);
  if (!e.prev_state()) {
    driver_.shared_->input_events.fetch_add(1, std::memory_order_relaxed);
  }
}

void XdrKbmInputDriver::InputListener::OnKeyUp(xe::ui::KeyEvent& e) {
  if (uint16_t code = e.xdr_scancode()) {
    driver_.shared_->SetDown(code, false);
  }
}

static uint16_t MouseCode(xe::ui::MouseEvent::Button button) {
  switch (button) {
    case xe::ui::MouseEvent::Button::kLeft:
      return kCodeMouse1;
    case xe::ui::MouseEvent::Button::kRight:
      return kCodeMouse2;
    case xe::ui::MouseEvent::Button::kMiddle:
      return kCodeMouse3;
    case xe::ui::MouseEvent::Button::kX1:
      return kCodeMouse4;
    case xe::ui::MouseEvent::Button::kX2:
      return kCodeMouse5;
    default:
      return 0;
  }
}

void XdrKbmInputDriver::InputListener::OnMouseDown(xe::ui::MouseEvent& e) {
  uint16_t code = MouseCode(e.button());
  if (!code) {
    return;
  }
  if (TakeRebind(code)) {  // the settings page is waiting for a key: a mouse button
    e.set_handled(true);
    return;
  }
  auto& s = *driver_.shared_;
  if (!s.captured.load()) {
    // The click that captures the mouse is not a game click (it would fire the weapon). A click on the settings gear / page (an
    // ImGui window under the cursor) or with the page open captures nothing.
    if (g_ui_wants_mouse.load() || XdrKeyboardCaptured()) {
      return;
    }
    if (e.button() == xe::ui::MouseEvent::Button::kLeft) {
      driver_.SetCapture(true);
      e.set_handled(true);
    }
    return;
  }
  s.SetDown(code, true);
  s.input_events.fetch_add(1, std::memory_order_relaxed);
  e.set_handled(true);
}

void XdrKbmInputDriver::InputListener::OnMouseUp(xe::ui::MouseEvent& e) {
  if (uint16_t code = MouseCode(e.button())) {
    driver_.shared_->SetDown(code, false);
  }
}

void XdrKbmInputDriver::InputListener::OnMouseWheel(xe::ui::MouseEvent& e) {
  auto& s = *driver_.shared_;
  if (e.scroll_y() && TakeRebind(e.scroll_y() > 0 ? kCodeWheelUp : kCodeWheelDown)) {
    e.set_handled(true);
    return;
  }
  if (!s.captured.load() || !e.scroll_y()) {
    return;
  }
  int detents = std::max(1, std::abs(e.scroll_y()) / int(xe::ui::MouseEvent::kScrollPerDetent));
  (e.scroll_y() > 0 ? s.wheel_up : s.wheel_down).fetch_add(detents, std::memory_order_relaxed);
  s.input_events.fetch_add(1, std::memory_order_relaxed);
  e.set_handled(true);
}

void XdrKbmInputDriver::InputListener::OnLostFocus(xe::ui::UISetupEvent& e) {
  // Keys released while the window had no focus never send their key-up.
  driver_.shared_->ClearAll();
  if (!driver_.shared_->test_mode.load()) {
    driver_.shared_->captured.store(false);
    XdrSetKbmCaptured(false);
    NotifyCapture(false);
  }
}

// ---- script (headless tests) ----

// XDR_KBM_SCRIPT=<file>: lines appended to the file are input, read every 20 ms: `m <dx> <dy>` raw mouse counts, `k <KEY> <1|0>`
// a key or mouse button (names as in a bindings file) down / up, `w <n>` wheel detents (+ up, - down).
// `c <1|0>` runs the platform's relative-mouse switch on the UI thread (the real grab path, also in test mode) and logs the result.
// The settings page: `u <1|0>` the capture state (test mode; u 0 shows the gear), `p <1|0>` the page open / closed, `r <action> <slot>`
// a rebind (the next `k` key down takes it), `s <sens|ads_mult|menu_gain> <v>` / `s defaults` a saved change.
void XdrKbmInputDriver::ScriptThread(std::string path) {
  std::streamoff pos = 0;
  std::string partial;
  while (shared_->alive.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      continue;
    }
    in.seekg(0, std::ios::end);
    std::streamoff size = in.tellg();
    if (size < pos) {
      pos = 0;  // truncated: start over
    }
    if (size == pos) {
      continue;
    }
    in.seekg(pos);
    std::string chunk(size_t(size - pos), '\0');
    in.read(chunk.data(), chunk.size());
    pos = size;
    partial += chunk;
    size_t nl;
    while ((nl = partial.find('\n')) != std::string::npos) {
      std::istringstream line(partial.substr(0, nl));
      partial.erase(0, nl + 1);
      std::string op;
      line >> op;
      if (op == "m") {
        float dx = 0, dy = 0;
        line >> dx >> dy;
        shared_->AddMotion(dx, dy);
      } else if (op == "k") {
        std::string key;
        int on = 0;
        line >> key >> on;
        if (uint16_t code = CodeOf(key)) {
          if (on && RebindPending(nullptr, nullptr)) {  // as a real key press: the settings page's pending rebind takes it
            std::weak_ptr<Shared> weak = shared_;
            window()->app_context().CallInUIThreadDeferred([weak, code] {
              if (auto s = weak.lock(); s && s->alive.load()) TakeRebind(code);
            });
            continue;
          }
          shared_->SetDown(code, on != 0);
          if (on) {
            shared_->input_events.fetch_add(1, std::memory_order_relaxed);
          }
        }
      } else if (op == "c") {
        int on = 0;
        line >> on;
        std::weak_ptr<Shared> weak = shared_;
        window()->app_context().CallInUIThreadDeferred([this, weak, on] {
          auto s = weak.lock();
          if (!s || !s->alive.load()) {
            return;
          }
          bool ok = window()->XdrSetRelativeMouse(on != 0);
          XELOGI("XDR: kbm: script capture {} -> {} (relative {})", on, ok ? "ok" : "refused", window()->XdrRelativeMouse());
        });
      } else if (op == "u" && shared_->test_mode.load()) {
        // test mode: the capture state as a click / F9 would set it (u 0 shows the settings gear)
        int on = 1;
        line >> on;
        std::weak_ptr<Shared> weak = shared_;
        window()->app_context().CallInUIThreadDeferred([weak, on] {
          auto s = weak.lock();
          if (!s || !s->alive.load()) return;
          s->captured.store(on != 0);
          XdrSetKbmCaptured(on != 0);
          NotifyCapture(on != 0);
          XELOGI("XDR: kbm: script capture state {}", on);
        });
      } else if (op == "p") {
        // the settings page open (1) / closed (0), as its gear would
        int on = 1;
        line >> on;
        std::function<void(bool)> handler;
        {
          std::lock_guard<std::mutex> lock(g_capture_mutex);
          handler = g_page_request;
        }
        if (handler) handler(on != 0);
        XELOGI("XDR: kbm: script settings page {} ({})", on, handler ? "ok" : "no page");
      } else if (op == "r") {
        // a rebind as the page starts it: r <action name> <slot 1..4>
        std::string name;
        int slot = 1;
        line >> name >> slot;
        for (int a = 0; a < kActionCount; ++a) {
          if (name == kActionNames[a]) BeginRebind(a, slot - 1);
        }
      } else if (op == "s") {
        // a mouse setting as the page sets it (saved): s <sens|ads_mult|menu_gain> <value> | s defaults
        std::string key;
        line >> key;
        Settings cfg = key == "defaults" ? DefaultSettings() : GetSettings();
        double v = 0.0;
        if (key != "defaults" && (line >> v)) {
          (key == "sens" ? cfg.sens : key == "ads_mult" ? cfg.ads_mult : cfg.menu_gain) = v;
        }
        SetSettings(cfg);
        XELOGI("XDR: kbm: script settings {} (sens {})", key, cfg.sens);
      } else if (op == "w") {
        int n = 0;
        line >> n;
        (n > 0 ? shared_->wheel_up : shared_->wheel_down).fetch_add(std::abs(n), std::memory_order_relaxed);
        shared_->input_events.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }
}

// ---- game thread ----

void XdrKbmInputDriver::Frame(X_INPUT_GAMEPAD& pad) {
  ++frame_;
  auto& s = *shared_;
  // The settings page's changes, from this frame on.
  if (uint64_t v = g_settings_version.load(); v != cfg_version_) {
    cfg_version_ = v;
    cfg_ = GetSettings();
  }

  // The active device: the last one used.
  uint64_t pad_activity = XdrPadActivity();
  if (pad_activity != last_pad_activity_) {
    last_pad_activity_ = pad_activity;
    pad_frame_ = frame_;
  }
  uint64_t events = s.input_events.load(std::memory_order_relaxed);
  if (events != seen_kbm_input_) {
    seen_kbm_input_ = events;
    kbm_frame_ = frame_;
  }
  bool mouse_mode = kbm_frame_ != 0 && kbm_frame_ >= pad_frame_;
  bool mode_changed = mouse_mode != mouse_mode_;
  if (mode_changed) {
    mouse_mode_ = mouse_mode;
    XELOGI("XDR: kbm: active device {}", mouse_mode ? "mouse and keyboard" : "pad (stock aim assist)");
  }
  if (mode_changed || frame_ - mode_told_frame_ >= kModeRepeatFrames) {
    mode_told_frame_ = frame_;
    std::function<void(bool)> listener;
    {
      std::lock_guard<std::mutex> lock(g_mode_mutex);
      listener = g_mode_listener;
    }
    if (listener) {
      bool kbm = mouse_mode_;
      window()->app_context().CallInUIThreadDeferred([listener, kbm] { listener(kbm); });
    }
  }

  // Chat: release the mouse while the chat box owns the keyboard, take it back when the box closes.
  bool captured = s.captured.load();
  if (!s.test_mode.load()) {
    if (captured && !window()->XdrRelativeMouse()) {
      // The platform dropped the grab (focus lost).
      s.captured.store(false);
      XdrSetKbmCaptured(false);
      captured = false;
    }
    if (XdrKeyboardCaptured()) {
      if (captured) {
        recapture_after_chat_ = true;
        s.ClearAll();
        RequestCapture(false);
      }
    } else if (recapture_after_chat_) {
      recapture_after_chat_ = false;
      RequestCapture(true);
    }
  }

  // The patch.
  if (patch_state_ == 0) {
    bool have_memory;
    {
      std::lock_guard<std::mutex> lock(g_memory_mutex);
      have_memory = bool(g_translate);
    }
    if (have_memory) {
      bool applied = ReadU32(kSiteA) == kSiteABranch && ReadU32(kCaveA) == kCaveAWord0;
      patch_state_ = applied ? 1 : -1;
      XELOGI("XDR: kbm: look patch {}", applied ? "applied: mouse look without reticle friction / adhesion"
                                               : "NOT applied (patches/game/kbm_look.json): the mouse drives the right stick");
      if (applied) {
        last_a_count_ = ReadU32(kACount);
      }
      cursor_patch_ = ReadU32(kSiteC) == kSiteCBranch;
      if (cursor_patch_) {
        last_cursor_count_ = ReadU32(kCursorCount);
      }
      XELOGI("XDR: kbm: menu cursor patch {}", cursor_patch_ ? "applied: the mouse moves the game's cursor directly"
                                                            : "NOT applied: the mouse pushes the left stick in menus");
    }
  }

  // The raid sword: the mouse buttons swing it (light / heavy) instead of firing and aiming.
  if (patch_state_ == 1) {
    uint32_t def = ReadU32(kHudWeaponDef);
    bool sword = def == kSwordDef;
    if (sword != sword_held_) {
      sword_held_ = sword;
      XELOGI("XDR: kbm: {}", sword ? "sword in hand: the mouse buttons swing it (light / heavy)" : "sword put away");
    }
    // another relic (infinite ammo, another handle) keeps fire / aim; its handle is logged once, so it can be added
    bool relic = !sword && ReadF32(kHudWeaponMag) == -1.0f;
    if (relic && def != other_relic_logged_) {
      other_relic_logged_ = def;
      XELOGI("XDR: kbm: a relic in hand (weapon {:08X}, not the sword): the mouse stays fire / aim", def);
    }
  }

  // The free menu cursor: its update counts once per frame while one is up (kbm_menu_cursor).
  if (cursor_patch_) {
    uint32_t c = ReadU32(kCursorCount);
    if (c != last_cursor_count_) {
      last_cursor_count_ = c;
      cursor_still_frames_ = 0;
    } else if (cursor_still_frames_ < 1000) {
      ++cursor_still_frames_;
    }
    uint32_t obj = 0;
    if (cursor_still_frames_ < kCursorIdleFrames) {
      obj = ReadU32(kCursorObj);
      if (!CursorObjectValid(obj)) {
        obj = 0;
      }
    }
    if (obj != cursor_obj_) {
      if (obj) {
        XELOGI("XDR: kbm: menu cursor at {:08X} (the mouse moves it directly)", obj);
      } else {
        XELOGI("XDR: kbm: menu cursor gone");
      }
      cursor_obj_ = obj;
    }
  }

  // Gameplay or menus: the patch's counter moves once per frame while the look update runs.
  if (patch_state_ == 1) {
    uint32_t a = ReadU32(kACount);
    if (a != last_a_count_) {
      last_a_count_ = a;
      still_frames_ = 0;
    } else if (still_frames_ < 1000) {
      ++still_frames_;
    }
    bool in_control = still_frames_ < kMenuAfterFrames;
    if (in_control != in_control_) {
      in_control_ = in_control;
      XELOGI("XDR: kbm: {}", in_control ? "in control (mouse look)" : "menu or no control (mouse moves the cursor)");
    }
  } else {
    in_control_ = true;
  }

  // The mouse movement of this frame.
  float dx = float(s.motion_x.exchange(0, std::memory_order_relaxed)) / 256.0f;
  float dy = float(s.motion_y.exchange(0, std::memory_order_relaxed)) / 256.0f;
  int wheel_up = s.wheel_up.exchange(0, std::memory_order_relaxed);
  int wheel_down = s.wheel_down.exchange(0, std::memory_order_relaxed);
  if (!captured || !active_) {
    dx = dy = 0.0f;
  }

  bool look_override = false;
  float rx = 0.0f, ry = 0.0f;
  double diag_yaw = 0.0, diag_pitch = 0.0;
  if (mouse_mode_ && in_control_) {
    double scale = 1.0;
    if (cvars::xdr_kbm_fov_scale && patch_state_ == 1) {
      uint32_t g = ReadU32(kCameraPtr);
      float hfov = g ? ReadF32(g + kCameraHfov) : 0.0f;
      double ref = cvars::xdr_kbm_fov_ref * kPi / 180.0;
      if (hfov > 0.05f && hfov < 3.0f && ref > 0.05) {
        scale = std::tan(hfov * 0.5) / std::tan(ref * 0.5);
        if (hfov < ref * 0.98) {
          scale *= cfg_.ads_mult;
        }
      }
    }
    double rad_per_count = cfg_.sens * kPi / 180.0 * scale;
    if (patch_state_ == 1) {
      look_override = true;
      double yaw = -double(dx) * rad_per_count;    // mouse right turns right: the yaw delta is negative
      double pitch = double(dy) * rad_per_count;   // mouse down looks down: the pitch delta is positive
      if (cfg_.invert_y) {
        pitch = -pitch;
      }
      WriteF32(kDYaw, float(yaw));
      WriteF32(kDPitch, float(pitch));
      diag_yaw = yaw;
      diag_pitch = pitch;
      stats_counts_ += std::abs(dx) + std::abs(dy);
    } else {
      // No patch: the mouse pushes the right stick (aim assist stays; the stick curve applies).
      rx = dx / float(cvars::xdr_kbm_menu_counts);
      ry = -dy / float(cvars::xdr_kbm_menu_counts);
    }
  }
  if (patch_state_ == 1) {
    WriteU32(kConsume, 1);
    WriteU32(kFollowOff, look_override ? 1 : 0);
    WriteU32(kLookGate, look_override ? 1 : 0);
    if (!look_override) {
      WriteF32(kDYaw, 0.0f);
      WriteF32(kDPitch, 0.0f);
    }
  }

  // The pad state.
  uint16_t buttons = 0;
  uint8_t lt = 0, rt = 0;
  float lx = float(Bound(kMoveRight)) - float(Bound(kMoveLeft));
  float ly = float(Bound(kMoveForward)) - float(Bound(kMoveBack));
  if (lx != 0.0f && ly != 0.0f) {
    lx *= 0.70710678f;
    ly *= 0.70710678f;
  }
  if (Bound(kWalk)) {
    lx *= 0.5f;
    ly *= 0.5f;
  }
  if (in_control_) {
    if (sword_held_) {
      // The raid sword (the user, 2026-10-28): the light swing (the pad's RB) and the heavy attack (RT) on the mouse buttons.
      if (Bound(kSwordLight)) buttons |= kRB;
      if (Bound(kSwordHeavy)) rt = 255;
    } else {
      if (Bound(kFire)) rt = 255;
      if (Bound(kAim)) lt = 255;
    }
    if (Bound(kMenu)) buttons |= kStart;
    // Weapon switch: a short tap of Y per press or wheel detent; heavy: Y held (at least 2/3 s, the game's heavy hold).
    bool sw = Bound(kWeaponSwitch);
    int taps = (sw && !prev_switch_ ? 1 : 0) + wheel_up + wheel_down;
    prev_switch_ = sw;
    if (taps > 0 && tap_y_ == 0) {
      tap_y_ = 6;
    }
    bool heavy = Bound(kHeavy);
    if (heavy && !prev_heavy_) {
      heavy_hold_ = 20;
    }
    prev_heavy_ = heavy;
  } else {
    // Menus: the mouse moves the game's own cursor (published by kbm_menu_cursor, written directly, KR-10), left click = A, right
    // click / Esc / F1 = B, the wheel and Q / E = LB / RB (tabs). The written position starts from where the game has the cursor
    // this frame, so the game's own snapping to buttons between moves is kept. Without the cursor (no patch, none up) the mouse
    // pushes the left stick instead.
    bool owned = false;
    if (mouse_mode_ && cursor_obj_) {
      owned = true;
      if (dx != 0.0f || dy != 0.0f) {
        float gain = float(cfg_.menu_gain);
        uint32_t pos = cursor_obj_ + kCursorPos;
        WriteF32(pos, std::clamp(ReadF32(pos) + dx * gain, 0.0f, 1279.0f));
        WriteF32(pos + 4, std::clamp(ReadF32(pos + 4) + dy * gain, 0.0f, 719.0f));
      }
    }
    if (!owned) {
      float c = float(cvars::xdr_kbm_menu_counts);
      menu_x_ = menu_x_ * 0.5f + (dx / c) * 0.5f;
      menu_y_ = menu_y_ * 0.5f + (-dy / c) * 0.5f;
      auto curve = [](float v) { return v == 0.0f ? 0.0f : std::copysign(0.25f + 0.75f * std::min(1.0f, std::abs(v)), v); };
      float mx = std::abs(menu_x_) > 0.02f ? curve(menu_x_) : 0.0f;
      float my = std::abs(menu_y_) > 0.02f ? curve(menu_y_) : 0.0f;
      if (std::abs(mx) > std::abs(lx)) lx = mx;
      if (std::abs(my) > std::abs(ly)) ly = my;
    }
    if (Bound(kFire)) buttons |= kA;
    if (Bound(kAim) || Bound(kMenu)) buttons |= kB;
    if (wheel_up && tap_lb_ == 0) tap_lb_ = 6;
    if (wheel_down && tap_rb_ == 0) tap_rb_ = 6;
    prev_switch_ = Bound(kWeaponSwitch);
    prev_heavy_ = Bound(kHeavy);
  }
  if (Bound(kJump)) buttons |= kA;
  if (Bound(kCrouch)) buttons |= kB;
  if (Bound(kSprint)) buttons |= kL3;
  if (in_control_) {
    // Reload and interact are one button on the pad (X: a tap reloads, a hold interacts); the game cannot tell them apart.
    if (Bound(kReload) || Bound(kInteract)) buttons |= kX;
    if (Bound(kGrenade)) buttons |= kLB;
    if (Bound(kMelee)) buttons |= kRB;
    if (Bound(kSuper)) buttons |= kLB | kRB;
  } else {
    // Menus (the user, 2026-10-28): the grenade and interact keys (Q / E) are the tabs, LB / RB like the wheel; the reload key (R)
    // is the menus' X (dismantle and the like). Super and melee do nothing here (they would press both tab buttons).
    if (Bound(kGrenade)) buttons |= kLB;
    if (Bound(kInteract)) buttons |= kRB;
    if (Bound(kReload)) buttons |= kX;
  }
  if (Bound(kGhost)) buttons |= kBack;
  if (Bound(kPadX)) buttons |= kX;
  if (Bound(kPadY)) buttons |= kY;
  if (Bound(kPadB)) buttons |= kB;
  if (Bound(kPadStart)) buttons |= kStart;
  if (Bound(kEmoteUp)) buttons |= kDpadUp;
  if (Bound(kEmoteDown)) buttons |= kDpadDown;
  if (Bound(kEmoteLeft)) buttons |= kDpadLeft;
  if (Bound(kEmoteRight)) buttons |= kDpadRight;
  if (Bound(kHighlight)) buttons |= kR3;
  if (tap_y_ > 0) {
    if (tap_y_ > 2) buttons |= kY;
    --tap_y_;
  }
  if (heavy_hold_ > 0 || Bound(kHeavy)) {
    buttons |= kY;
    if (heavy_hold_ > 0) --heavy_hold_;
  }
  if (tap_lb_ > 0) {
    if (tap_lb_ > 2) buttons |= kLB;
    --tap_lb_;
  }
  if (tap_rb_ > 0) {
    if (tap_rb_ > 2) buttons |= kRB;
    --tap_rb_;
  }

  pad.buttons = buttons;
  pad.left_trigger = lt;
  pad.right_trigger = rt;
  pad.thumb_lx = Axis(lx);
  pad.thumb_ly = Axis(ly);
  pad.thumb_rx = Axis(rx);
  pad.thumb_ry = Axis(ry);

  if (diag_ && patch_state_ == 1) {
    int16_t mrx = 0, mry = 0;
    XdrLastMergedRightStick(&mrx, &mry);
    XELOGI("XDR: kbm diag f={} mode={} ctl={} dx={:.2f} dy={:.2f} dyaw={:.6f} dpitch={:.6f} gate={} rs={},{} fire={} aim={} sprint={} "
           "a_count={} out={:04X} lt={} rt={} sword={}",
           frame_, mouse_mode_ ? "kbm" : "pad", in_control_ ? 1 : 0, dx, dy, diag_yaw, diag_pitch, look_override ? 1 : 0, mrx, mry,
           Bound(kFire) ? 1 : 0, Bound(kAim) ? 1 : 0, Bound(kSprint) ? 1 : 0, last_a_count_, buttons, lt, rt, sword_held_ ? 1 : 0);
  }

  if (s.test_mode.load() && frame_ - stats_frame_ >= 150) {
    XELOGI("XDR: kbm: stats frame {} mode {} control {} patch {} counts {:.0f} a_count {}", frame_,
           mouse_mode_ ? "kbm" : "pad", in_control_ ? 1 : 0, patch_state_, stats_counts_,
           patch_state_ == 1 ? ReadU32(kACount) : 0);
    stats_frame_ = frame_;
    stats_counts_ = 0.0;
  }
}

X_RESULT XdrKbmInputDriver::GetCapabilities(uint32_t user_index, uint32_t flags, X_INPUT_CAPABILITIES* out_caps) {
  if (user_index != 0) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  out_caps->type = 0x01;      // XINPUT_DEVTYPE_GAMEPAD
  out_caps->sub_type = 0x01;  // XINPUT_DEVSUBTYPE_GAMEPAD
  out_caps->flags = 0;
  out_caps->gamepad.buttons = 0xFFFF;
  out_caps->gamepad.left_trigger = 0xFF;
  out_caps->gamepad.right_trigger = 0xFF;
  out_caps->gamepad.thumb_lx = int16_t(0xFFFFu);
  out_caps->gamepad.thumb_ly = int16_t(0xFFFFu);
  out_caps->gamepad.thumb_rx = int16_t(0xFFFFu);
  out_caps->gamepad.thumb_ry = int16_t(0xFFFFu);
  out_caps->vibration.left_motor_speed = 0;
  out_caps->vibration.right_motor_speed = 0;
  return X_ERROR_SUCCESS;
}

X_RESULT XdrKbmInputDriver::GetState(uint32_t user_index, X_INPUT_STATE* out_state) {
  if (user_index != 0) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  // The frame logic always runs (the patch's gates must never go stale); while the system UI is up the game gets a neutral pad
  // and no mouse look.
  X_INPUT_GAMEPAD pad = {};
  active_ = is_active() || shared_->test_mode.load();
  Frame(pad);
  if (!active_) {
    pad = {};
  }
  if (out_state) {
    if (std::memcmp(&pad, &out_state->gamepad, sizeof(pad)) != 0) {
      ++packet_;
    }
    out_state->packet_number = packet_;
    out_state->gamepad = pad;
  }
  return X_ERROR_SUCCESS;
}

X_RESULT XdrKbmInputDriver::SetState(uint32_t user_index, X_INPUT_VIBRATION* vibration) {
  return user_index == 0 ? X_ERROR_SUCCESS : X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT XdrKbmInputDriver::GetKeystroke(uint32_t user_index, uint32_t flags, X_INPUT_KEYSTROKE* out_keystroke) {
  return user_index == 0 ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
}

}  // namespace xdr_kbm
}  // namespace hid
}  // namespace xe
