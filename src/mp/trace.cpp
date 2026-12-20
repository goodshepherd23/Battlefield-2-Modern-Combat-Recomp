// Development tracing for the multiplayer image: the game's own debug messages, which the retail build hands to an
// empty method, and every state machine transition (menus, the server connection). Off unless BF2MC_MP_TRACE is set.
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/log.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

using namespace kernel;

namespace {

bool Tracing() {
    static const bool on = std::getenv("BF2MC_MP_TRACE") != nullptr;
    return on;
}

bool Readable(uint32_t va) { return va >= 0x10000 && va < 0x08000000; }

// the engine's string: allocator, then 16 bytes inline or a pointer, size, capacity
std::string EngineString(uint32_t s) {
    if (!Readable(s)) return "?";
    uint32_t size = R32(s + 0x14), cap = R32(s + 0x18);
    uint32_t text = cap >= 16 ? R32(s + 4) : s + 4;
    if (size > 200 || !Readable(text)) return "?";
    return ReadCString(text, size + 1);
}

std::string StateName(uint32_t state) { return state ? EngineString(state + 4) : "none"; }

}  // namespace

// the application object's log(const char*), an empty method shared with other classes
constexpr uint32_t kApplication = 0x45C3B8;
X86_FUNC(sub_001B072B) {
    if (Tracing() && ctx.ecx == R32(kApplication)) {
        uint32_t text = R32(ctx.esp + 4);
        if (Readable(text)) LOGE("game: %s", ReadCString(text, 300).c_str());
    }
    Return(ctx, 0, 1);
}

// StateMachine::post(event): looks the transition up, leaves the current state and enters the next
X86_EXTERN_FUNC(__imp__sub_0005910A);
X86_FUNC(sub_0005910A) {
    if (!Tracing()) return __imp__sub_0005910A(ctx, base);
    uint32_t machine = ctx.ecx, event = R32(ctx.esp + 4) & 0xFF, from = R32(machine + 0x14), caller = R32(ctx.esp);
    __imp__sub_0005910A(ctx, base);
    uint32_t to = R32(machine + 0x14);
    LOGE("state: %08X event %u '%s' -> '%s' (from %08X)", machine, event, StateName(from).c_str(),
         StateName(to).c_str(), caller);
}
