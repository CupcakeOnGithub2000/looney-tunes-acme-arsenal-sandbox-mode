#include "runtime/input/input.h"

#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>

// Defined in runtime/guest.cpp. Declared here rather than by including
// guest.h, which needs the generated code, so this file builds (and its test
// runs) before codegen.
namespace acme
{
    void Log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
}

namespace acme::input
{
    namespace
    {
        const char* const kControlNames[kControlCount] = {
            "a", "b", "x", "y", "lb", "rb", "lt", "rt", "start", "back",
            "lthumb", "rthumb", "dpad_up", "dpad_down", "dpad_left", "dpad_right",
            "ls_up", "ls_down", "ls_left", "ls_right", "rs_up", "rs_down", "rs_left", "rs_right",
        };

        // Button controls in kControl order, as XINPUT_GAMEPAD bits (0 = analog/trigger).
        const uint16_t kControlButton[kControlCount] = {
            kA, kB, kX, kY, kLeftShoulder, kRightShoulder, 0, 0, kStart, kBack,
            kLeftThumb, kRightThumb, kDpadUp, kDpadDown, kDpadLeft, kDpadRight,
        };

        // Default keyboard & mouse layout (mirrors config/input.toml).
        const std::unordered_map<std::string, std::vector<const char*>> kDefaultLayout = {
            { "a", { "Space" } },
            { "b", { "Left Ctrl", "C" } },
            { "x", { "E" } },
            { "y", { "R" } },
            { "lb", { "Q", "Wheel Up" } },
            { "rb", { "F", "Wheel Down" } },
            { "lt", { "Mouse Right" } },
            { "rt", { "Mouse Left" } },
            { "start", { "Escape", "Return" } },
            { "back", { "Tab" } },
            { "lthumb", { "Left Shift" } },
            { "rthumb", { "Mouse Middle", "V" } },
            { "dpad_up", { "Up", "1" } },
            { "dpad_down", { "Down", "2" } },
            { "dpad_left", { "Left", "3" } },
            { "dpad_right", { "Right", "4" } },
            { "ls_up", { "W" } },
            { "ls_down", { "S" } },
            { "ls_left", { "A" } },
            { "ls_right", { "D" } },
            { "rs_up", { "I" } },
            { "rs_down", { "K" } },
            { "rs_left", { "J" } },
            { "rs_right", { "L" } },
        };

        bool AddInput(Binding& b, const std::string& name)
        {
            if (name == "Mouse Left")   { b.mouseMask |= SDL_BUTTON(SDL_BUTTON_LEFT); return true; }
            if (name == "Mouse Right")  { b.mouseMask |= SDL_BUTTON(SDL_BUTTON_RIGHT); return true; }
            if (name == "Mouse Middle") { b.mouseMask |= SDL_BUTTON(SDL_BUTTON_MIDDLE); return true; }
            if (name == "Mouse X1")     { b.mouseMask |= SDL_BUTTON(SDL_BUTTON_X1); return true; }
            if (name == "Mouse X2")     { b.mouseMask |= SDL_BUTTON(SDL_BUTTON_X2); return true; }
            if (name == "Wheel Up")     { b.wheelUp = true; return true; }
            if (name == "Wheel Down")   { b.wheelDown = true; return true; }
            const SDL_Scancode sc = SDL_GetScancodeFromName(name.c_str());
            if (sc == SDL_SCANCODE_UNKNOWN)
                return false;
            b.scancodes.push_back(int(sc));
            return true;
        }

        bool Held(const Binding& b, const KbmSample& s)
        {
            for (int sc : b.scancodes)
                if (sc < s.keyCount && s.keys[sc])
                    return true;
            if (b.mouseMask & s.mouseButtons)
                return true;
            return (b.wheelUp && s.wheel > 0) || (b.wheelDown && s.wheel < 0);
        }

        int16_t ToAxis(float v)
        {
            v = std::clamp(v, -1.0f, 1.0f);
            return int16_t(std::lround(v * 32767.0f));
        }

        // ---- Live state -----------------------------------------------------------
        struct Controller
        {
            SDL_GameController* handle = nullptr;
            SDL_JoystickID instance = -1;
            uint32_t user = 0;
        };

        std::mutex g_mutex;
        Bindings g_bindings;
        std::array<PadState, kMaxUsers> g_pads{};
        std::array<uint16_t, kMaxUsers> g_lastButtons{};
        std::array<uint8_t, kMaxUsers> g_lastTriggers{}; // bit0 = LT held, bit1 = RT held
        std::deque<Keystroke> g_keystrokes;
        std::vector<Controller> g_controllers;
        std::array<std::pair<uint16_t, uint16_t>, kMaxUsers> g_vibration{};
        std::array<bool, kMaxUsers> g_vibrationDirty{};

        SDL_Window* g_window = nullptr;
        SDL_Renderer* g_renderer = nullptr;
        bool g_headless = false;
        bool g_mouseCaptured = false;
        float g_smoothRx = 0, g_smoothRy = 0;
        int g_wheel = 0;
        uint32_t g_ignoredMouseButtons = 0; // the click that captured the mouse, until released

        uint32_t FreeUserSlot()
        {
            for (uint32_t u = 0; u < kMaxUsers; u++)
            {
                const bool taken = std::any_of(g_controllers.begin(), g_controllers.end(),
                    [u](const Controller& c) { return c.user == u; });
                if (!taken)
                    return u;
            }
            return kMaxUsers;
        }

        void OpenController(int deviceIndex)
        {
            if (!SDL_IsGameController(deviceIndex))
                return;
            SDL_GameController* gc = SDL_GameControllerOpen(deviceIndex);
            if (gc == nullptr)
                return;
            const SDL_JoystickID id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(gc));
            std::lock_guard lock(g_mutex);
            if (std::any_of(g_controllers.begin(), g_controllers.end(), [id](const Controller& c) { return c.instance == id; }))
            {
                SDL_GameControllerClose(gc);
                return;
            }
            const uint32_t user = FreeUserSlot();
            if (user >= kMaxUsers)
            {
                SDL_GameControllerClose(gc);
                return;
            }
            g_controllers.push_back({ gc, id, user });
            SDL_GameControllerSetPlayerIndex(gc, int(user));
            Log("controller connected: \"%s\" -> player %u", SDL_GameControllerName(gc), user + 1);
        }

        void CloseController(SDL_JoystickID id)
        {
            std::lock_guard lock(g_mutex);
            auto it = std::find_if(g_controllers.begin(), g_controllers.end(), [id](const Controller& c) { return c.instance == id; });
            if (it == g_controllers.end())
                return;
            Log("controller disconnected from player %u", it->user + 1);
            SDL_GameControllerClose(it->handle);
            g_controllers.erase(it);
        }

        PadState ReadController(SDL_GameController* gc)
        {
            PadState p;
            p.connected = true;
            struct { SDL_GameControllerButton sdl; uint16_t bit; } const map[] = {
                { SDL_CONTROLLER_BUTTON_A, kA }, { SDL_CONTROLLER_BUTTON_B, kB },
                { SDL_CONTROLLER_BUTTON_X, kX }, { SDL_CONTROLLER_BUTTON_Y, kY },
                { SDL_CONTROLLER_BUTTON_LEFTSHOULDER, kLeftShoulder }, { SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, kRightShoulder },
                { SDL_CONTROLLER_BUTTON_START, kStart }, { SDL_CONTROLLER_BUTTON_BACK, kBack },
                { SDL_CONTROLLER_BUTTON_LEFTSTICK, kLeftThumb }, { SDL_CONTROLLER_BUTTON_RIGHTSTICK, kRightThumb },
                { SDL_CONTROLLER_BUTTON_DPAD_UP, kDpadUp }, { SDL_CONTROLLER_BUTTON_DPAD_DOWN, kDpadDown },
                { SDL_CONTROLLER_BUTTON_DPAD_LEFT, kDpadLeft }, { SDL_CONTROLLER_BUTTON_DPAD_RIGHT, kDpadRight },
            };
            for (const auto& m : map)
                if (SDL_GameControllerGetButton(gc, m.sdl))
                    p.buttons |= m.bit;

            auto axis = [gc](SDL_GameControllerAxis a) { return int(SDL_GameControllerGetAxis(gc, a)); };
            // SDL: +Y is down. XInput: +Y is up.
            p.lx = int16_t(std::clamp(axis(SDL_CONTROLLER_AXIS_LEFTX), -32767, 32767));
            p.ly = int16_t(std::clamp(-axis(SDL_CONTROLLER_AXIS_LEFTY), -32767, 32767));
            p.rx = int16_t(std::clamp(axis(SDL_CONTROLLER_AXIS_RIGHTX), -32767, 32767));
            p.ry = int16_t(std::clamp(-axis(SDL_CONTROLLER_AXIS_RIGHTY), -32767, 32767));
            p.leftTrigger = uint8_t(std::clamp(axis(SDL_CONTROLLER_AXIS_TRIGGERLEFT), 0, 32767) * 255 / 32767);
            p.rightTrigger = uint8_t(std::clamp(axis(SDL_CONTROLLER_AXIS_TRIGGERRIGHT), 0, 32767) * 255 / 32767);
            return p;
        }

        void SetMouseCapture(bool capture)
        {
            if (g_headless || g_window == nullptr)
                return;
            g_mouseCaptured = capture;
            SDL_SetRelativeMouseMode(capture ? SDL_TRUE : SDL_FALSE);
            SDL_GetRelativeMouseState(nullptr, nullptr); // drop motion made while uncaptured: no camera jump
            g_smoothRx = g_smoothRy = 0;
            SDL_SetWindowTitle(g_window, capture
                ? "Looney Tunes: Acme Arsenal (recompiled) - F1 releases the mouse"
                : "Looney Tunes: Acme Arsenal (recompiled) - click to capture the mouse");
        }

        // Called with g_mutex held. Turns button/trigger edges into keystrokes.
        void QueueKeystrokes(uint32_t user, const PadState& p)
        {
            const uint16_t changed = p.buttons ^ g_lastButtons[user];
            for (uint16_t bit = 1; bit != 0; bit <<= 1)
            {
                if (!(changed & bit) || VirtualKeyForButton(bit) == 0)
                    continue;
                g_keystrokes.push_back({ VirtualKeyForButton(bit), uint16_t((p.buttons & bit) ? 1 : 2), uint8_t(user) });
            }
            const uint8_t triggers = (p.leftTrigger > 30 ? 1 : 0) | (p.rightTrigger > 30 ? 2 : 0);
            const uint8_t tChanged = triggers ^ g_lastTriggers[user];
            if (tChanged & 1) g_keystrokes.push_back({ 0x5806, uint16_t((triggers & 1) ? 1 : 2), uint8_t(user) });
            if (tChanged & 2) g_keystrokes.push_back({ 0x5807, uint16_t((triggers & 2) ? 1 : 2), uint8_t(user) });
            g_lastButtons[user] = p.buttons;
            g_lastTriggers[user] = triggers;
            while (g_keystrokes.size() > 64)
                g_keystrokes.pop_front();
        }

        void Sample(float seconds)
        {
            int dx = 0, dy = 0;
            uint32_t mouseButtons = (g_headless || !g_mouseCaptured) ? 0 : SDL_GetRelativeMouseState(&dx, &dy);
            mouseButtons &= ~g_ignoredMouseButtons;
            if (!g_mouseCaptured) { dx = 0; dy = 0; }

            int keyCount = 0;
            const uint8_t* keys = g_headless ? nullptr : SDL_GetKeyboardState(&keyCount);
            const bool focused = g_window && (SDL_GetWindowFlags(g_window) & SDL_WINDOW_INPUT_FOCUS);

            std::lock_guard lock(g_mutex);
            std::array<PadState, kMaxUsers> pads{};
            for (const auto& c : g_controllers)
                pads[c.user] = Merge(pads[c.user], ReadController(c.handle));

            if (g_bindings.kbmEnabled && keys && focused && g_bindings.kbmUser < kMaxUsers)
            {
                KbmSample s;
                s.keys = keys;
                s.keyCount = keyCount;
                s.mouseButtons = mouseButtons;
                s.mouseDx = float(dx);
                s.mouseDy = float(dy);
                s.seconds = seconds;
                s.wheel = g_wheel;
                const PadState kbm = MapKeyboardMouse(g_bindings, s, g_smoothRx, g_smoothRy);
                pads[g_bindings.kbmUser] = Merge(pads[g_bindings.kbmUser], kbm);
            }
            else if (g_bindings.kbmEnabled && g_bindings.kbmUser < kMaxUsers && !g_headless)
            {
                pads[g_bindings.kbmUser].connected = true; // keep player 1 "plugged in" while unfocused
            }
            g_wheel = 0;

            for (uint32_t u = 0; u < kMaxUsers; u++)
            {
                QueueKeystrokes(u, pads[u]);
                g_pads[u] = pads[u];
            }

            for (const auto& c : g_controllers)
            {
                if (!g_vibrationDirty[c.user])
                    continue;
                const auto [lo, hi] = g_vibration[c.user];
                SDL_GameControllerRumble(c.handle, lo, hi, (lo || hi) ? 5000 : 0);
                g_vibrationDirty[c.user] = false;
            }
        }

        // Latest frame from the GPU (SubmitFrame), uploaded by the main thread.
        std::mutex g_frameMutex;
        std::vector<uint32_t> g_framePixels;
        uint32_t g_frameWidth = 0, g_frameHeight = 0;
        bool g_frameDirty = false;
        SDL_Texture* g_texture = nullptr;
        uint32_t g_textureWidth = 0, g_textureHeight = 0;

        void Present()
        {
            if (g_renderer == nullptr)
                return;
            {
                std::lock_guard lock(g_frameMutex);
                if (g_frameDirty && g_frameWidth && g_frameHeight)
                {
                    if (!g_texture || g_textureWidth != g_frameWidth || g_textureHeight != g_frameHeight)
                    {
                        if (g_texture)
                            SDL_DestroyTexture(g_texture);
                        // ABGR8888 is R in the lowest byte on little-endian hosts: the GPU's RGBA8 layout.
                        g_texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING,
                                                      int(g_frameWidth), int(g_frameHeight));
                        g_textureWidth = g_frameWidth;
                        g_textureHeight = g_frameHeight;
                        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
                    }
                    if (g_texture)
                        SDL_UpdateTexture(g_texture, nullptr, g_framePixels.data(), int(g_frameWidth * 4));
                    g_frameDirty = false;
                }
            }
            SDL_SetRenderDrawColor(g_renderer, 12, 12, 16, 255);
            SDL_RenderClear(g_renderer);
            if (g_texture)
            {
                // Aspect-fit (letterbox / pillarbox) into the window.
                int ww = 0, wh = 0;
                SDL_GetRendererOutputSize(g_renderer, &ww, &wh);
                const double scale = std::min(double(ww) / g_textureWidth, double(wh) / g_textureHeight);
                SDL_Rect dst;
                dst.w = int(g_textureWidth * scale);
                dst.h = int(g_textureHeight * scale);
                dst.x = (ww - dst.w) / 2;
                dst.y = (wh - dst.h) / 2;
                SDL_RenderCopy(g_renderer, g_texture, nullptr, &dst);
            }
            SDL_RenderPresent(g_renderer);
        }
    }

    void SubmitFrame(uint32_t width, uint32_t height, std::vector<uint32_t>&& pixels)
    {
        if (width == 0 || height == 0 || pixels.size() < size_t(width) * height)
            return;
        std::lock_guard lock(g_frameMutex);
        g_framePixels = std::move(pixels);
        g_frameWidth = width;
        g_frameHeight = height;
        g_frameDirty = true;
    }

    Bindings DefaultBindings()
    {
        Bindings b;
        for (int c = 0; c < kControlCount; c++)
        {
            auto it = kDefaultLayout.find(kControlNames[c]);
            if (it != kDefaultLayout.end())
                for (const char* name : it->second)
                    AddInput(b.controls[c], name);
        }
        b.walkKeys.push_back(int(SDL_SCANCODE_LALT));
        return b;
    }

    bool LoadBindings(const std::filesystem::path& path, Bindings& out, std::string& error)
    {
        out = DefaultBindings();
        toml::table root;
#if TOML_EXCEPTIONS
        try { root = toml::parse_file(path.string()); }
        catch (const toml::parse_error& e) { error = std::string(e.description()); return false; }
#else
        auto result = toml::parse_file(path.string());
        if (!result) { error = std::string(result.error().description()); return false; }
        root = std::move(result).table();
#endif
        const auto& kbm = root["keyboard_mouse"];
        out.kbmEnabled = kbm["enabled"].value_or(true);
        out.kbmUser = std::min<uint32_t>(kbm["user_index"].value_or(0u), kMaxUsers - 1);
        out.mouseLook = kbm["mouse_look"].value_or(true);
        out.mouseSensitivity = float(kbm["mouse_sensitivity"].value_or(1.0));
        out.invertY = kbm["invert_y"].value_or(false);
        out.captureMouse = kbm["capture_mouse"].value_or(true);
        out.walkScale = float(kbm["walk_scale"].value_or(0.5));
        if (auto walk = kbm["walk_keys"].as_array())
        {
            out.walkKeys.clear();
            for (auto& k : *walk)
                if (auto name = k.value<std::string>())
                {
                    const SDL_Scancode sc = SDL_GetScancodeFromName(name->c_str());
                    if (sc == SDL_SCANCODE_UNKNOWN) error += "unknown key \"" + *name + "\" in walk_keys; ";
                    else out.walkKeys.push_back(int(sc));
                }
        }

        if (auto binds = root["bindings"].as_table())
        {
            for (auto& [key, node] : *binds)
            {
                const std::string control(key.str());
                const auto* it = std::find(std::begin(kControlNames), std::end(kControlNames), control);
                if (it == std::end(kControlNames))
                {
                    error += "unknown control \"" + control + "\"; ";
                    continue;
                }
                Binding& b = out.controls[it - std::begin(kControlNames)];
                b = Binding{};
                auto add = [&](const std::string& name)
                {
                    if (!AddInput(b, name))
                        error += "unknown input \"" + name + "\" for " + control + "; ";
                };
                if (auto s = node.value<std::string>()) add(*s);
                else if (auto arr = node.as_array())
                    for (auto& e : *arr)
                        if (auto s2 = e.value<std::string>()) add(*s2);
            }
        }
        return true;
    }

    PadState MapKeyboardMouse(const Bindings& b, const KbmSample& s, float& smoothRx, float& smoothRy)
    {
        PadState p;
        p.connected = true;
        for (int c = 0; c < kControlCount; c++)
            if (kControlButton[c] != 0 && c < kCtlLsUp && Held(b.controls[c], s))
                p.buttons |= kControlButton[c];
        if (Held(b.controls[kCtlLT], s)) p.leftTrigger = 255;
        if (Held(b.controls[kCtlRT], s)) p.rightTrigger = 255;

        bool walk = false;
        for (int sc : b.walkKeys)
            walk = walk || (sc < s.keyCount && s.keys[sc]);
        const float scale = walk ? b.walkScale : 1.0f;

        float lx = float(Held(b.controls[kCtlLsRight], s)) - float(Held(b.controls[kCtlLsLeft], s));
        float ly = float(Held(b.controls[kCtlLsUp], s)) - float(Held(b.controls[kCtlLsDown], s));
        if (lx != 0 && ly != 0) { lx *= 0.70710678f; ly *= 0.70710678f; } // no faster diagonals
        p.lx = ToAxis(lx * scale);
        p.ly = ToAxis(ly * scale);

        // Mouse look: ~1200 px/s of motion = full stick deflection at sensitivity 1.
        float targetRx = 0, targetRy = 0;
        if (b.mouseLook && s.seconds > 0)
        {
            targetRx = s.mouseDx / s.seconds * b.mouseSensitivity / 1200.0f;
            targetRy = -s.mouseDy / s.seconds * b.mouseSensitivity / 1200.0f * (b.invertY ? -1.0f : 1.0f);
        }
        const float alpha = std::min(1.0f, s.seconds * 35.0f);
        auto approach = [alpha](float& v, float target)
        {
            target = std::clamp(target, -1.0f, 1.0f);
            v += (target - v) * alpha;
            if (std::abs(target - v) < 0.002f)
                v = target; // settle exactly, so full deflection and dead centre are reachable
        };
        approach(smoothRx, targetRx);
        approach(smoothRy, targetRy);

        float rx = smoothRx, ry = smoothRy;
        const float kx = float(Held(b.controls[kCtlRsRight], s)) - float(Held(b.controls[kCtlRsLeft], s));
        const float ky = float(Held(b.controls[kCtlRsUp], s)) - float(Held(b.controls[kCtlRsDown], s));
        if (kx != 0) rx = kx;
        if (ky != 0) ry = ky;
        p.rx = ToAxis(rx);
        p.ry = ToAxis(ry);
        return p;
    }

    PadState Merge(const PadState& a, const PadState& b)
    {
        PadState p;
        p.connected = a.connected || b.connected;
        p.buttons = a.buttons | b.buttons;
        p.leftTrigger = std::max(a.leftTrigger, b.leftTrigger);
        p.rightTrigger = std::max(a.rightTrigger, b.rightTrigger);
        // Sticks: whichever device is deflected further wins, per stick.
        const bool leftA = std::abs(int(a.lx)) + std::abs(int(a.ly)) >= std::abs(int(b.lx)) + std::abs(int(b.ly));
        const bool rightA = std::abs(int(a.rx)) + std::abs(int(a.ry)) >= std::abs(int(b.rx)) + std::abs(int(b.ry));
        p.lx = leftA ? a.lx : b.lx; p.ly = leftA ? a.ly : b.ly;
        p.rx = rightA ? a.rx : b.rx; p.ry = rightA ? a.ry : b.ry;
        return p;
    }

    uint16_t VirtualKeyForButton(uint16_t button)
    {
        switch (button)
        {
        case kA: return 0x5800; case kB: return 0x5801; case kX: return 0x5802; case kY: return 0x5803;
        case kRightShoulder: return 0x5804; case kLeftShoulder: return 0x5805;
        case kDpadUp: return 0x5810; case kDpadDown: return 0x5811;
        case kDpadLeft: return 0x5812; case kDpadRight: return 0x5813;
        case kStart: return 0x5814; case kBack: return 0x5815;
        case kLeftThumb: return 0x5816; case kRightThumb: return 0x5817;
        default: return 0;
        }
    }

    bool Init(const Options& options)
    {
        SDL_SetMainReady();
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        g_headless = options.headless;

        const Uint32 flags = SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS | (g_headless ? 0 : SDL_INIT_VIDEO);
        if (SDL_Init(flags) != 0)
        {
            Log("SDL_Init failed: %s", SDL_GetError());
            return false;
        }

        std::string error;
        Bindings bindings;
        if (std::filesystem::exists(options.bindings))
        {
            if (!LoadBindings(options.bindings, bindings, error))
                Log("input: cannot parse %s (%s); using default bindings", options.bindings.string().c_str(), error.c_str());
            else if (!error.empty())
                Log("input: %s: %s", options.bindings.string().c_str(), error.c_str());
        }
        else
        {
            bindings = DefaultBindings();
        }
        {
            std::lock_guard lock(g_mutex);
            g_bindings = bindings;
        }

        if (!g_headless)
        {
            g_window = SDL_CreateWindow("Looney Tunes: Acme Arsenal (recompiled)", SDL_WINDOWPOS_CENTERED,
                SDL_WINDOWPOS_CENTERED, 1280, 720,
                SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | (options.fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0));
            if (g_window == nullptr)
            {
                Log("SDL_CreateWindow failed (%s); continuing headless, controllers only", SDL_GetError());
                g_headless = true;
            }
            else
            {
                g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_PRESENTVSYNC);
                SetMouseCapture(bindings.kbmEnabled && bindings.captureMouse);
            }
        }

        for (int i = 0; i < SDL_NumJoysticks(); i++)
            OpenController(i);
        Log("input: %zu controller(s), keyboard & mouse %s (player %u)", g_controllers.size(),
            bindings.kbmEnabled && !g_headless ? "on" : "off", bindings.kbmUser + 1);
        return true;
    }

    bool RunEventLoop(const std::function<bool()>& keepRunning)
    {
        auto last = std::chrono::steady_clock::now();
        auto lastPresent = last;
        while (keepRunning())
        {
            SDL_Event e;
            while (SDL_PollEvent(&e))
            {
                switch (e.type)
                {
                case SDL_QUIT:
                    return false;
                case SDL_CONTROLLERDEVICEADDED:
                    OpenController(e.cdevice.which);
                    break;
                case SDL_CONTROLLERDEVICEREMOVED:
                    CloseController(e.cdevice.which);
                    break;
                case SDL_MOUSEWHEEL:
                    g_wheel += e.wheel.y > 0 ? 1 : (e.wheel.y < 0 ? -1 : 0);
                    break;
                case SDL_MOUSEBUTTONDOWN:
                    if (!g_mouseCaptured && g_bindings.kbmEnabled && g_bindings.captureMouse)
                    {
                        SetMouseCapture(true);
                        // The click that grabs the mouse must not also fire.
                        g_ignoredMouseButtons |= SDL_BUTTON(e.button.button);
                    }
                    break;
                case SDL_MOUSEBUTTONUP:
                    g_ignoredMouseButtons &= ~SDL_BUTTON(e.button.button);
                    break;
                case SDL_KEYDOWN:
                    if (e.key.keysym.scancode == SDL_SCANCODE_F1)
                        SetMouseCapture(!g_mouseCaptured);
                    else if (e.key.keysym.scancode == SDL_SCANCODE_F11 ||
                             (e.key.keysym.scancode == SDL_SCANCODE_RETURN && (e.key.keysym.mod & KMOD_ALT)))
                    {
                        const bool fs = SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN_DESKTOP;
                        SDL_SetWindowFullscreen(g_window, fs ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
                    }
                    break;
                case SDL_WINDOWEVENT:
                    if (e.window.event == SDL_WINDOWEVENT_FOCUS_LOST && g_mouseCaptured)
                        SetMouseCapture(false);
                    break;
                default:
                    break;
                }
            }

            const auto now = std::chrono::steady_clock::now();
            const float seconds = std::chrono::duration<float>(now - last).count();
            last = now;
            Sample(std::max(seconds, 1e-4f));

            if (now - lastPresent > std::chrono::milliseconds(16))
            {
                Present();
                lastPresent = now;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(4)); // ~250 Hz sampling
        }
        return true;
    }

    void Shutdown()
    {
        std::lock_guard lock(g_mutex);
        for (auto& c : g_controllers)
            SDL_GameControllerClose(c.handle);
        g_controllers.clear();
        if (g_texture) SDL_DestroyTexture(g_texture);
        g_texture = nullptr;
        if (g_renderer) SDL_DestroyRenderer(g_renderer);
        if (g_window) SDL_DestroyWindow(g_window);
        g_renderer = nullptr;
        g_window = nullptr;
        SDL_Quit();
    }

    PadState GetState(uint32_t user)
    {
        if (user >= kMaxUsers)
            return {};
        std::lock_guard lock(g_mutex);
        return g_pads[user];
    }

    void SetVibration(uint32_t user, uint16_t leftMotor, uint16_t rightMotor)
    {
        if (user >= kMaxUsers)
            return;
        std::lock_guard lock(g_mutex);
        if (g_vibration[user] != std::make_pair(leftMotor, rightMotor))
        {
            g_vibration[user] = { leftMotor, rightMotor };
            g_vibrationDirty[user] = true; // applied on the SDL thread
        }
    }

    bool PopKeystroke(uint32_t user, Keystroke& out)
    {
        std::lock_guard lock(g_mutex);
        for (auto it = g_keystrokes.begin(); it != g_keystrokes.end(); ++it)
        {
            if (user == 0xFF || it->user == user)
            {
                out = *it;
                g_keystrokes.erase(it);
                return true;
            }
        }
        return false;
    }
}
