// Multiplayer image (the disc's bf2mc_mp\default.xbe): hooks into its code go here, X86_FUNC(sub_XXXXXXXX) at
// that image's addresses. The settings and host code in src/common are shared with the single player image.
#include <atomic>
#include <cstring>
#include <chrono>
#include <thread>

#include "core/log.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"

using namespace kernel;

namespace {

// The XACT engine, linked into this image, reads the audio chip's global sample counter (NV_PAPU_XGSCNT,
// 0xFE80200C, counting at 48 kHz) directly for its timers. The chip's registers become plain memory here with a
// host thread keeping that counter running.
constexpr uint32_t kApuBase = 0xFE800000, kApuSize = 0x80000, kApuSampleCount = 0xFE80200C;

void StartApuCounter() {
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;
    if (!mem::Commit(kApuBase, kApuSize)) {
        LOGE("mp: the audio chip's registers could not be mapped");
        return;
    }
    std::thread([] {
        auto start = std::chrono::steady_clock::now();
        for (;;) {
            auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
            W32(kApuSampleCount, uint32_t(us.count() * 48 / 1000));
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }).detach();
}

}  // namespace

// the file system plugin's init, the first to run: the image's host-side setup goes here
X86_EXTERN_FUNC(__imp__sub_00016B98);
X86_FUNC(sub_00016B98) {
    d3d::DrawPushedPrimitives(true);  // the menus and HUD push their own quads
    StartApuCounter();
    __imp__sub_00016B98(ctx, base);
}

// The heap's lists of small free blocks. malloc and free take the heap's critical section (453234) first, but
// XMemAlloc, XMemFree and D3D's own releases come here without it. On the console's one processor that was rarely
// noticed; with the threads really running at once, a shader assembled during a level load and the loading screen's
// thread took the same block, and the game crashed in a later malloc. So every way in holds the section, which its
// owner may enter again.
template <class F>
void HeapLocked(X86Context& ctx, F&& body) {
    bool ready = G<uint8_t>(0x453250);  // set up by the first malloc
    if (ready) CallGuest(ctx, R32(0x3C631C), {0x453234u});  // RtlEnterCriticalSection
    body();
    if (ready) CallGuest(ctx, R32(0x3C6318), {0x453234u});  // RtlLeaveCriticalSection
}
X86_EXTERN_FUNC(__imp__sub_0001F7BB);
X86_FUNC(sub_0001F7BB) {  // edi = size; eax = the block
    HeapLocked(ctx, [&] { __imp__sub_0001F7BB(ctx, base); });
}
X86_EXTERN_FUNC(__imp__sub_0001F8E8);
X86_FUNC(sub_0001F8E8) {  // eax = the block
    HeapLocked(ctx, [&] { __imp__sub_0001F8E8(ctx, base); });
}

// DirectSound voice setters the XACT engine calls past the public API. This runtime plays DirectSound on the host
// and has no Xbox voice behind these objects, so the setters it does not reproduce return DS_OK and change nothing:
// pitch and LFO (the engine's pitch variation and vibrato go unheard), a stream's output buffer, the 3D voice data
// and one voice flag (2CC58E, not identified yet). Each is (this, value), callee pops 8. The stream ones are hooked at
// their jump thunks, which the recompiler compiled with the body inlined.
#define MP_DSOUND_STUB(va, what)                         \
    X86_FUNC(sub_##va) {                                 \
        LOG_FIRST(4, "mp: dsound %s ignored", what);     \
        Return(ctx, 0, 2);                               \
    }
MP_DSOUND_STUB(002CD838, "stream SetPitch")
MP_DSOUND_STUB(002CD83D, "stream SetLFO")
MP_DSOUND_STUB(002CD878, "stream Set3DVoiceData")
MP_DSOUND_STUB(002CD87D, "stream setter 2CC58E")
MP_DSOUND_STUB(002CE208, "stream SetOutputBuffer")
MP_DSOUND_STUB(002CCFEC, "buffer SetPitch")
MP_DSOUND_STUB(002CD03A, "buffer SetLFO")
MP_DSOUND_STUB(002CD20E, "buffer Set3DVoiceData")
MP_DSOUND_STUB(002CD25C, "buffer setter 2CC58E")

// GetVoiceProperties(this, DSVOICEPROPS*): the voice's mix bins and pitch. XACT copies the bins to a stack array of
// eight and loops over the count, so an unwritten struct runs it off the stack. No bins and no pitch offset: XACT then
// leaves the bin volumes alone.
#define MP_DSOUND_VOICE_PROPS(va)                     \
    X86_FUNC(sub_##va) {                              \
        uint32_t props = R32(ctx.esp + 8);            \
        if (props) std::memset(HostPtr(props), 0, 0x50); \
        Return(ctx, 0, 2);                            \
    }
MP_DSOUND_VOICE_PROPS(002CD873)  // stream
MP_DSOUND_VOICE_PROPS(002CD1C0)  // buffer

// D3D's lazy state flush (CDevice::SetStateVB calls it before a draw or a raw push): it writes the dirty texture,
// shader and render states to the hardware from the device's own copies. The runtime keeps the GPU state from the
// HLE calls instead, so the flush only clears the dirty bits, as the original does on its way out.
X86_FUNC(sub_003B1A60) {
    constexpr uint32_t kDirtyFlags = 0x3BC250;
    W32(kDirtyFlags, R32(kDirtyFlags) & 0xC0000070u);
    Return(ctx, 0, 0);
}

// The video overlay: the XMV player (the attract video the menu starts when left idle) hands each decoded frame to
// D3DDevice_UpdateOverlay, which programs the NV2A's video scaler registers. This runtime has no overlay plane, so the
// frame is dropped and the video plays unseen; GetOverlayUpdateStatus reports every update as taken at once.
X86_FUNC(sub_003B8280) {  // UpdateOverlay(surface, src, dst, color_key_enable, color_key)
    LOG_FIRST(1, "mp: video overlay frames are not shown");
    Return(ctx, 0, 5);
}
X86_FUNC(sub_003B8460) {  // GetOverlayUpdateStatus()
    Return(ctx, 1, 0);
}
