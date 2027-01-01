// XAM (system UI / input / profile) imports. Input is backed by
// runtime/input (SDL2 controllers + keyboard & mouse). Everything else falls
// through to the weak stubs, which return 0 (ERROR_SUCCESS).
#include "runtime/guest.h"
#include "runtime/input/input.h"
#include "runtime/loader.h"

using namespace acme;

namespace
{
    constexpr uint32_t ERROR_EMPTY = 0x10D2;
    constexpr uint32_t XUSER_INDEX_ANY = 0xFF;

    // X_INPUT_STATE: { be32 dwPacketNumber; XINPUT_GAMEPAD Gamepad; }
    // XINPUT_GAMEPAD: { be16 wButtons; u8 LT; u8 RT; be16 LX, LY, RX, RY; }
    void WriteGamepad(uint32_t at, const input::PadState& p)
    {
        Write16(at + 0, p.buttons);
        Write8(at + 2, p.leftTrigger);
        Write8(at + 3, p.rightTrigger);
        Write16(at + 4, uint16_t(p.lx));
        Write16(at + 6, uint16_t(p.ly));
        Write16(at + 8, uint16_t(p.rx));
        Write16(at + 10, uint16_t(p.ry));
    }

    uint32_t g_packet[input::kMaxUsers] = {};
    uint16_t g_lastButtons[input::kMaxUsers] = {};

    uint32_t GetKeystroke(uint32_t user, uint32_t out, uint32_t* userOut)
    {
        if (user != XUSER_INDEX_ANY && !input::GetState(user).connected)
            return status::ERROR_DEVICE_NOT_CONNECTED;
        input::Keystroke k{};
        if (!input::PopKeystroke(user, k))
            return ERROR_EMPTY;
        // XINPUT_KEYSTROKE { be16 VirtualKey; be16 Unicode; be16 Flags; u8 UserIndex; u8 HidCode; }
        Write16(out + 0, k.virtualKey);
        Write16(out + 2, 0);
        Write16(out + 4, k.flags);
        Write8(out + 6, k.user);
        Write8(out + 7, 0);
        if (userOut) *userOut = k.user;
        return status::ERROR_SUCCESS;
    }
}

// XamInputGetState(DWORD UserIndex, DWORD Flags, PXINPUT_STATE)
PPC_FUNC(__imp__XamInputGetState)
{
    const uint32_t user = ctx.r3.u32, state = ctx.r5.u32;
    const input::PadState pad = input::GetState(user);
    if (user >= input::kMaxUsers || !pad.connected || state == 0)
    {
        ctx.r3.u64 = status::ERROR_DEVICE_NOT_CONNECTED;
        return;
    }
    // The packet number must change whenever the state changes; games skip
    // processing when it doesn't.
    if (pad.buttons != g_lastButtons[user] || pad.lx || pad.ly || pad.rx || pad.ry || pad.leftTrigger || pad.rightTrigger)
        g_packet[user]++;
    g_lastButtons[user] = pad.buttons;
    Write32(state, g_packet[user]);
    WriteGamepad(state + 4, pad);
    ctx.r3.u64 = status::ERROR_SUCCESS;
}

// XamInputGetCapabilities(DWORD UserIndex, DWORD Flags, PXINPUT_CAPABILITIES)
PPC_FUNC(__imp__XamInputGetCapabilities)
{
    const uint32_t user = ctx.r3.u32, caps = ctx.r5.u32;
    if (user >= input::kMaxUsers || caps == 0 || !input::GetState(user).connected)
    {
        ctx.r3.u64 = status::ERROR_DEVICE_NOT_CONNECTED;
        return;
    }
    // XINPUT_CAPABILITIES { u8 Type; u8 SubType; be16 Flags; XINPUT_GAMEPAD Gamepad; XINPUT_VIBRATION Vibration; }
    std::memset(ToHost(caps), 0, 0x14);
    Write8(caps + 0, 1);  // XINPUT_DEVTYPE_GAMEPAD
    Write8(caps + 1, 1);  // XINPUT_DEVSUBTYPE_GAMEPAD
    input::PadState all;
    all.buttons = 0xF3FF; all.leftTrigger = all.rightTrigger = 0xFF;
    all.lx = all.ly = all.rx = all.ry = int16_t(0xFFC0);
    WriteGamepad(caps + 4, all);
    Write16(caps + 0x10, 0xFFFF);
    Write16(caps + 0x12, 0xFFFF);
    ctx.r3.u64 = status::ERROR_SUCCESS;
}

// XamInputSetState(DWORD UserIndex, DWORD Flags, PXINPUT_VIBRATION { be16 Left; be16 Right; })
PPC_FUNC(__imp__XamInputSetState)
{
    const uint32_t user = ctx.r3.u32, vib = ctx.r5.u32;
    if (user >= input::kMaxUsers || !input::GetState(user).connected)
    {
        ctx.r3.u64 = status::ERROR_DEVICE_NOT_CONNECTED;
        return;
    }
    if (vib)
        input::SetVibration(user, Read16(vib), Read16(vib + 2));
    ctx.r3.u64 = status::ERROR_SUCCESS;
}

// XamInputGetKeystroke(DWORD UserIndex, DWORD Flags, PXINPUT_KEYSTROKE)
PPC_FUNC(__imp__XamInputGetKeystroke)
{
    ctx.r3.u64 = GetKeystroke(ctx.r3.u32, ctx.r5.u32, nullptr);
}

// XamInputGetKeystrokeEx(PDWORD UserIndex (in/out), DWORD Flags, PXINPUT_KEYSTROKE)
PPC_FUNC(__imp__XamInputGetKeystrokeEx)
{
    const uint32_t userPtr = ctx.r3.u32;
    uint32_t user = userPtr ? Read32(userPtr) : XUSER_INDEX_ANY;
    const uint32_t result = GetKeystroke(user, ctx.r5.u32, &user);
    if (result == status::ERROR_SUCCESS && userPtr)
        Write32(userPtr, user);
    ctx.r3.u64 = result;
}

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
