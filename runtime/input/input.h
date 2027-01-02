#pragma once
// Input: game controllers (SDL2 GameController: Xbox, PlayStation, Switch Pro
// and generic pads) plus keyboard & mouse, all presented to the game as Xbox
// 360 pads through XamInputGetState / XamInputGetKeystroke / XamInputSetState.
//
// Controllers take user slots 0..3 in the order they connect. Keyboard &
// mouse drive one slot (config/input.toml, user_index) and are merged with a
// controller in that slot, so both can be used at once.
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace acme::input
{
    // XINPUT_GAMEPAD button bits
    enum : uint16_t
    {
        kDpadUp = 0x0001, kDpadDown = 0x0002, kDpadLeft = 0x0004, kDpadRight = 0x0008,
        kStart = 0x0010, kBack = 0x0020, kLeftThumb = 0x0040, kRightThumb = 0x0080,
        kLeftShoulder = 0x0100, kRightShoulder = 0x0200,
        kA = 0x1000, kB = 0x2000, kX = 0x4000, kY = 0x8000,
    };

    struct PadState
    {
        bool connected = false;
        uint16_t buttons = 0;
        uint8_t leftTrigger = 0, rightTrigger = 0;
        int16_t lx = 0, ly = 0, rx = 0, ry = 0; // XInput convention: +Y is up
    };

    // XINPUT_KEYSTROKE, as XamInputGetKeystroke returns it
    struct Keystroke
    {
        uint16_t virtualKey; // VK_PAD_*
        uint16_t flags;      // 1 = key down, 2 = key up
        uint8_t user;
    };

    constexpr uint32_t kMaxUsers = 4;

    struct Options
    {
        std::filesystem::path bindings = "config/input.toml";
        bool headless = false;  // no window: controllers only (keyboard/mouse need a focused window)
        bool fullscreen = false;
    };

    // Initialises SDL, opens the window and connected controllers, loads bindings.
    bool Init(const Options& options);

    // Main-thread loop: pumps SDL events and samples input until `keepRunning`
    // returns false or the window is closed. Returns false if the user closed the window.
    bool RunEventLoop(const std::function<bool()>& keepRunning);

    void Shutdown();

    // A frame to show (RGBA8, R in the lowest byte, rows top to bottom). Any
    // thread; the main loop shows the latest one, aspect-fitted to the window.
    void SubmitFrame(uint32_t width, uint32_t height, std::vector<uint32_t>&& pixels);

    // ---- Called from guest threads (kernel/xam.cpp) ----------------------------
    PadState GetState(uint32_t user);
    void SetVibration(uint32_t user, uint16_t leftMotor, uint16_t rightMotor);
    // user 0xFF = any. Returns false when the queue is empty.
    bool PopKeystroke(uint32_t user, Keystroke& out);

    // ---- Bindings (config/input.toml) ------------------------------------------
    enum Control
    {
        kCtlA, kCtlB, kCtlX, kCtlY, kCtlLB, kCtlRB, kCtlLT, kCtlRT, kCtlStart, kCtlBack,
        kCtlLThumb, kCtlRThumb, kCtlDpadUp, kCtlDpadDown, kCtlDpadLeft, kCtlDpadRight,
        kCtlLsUp, kCtlLsDown, kCtlLsLeft, kCtlLsRight, kCtlRsUp, kCtlRsDown, kCtlRsLeft, kCtlRsRight,
        kControlCount
    };

    struct Binding
    {
        std::vector<int> scancodes; // SDL_Scancode values
        uint32_t mouseMask = 0;     // SDL_BUTTON(...) bits
        bool wheelUp = false, wheelDown = false;
    };

    struct Bindings
    {
        bool kbmEnabled = true;
        uint32_t kbmUser = 0;
        bool mouseLook = true;
        float mouseSensitivity = 1.0f;
        bool invertY = false;
        bool captureMouse = true;
        float walkScale = 0.5f;     // stick deflection while the walk key is held
        std::vector<int> walkKeys;
        Binding controls[kControlCount];
    };

    // Built-in defaults (the same as the shipped config/input.toml).
    Bindings DefaultBindings();
    // Loads a TOML file over the defaults. Unknown key names are reported in `error`.
    bool LoadBindings(const std::filesystem::path& path, Bindings& out, std::string& error);

    // ---- Pure mapping, exposed for tests ---------------------------------------
    struct KbmSample
    {
        const uint8_t* keys = nullptr;  // SDL scancode states
        int keyCount = 0;
        uint32_t mouseButtons = 0;      // SDL_BUTTON masks
        float mouseDx = 0, mouseDy = 0; // relative motion since the last sample, pixels
        float seconds = 1.0f / 120.0f;  // time since the last sample
        int wheel = 0;                  // wheel clicks since the last sample (+ = up)
    };
    // smoothRx/Ry carry the mouse-look filter state between samples.
    PadState MapKeyboardMouse(const Bindings& bindings, const KbmSample& sample, float& smoothRx, float& smoothRy);
    PadState Merge(const PadState& a, const PadState& b);
    uint16_t VirtualKeyForButton(uint16_t button);
}
