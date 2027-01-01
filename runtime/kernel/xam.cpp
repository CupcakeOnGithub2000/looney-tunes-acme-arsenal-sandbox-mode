// XAM (system UI / input / profile) imports that affect boot. Everything else
// falls through to the weak stubs, which return 0 (ERROR_SUCCESS).
#include "runtime/guest.h"
#include "runtime/loader.h"

using namespace acme;

// XamInputGetState(DWORD UserIndex, DWORD Flags, PXINPUT_STATE)
// Reports one connected pad with nothing pressed on user 0 so the game does
// not stop at "reconnect controller". Connect a real pad (SDL) here later.
PPC_FUNC(__imp__XamInputGetState)
{
    const uint32_t user = ctx.r3.u32, state = ctx.r5.u32;
    if (user != 0 || state == 0)
    {
        ctx.r3.u64 = status::ERROR_DEVICE_NOT_CONNECTED;
        return;
    }
    static uint32_t packet = 0;
    std::memset(ToHost(state), 0, 0x10);
    Write32(state, ++packet); // dwPacketNumber; XINPUT_GAMEPAD follows (all zero)
    ctx.r3.u64 = status::ERROR_SUCCESS;
}

// XamInputGetCapabilities(DWORD UserIndex, DWORD Flags, PXINPUT_CAPABILITIES)
PPC_FUNC(__imp__XamInputGetCapabilities)
{
    const uint32_t user = ctx.r3.u32, caps = ctx.r5.u32;
    if (user != 0 || caps == 0)
    {
        ctx.r3.u64 = status::ERROR_DEVICE_NOT_CONNECTED;
        return;
    }
    std::memset(ToHost(caps), 0, 0x14);
    Write8(caps + 0, 1);       // Type: XINPUT_DEVTYPE_GAMEPAD
    Write8(caps + 1, 1);       // SubType: XINPUT_DEVSUBTYPE_GAMEPAD
    Write16(caps + 4, 0xF3FF); // all buttons
    ctx.r3.u64 = status::ERROR_SUCCESS;
}

PPC_FUNC(__imp__XamInputSetState) { ctx.r3.u64 = status::ERROR_SUCCESS; }

// XamGetSystemVersion() -> 2.0.17559.0
PPC_FUNC(__imp__XamGetSystemVersion) { ctx.r3.u64 = (2u << 28) | (0u << 24) | (17559u << 8); }

// XamLoaderGetLaunchDataSize(PDWORD): no launch data
PPC_FUNC(__imp__XamLoaderGetLaunchDataSize)
{
    if (ctx.r3.u32) Write32(ctx.r3.u32, 0);
    ctx.r3.u64 = 0x80070490; // HRESULT_FROM_WIN32(ERROR_NOT_FOUND)
}

PPC_FUNC(__imp__XGetAVPack) { ctx.r3.u64 = 6; /* HDMI */ }
PPC_FUNC(__imp__XGetGameRegion) { ctx.r3.u64 = 0xFFFF; }
PPC_FUNC(__imp__XGetLanguage) { ctx.r3.u64 = 1; /* English */ }
PPC_FUNC(__imp__XamGetCurrentTitleId) { ctx.r3.u64 = g_image.titleId; }
