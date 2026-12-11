// The phone frontend's cheat menu: the G2RE52 (USA) Gecko codes that can take
// effect in a recompilation, from the ShrekBoards/Dolphin set
// (github.com/ShrekBoards/patches, gamecube/G2RE52.ini -- the same list Dolphin
// ships). Two kinds:
//
//   SkipCall -- the competitive codes (kirby): each nops one `bl` in the guest.
//     A recompilation runs translated C, not PowerPC bytes, so the byte patch
//     itself would do nothing; the runtime takes the equivalent at the callee's
//     entry instead (cheat_skip_call in cpu.cpp, ids in recomp.h).
//   Write32  -- a plain memory write (EIREXE's codes): applied by a poller in
//     phone_main.cpp (mem_w32) so a value the game clears while booting is put
//     back. `addr` is the Gecko address (0x80000000 | the code's 24-bit field).
//
// The rest of that published set patches instructions for effects this frontend
// already provides another way (16:9 widescreen is a settings row; Force PAL60
// targets a PAL disc) or replaces a stage by inserted code, which cannot run
// here. They are deliberately not listed: a toggle that does nothing is worse
// than no toggle.
#pragma once
#include <cstdint>

namespace ui {

enum class CheatKind : uint8_t { SkipCall, Write32 };

struct CheatDef {
    const char* key;    // settings.ini: [cheats] <key> = 1
    const char* name;   // the menu row
    CheatKind kind;
    int skip_id;        // SkipCall: CHEAT_SKIP_* id (recomp.h)
    uint32_t addr;      // Write32: guest address
    uint32_t value;     // Write32: value to hold there
};

inline constexpr CheatDef kCheats[] = {
    {"unlock_everything", "Unlock Everything", CheatKind::Write32, -1, 0x8047B200u, 1u},
    {"disable_items", "Disable Items (competitive)", CheatKind::SkipCall, 0, 0, 0},
    {"disable_triggers", "Disable Triggers (competitive)", CheatKind::SkipCall, 1, 0, 0},
    {"disable_spitters", "Disable Spitters - Slam Events (competitive)", CheatKind::SkipCall, 2, 0, 0},
    {"debug_camera", "Debug Camera", CheatKind::Write32, -1, 0x8047B20Cu, 1u},
};
inline constexpr int kNumCheats = (int)(sizeof(kCheats) / sizeof(kCheats[0]));

// The Cheats page's hint line.
inline constexpr const char* kCheatsHint =
    "Competitive set by kirby (ShrekBoards); unlocks/camera by EIREXE. Applies to the next game started.";

}  // namespace ui
