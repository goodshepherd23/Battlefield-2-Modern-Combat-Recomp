// Controls in the multiplayer image: the play layout of src/common (Call of Duty pad layout, keyboard, mouse look)
// is switched on while the local player has something to steer, as src/game/hooks.cpp does for single player.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include "core/log.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

using namespace kernel;

namespace game {
extern uint64_t g_camera_ms;
bool TakeMouse(float& yaw, float& pitch, bool aiming);
bool MouseRight();
uint32_t g_play_buttons = 0;  // the buttons the game sees while playing: 0x100 fire, 0x10000 weapon pick
}  // namespace game

namespace {

float F32(uint32_t va) {
    float f;
    std::memcpy(&f, HostPtr(va), 4);
    return f;
}
uint8_t R8(uint32_t va) { return *static_cast<const uint8_t*>(HostPtr(va)); }
void SetF32(uint32_t va, float f) { std::memcpy(HostPtr(va), &f, 4); }

// the listener on top of the input stack (vector at 0x458900 of listener, priority): the menus push theirs at 0x40
bool MenuOpen() {
    uint32_t begin = R32(0x458900), end = R32(0x458904);
    return begin && end > begin && R32(end - 4) >= 0x40;
}

}  // namespace

// The local player's controls, once a frame (stack: player, dt): player +0x7C the soldier on foot, +0x88 what is
// steered. The soldier's aim is in the weapon held (+0x158 indexed by +0x140's +4), its +4: yaw +0x10, pitch +0x14.
// The mouse turns it here, one to one, before the stick's own turn is added.
X86_EXTERN_FUNC(__imp__sub_00121C3B);
X86_FUNC(sub_00121C3B) {
    uint32_t player = R32(ctx.esp + 4);
    uint32_t soldier = R32(player + 0x7C), steered = R32(player + 0x88);
    if (steered && !MenuOpen()) {
        game::g_camera_ms = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
        float turn = 0, tilt = 0;
        if (game::TakeMouse(turn, tilt, game::MouseRight()) && soldier && steered == soldier + 8) {
            uint32_t weapons = R32(soldier + 0x158), selection = R32(soldier + 0x140);
            uint32_t weapon = weapons && selection ? R32(weapons + 4 * R32(selection + 4)) : 0;
            if (uint32_t aim = weapon ? R32(weapon + 4) : 0) {
                constexpr float kPi = 3.14159265f, kLimit = 1.45f;
                SetF32(aim + 0x10, std::remainder(F32(aim + 0x10) + turn, 2 * kPi));
                SetF32(aim + 0x14, std::clamp(F32(aim + 0x14) - tilt, -kLimit, kLimit));
            }
        }
    }
    __imp__sub_00121C3B(ctx, base);
}

// The weapon pick (esi: +4 weapon held, +8 pick, +0x48 seconds held, +0x4C open; eax: input history, +0xB8 the input):
// the button held opens the wheel, the stick points at a weapon. Let go at once without one, the game takes the first;
// here it takes the next, as single player does.
X86_EXTERN_FUNC(__imp__sub_001890E9);
X86_FUNC(sub_001890E9) {
    constexpr uint32_t kPickHeld = 1u << 0x10, kSlots = 5;
    uint32_t pick = ctx.esi, input = R32(ctx.eax + 0xB8);
    if (!(R32(input + 0x24) & kPickHeld) && R8(pick + 0x4C) == 1 && R32(pick + 8) == 0 && F32(pick + 0x48) < 0.25f &&
        R8(pick + 0x4D))
        W32(pick + 8, (R32(pick + 4) + 1) % kSlots);
    __imp__sub_001890E9(ctx, base);
}

// Fills the player's input for a frame (stack: the input, buttons at +0x24).
X86_EXTERN_FUNC(__imp__sub_001EB64F);
X86_FUNC(sub_001EB64F) {
    uint32_t input = R32(ctx.esp + 4);
    __imp__sub_001EB64F(ctx, base);
    game::g_play_buttons = R32(input + 0x24);
}
