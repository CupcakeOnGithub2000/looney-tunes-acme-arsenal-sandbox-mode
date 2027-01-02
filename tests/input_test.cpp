// Input mapping test: keyboard & mouse -> virtual Xbox 360 pad, bindings file,
// controller/keyboard merging and keystroke codes. Needs no XEX, no window
// and no controller.
//   cmake --build build --target acme_input_test && ./build/acme_input_test
#include "runtime/input/input.h"
#include "runtime/platform.h"

#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <algorithm>
#include <chrono>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string_view>
#include <vector>

namespace acme
{
    void Log(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        std::vfprintf(stderr, fmt, args);
        va_end(args);
        std::fputc('\n', stderr);
    }
}

using namespace acme::input;

namespace
{
    int g_failures = 0, g_checks = 0;
    int g_rumbleLow = -1, g_rumbleHigh = -1;

    int VirtualRumble(void*, Uint16 low, Uint16 high)
    {
        g_rumbleLow = low;
        g_rumbleHigh = high;
        return 0;
    }

    // Attaches an SDL virtual Xbox-style controller and returns its device index.
    int AttachVirtualPad()
    {
        SDL_VirtualJoystickDesc desc;
        SDL_zero(desc);
        desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
        desc.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
        desc.naxes = SDL_CONTROLLER_AXIS_MAX;
        desc.nbuttons = SDL_CONTROLLER_BUTTON_MAX;
        desc.name = "Virtual test pad";
        desc.Rumble = VirtualRumble;
        return SDL_JoystickAttachVirtualEx(&desc);
    }

    void Check(bool ok, const char* what)
    {
        g_checks++;
        if (!ok) g_failures++;
        std::printf("[%s] %s\n", ok ? " OK " : "FAIL", what);
    }

    struct Keys
    {
        std::vector<uint8_t> state = std::vector<uint8_t>(SDL_NUM_SCANCODES, 0);
        Keys& Down(SDL_Scancode sc) { state[sc] = 1; return *this; }
    };

    PadState Map(const Bindings& b, const Keys& k, uint32_t mouse = 0, float dx = 0, float dy = 0, int wheel = 0)
    {
        KbmSample s;
        s.keys = k.state.data();
        s.keyCount = int(k.state.size());
        s.mouseButtons = mouse;
        s.mouseDx = dx;
        s.mouseDy = dy;
        s.wheel = wheel;
        s.seconds = 1.0f / 120.0f;
        float rx = 0, ry = 0;
        return MapKeyboardMouse(b, s, rx, ry);
    }
}

int main(int argc, char** argv)
{
    const char* configPath = argc > 1 ? argv[1] : "config/input.toml";
    const Bindings def = DefaultBindings();

    // ---- Defaults ----------------------------------------------------------
    {
        const PadState idle = Map(def, Keys{});
        Check(idle.connected && idle.buttons == 0 && idle.lx == 0 && idle.ly == 0 && idle.rx == 0 && idle.ry == 0,
            "no input: connected pad, centred sticks, no buttons");

        const PadState w = Map(def, Keys{}.Down(SDL_SCANCODE_W));
        Check(w.ly == 32767 && w.lx == 0, "W pushes the left stick fully up (+Y is up)");

        const PadState wd = Map(def, Keys{}.Down(SDL_SCANCODE_W).Down(SDL_SCANCODE_D));
        Check(wd.lx > 23000 && wd.lx < 23400 && wd.ly == wd.lx, "W+D is a normalised diagonal (no faster diagonals)");

        const PadState ad = Map(def, Keys{}.Down(SDL_SCANCODE_A).Down(SDL_SCANCODE_D));
        Check(ad.lx == 0, "A+D cancel out");

        const PadState walk = Map(def, Keys{}.Down(SDL_SCANCODE_S).Down(SDL_SCANCODE_LALT));
        Check(walk.ly < -16000 && walk.ly > -16500, "walk key halves the stick deflection");

        const PadState jump = Map(def, Keys{}.Down(SDL_SCANCODE_SPACE).Down(SDL_SCANCODE_ESCAPE));
        Check(jump.buttons == (kA | kStart), "Space = A, Escape = Start");

        const PadState fire = Map(def, Keys{}, SDL_BUTTON(SDL_BUTTON_LEFT) | SDL_BUTTON(SDL_BUTTON_RIGHT));
        Check(fire.rightTrigger == 255 && fire.leftTrigger == 255, "mouse left = RT, mouse right = LT");

        const PadState wheel = Map(def, Keys{}, 0, 0, 0, +1);
        Check(wheel.buttons == kLeftShoulder, "wheel up = LB (weapon cycle)");

        const PadState dpad = Map(def, Keys{}.Down(SDL_SCANCODE_3).Down(SDL_SCANCODE_UP));
        Check(dpad.buttons == (kDpadLeft | kDpadUp), "3 = D-pad left, Up arrow = D-pad up");

        // Mouse look: right stick follows the motion, +Y up, with smoothing.
        KbmSample s;
        Keys none;
        s.keys = none.state.data();
        s.keyCount = int(none.state.size());
        s.seconds = 1.0f / 120.0f;
        s.mouseDx = 5; // 600 px/s -> half deflection at sensitivity 1
        s.mouseDy = -5;
        float rx = 0, ry = 0;
        PadState look{};
        for (int i = 0; i < 30; i++)
            look = MapKeyboardMouse(def, s, rx, ry);
        Check(look.rx > 15500 && look.rx < 17000 && look.ry > 15500 && look.ry < 17000,
            "mouse motion right/up drives the right stick right/up");
        s.mouseDx = s.mouseDy = 0;
        for (int i = 0; i < 60; i++)
            look = MapKeyboardMouse(def, s, rx, ry);
        Check(std::abs(int(look.rx)) < 200 && std::abs(int(look.ry)) < 200, "right stick re-centres when the mouse stops");

        s.mouseDx = 100; // far past full deflection
        for (int i = 0; i < 30; i++)
            look = MapKeyboardMouse(def, s, rx, ry);
        Check(look.rx == 32767, "mouse look clamps at full deflection");
    }

    // ---- Bindings file -----------------------------------------------------
    {
        Bindings b;
        std::string error;
        Check(LoadBindings(configPath, b, error) && error.empty(), "shipped config/input.toml loads with no errors");
        const PadState a = Map(b, Keys{}.Down(SDL_SCANCODE_W).Down(SDL_SCANCODE_SPACE), SDL_BUTTON(SDL_BUTTON_LEFT));
        const PadState d = Map(def, Keys{}.Down(SDL_SCANCODE_W).Down(SDL_SCANCODE_SPACE), SDL_BUTTON(SDL_BUTTON_LEFT));
        Check(a.buttons == d.buttons && a.ly == d.ly && a.rightTrigger == d.rightTrigger,
            "shipped config matches the built-in defaults");

        const std::string customPath = (std::filesystem::temp_directory_path() / "acme_input_test.toml").string();
        const char* custom = customPath.c_str();
        {
            std::ofstream out(custom);
            out << "[keyboard_mouse]\nuser_index = 2\ninvert_y = true\nmouse_sensitivity = 2.0\n"
                   "[bindings]\na = [\"Keypad 0\", \"Mouse X1\"]\nls_up = \"Up\"\nbogus = \"W\"\nx = \"NotAKey\"\n";
        }
        Bindings c;
        error.clear();
        Check(LoadBindings(custom, c, error), "custom bindings file parses");
        Check(c.kbmUser == 2 && c.invertY && c.mouseSensitivity == 2.0f, "keyboard_mouse settings are read");
        Check(error.find("bogus") != std::string::npos && error.find("NotAKey") != std::string::npos,
            "unknown controls and key names are reported");
        Check(Map(c, Keys{}.Down(SDL_SCANCODE_KP_0)).buttons == kA && Map(c, Keys{}, SDL_BUTTON(SDL_BUTTON_X1)).buttons == kA,
            "rebound A works from keypad 0 and mouse X1");
        Check(Map(c, Keys{}.Down(SDL_SCANCODE_UP)).ly == 32767 && Map(c, Keys{}.Down(SDL_SCANCODE_W)).ly == 0,
            "rebinding ls_up replaces the default key");
        Check(Map(c, Keys{}.Down(SDL_SCANCODE_S)).ly == -32767, "controls not in the file keep their defaults");
        std::remove(custom);

        Bindings broken;
        error.clear();
        {
            std::ofstream out(custom);
            out << "[bindings\na = ";
        }
        Check(!LoadBindings(custom, broken, error) && !error.empty(), "a malformed file is rejected with a message");
        std::remove(custom);
    }

    // ---- Controller + keyboard merge ------------------------------------------
    {
        PadState pad;
        pad.connected = true;
        pad.buttons = kB;
        pad.lx = 30000;
        pad.rx = 1000;
        pad.leftTrigger = 100;
        PadState kbm;
        kbm.connected = true;
        kbm.buttons = kA;
        kbm.ly = 10000;
        kbm.ry = -20000;
        kbm.leftTrigger = 255;
        const PadState m = Merge(pad, kbm);
        Check(m.buttons == (kA | kB) && m.leftTrigger == 255, "merge: buttons OR'd, triggers take the max");
        Check(m.lx == 30000 && m.ly == 0 && m.rx == 0 && m.ry == -20000, "merge: each stick comes from the device deflected further");
        Check(!Merge(PadState{}, PadState{}).connected, "merge of two absent pads is not connected");
    }

    // ---- Keystroke codes (XamInputGetKeystroke) --------------------------------
    Check(VirtualKeyForButton(kA) == 0x5800 && VirtualKeyForButton(kStart) == 0x5814 &&
          VirtualKeyForButton(kDpadRight) == 0x5813 && VirtualKeyForButton(kLeftShoulder) == 0x5805,
          "buttons map to VK_PAD_* codes");

    // ---- Live path with no window: SDL starts, reports no pads, idles cleanly ---
    {
        Options o;
        o.headless = true;
        o.bindings = configPath;
        acme::platform::SetEnv("SDL_JOYSTICK_DISABLE_UDEV", "1");
        const bool ok = Init(o);
        Check(ok, "SDL starts headless (controllers only)");
        if (ok)
        {
            int frames = 0;
            RunEventLoop([&] { return ++frames < 10; });
            Check(!GetState(1).connected, "player 2 with no controller is disconnected");
            Keystroke k;
            Check(!PopKeystroke(0xFF, k), "no keystrokes without input");
            SetVibration(0, 0xFFFF, 0x8000); // must not crash with no controller

            // A controller plugged in while running: SDL virtual pad.
            const int device = AttachVirtualPad();
            Check(device >= 0, "virtual controller attaches");
            int pump = 0;
            RunEventLoop([&] { return ++pump < 10; });
            Check(GetState(0).connected && !GetState(1).connected, "hot-plugged controller becomes player 1");

            SDL_Joystick* js = SDL_JoystickOpen(device);
            SDL_JoystickSetVirtualButton(js, SDL_CONTROLLER_BUTTON_A, 1);
            SDL_JoystickSetVirtualButton(js, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, 1);
            SDL_JoystickSetVirtualButton(js, SDL_CONTROLLER_BUTTON_DPAD_LEFT, 1);
            SDL_JoystickSetVirtualAxis(js, SDL_CONTROLLER_AXIS_LEFTY, -32768);  // SDL: up is negative
            SDL_JoystickSetVirtualAxis(js, SDL_CONTROLLER_AXIS_RIGHTX, 16384);
            SDL_JoystickSetVirtualAxis(js, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, 32767);
            pump = 0;
            RunEventLoop([&] { return ++pump < 10; });
            PadState pad = GetState(0);
            Check(pad.buttons == (kA | kRightShoulder | kDpadLeft), "controller buttons: A, RB, D-pad left");
            Check(pad.ly == 32767, "controller stick up reads as +Y (XInput convention)");
            Check(pad.rx > 16000 && pad.rx < 16500, "controller right stick X passes through");
            Check(pad.rightTrigger == 255 && pad.leftTrigger == 0, "controller right trigger fully pressed");

            Keystroke stroke;
            bool sawA = false;
            while (PopKeystroke(0, stroke))
                sawA |= stroke.virtualKey == 0x5800 && stroke.flags == 1;
            Check(sawA, "controller A press produces a VK_PAD_A keystroke");

            SetVibration(0, 0xFFFF, 0x4000);
            pump = 0;
            RunEventLoop([&] { return ++pump < 5; });
            Check(g_rumbleLow == 0xFFFF && g_rumbleHigh == 0x4000, "XamInputSetState rumble reaches the controller");

            // A second controller becomes player 2.
            const int device2 = AttachVirtualPad();
            pump = 0;
            RunEventLoop([&] { return ++pump < 10; });
            Check(device2 >= 0 && GetState(1).connected, "second controller becomes player 2");

            SDL_JoystickClose(js);
            SDL_JoystickDetachVirtual(device);
            pump = 0;
            RunEventLoop([&] { return ++pump < 10; });
            Check(!GetState(0).connected && GetState(1).connected, "unplugging player 1 keeps player 2 in its slot");
            Shutdown();
        }
    }

    // ---- Window path: a GPU frame is shown, aspect-fitted (SDL offscreen driver) ----
    {
        bool haveOffscreen = false;
        for (int i = 0; i < SDL_GetNumVideoDrivers(); i++)
            haveOffscreen |= std::string_view(SDL_GetVideoDriver(i)) == "offscreen";
        acme::platform::SetEnv("SDL_VIDEODRIVER", "offscreen");
        acme::platform::SetEnv("SDL_RENDER_DRIVER", "software");
        Options o;
        o.bindings = configPath;
        if (!haveOffscreen)
            std::printf("[SKIP] window path: this SDL build has no offscreen video driver\n");
        const bool ok = haveOffscreen && Init(o);
        if (haveOffscreen)
            Check(ok, "window opens (offscreen driver)");
        if (ok)
        {
            // A 32x18 frame (16:9): left half red, right half blue.
            std::vector<uint32_t> pixels(32 * 18);
            for (int y = 0; y < 18; y++)
                for (int x = 0; x < 32; x++)
                    pixels[y * 32 + x] = x < 16 ? 0xFF0000FFu : 0xFFFF0000u; // ABGR8888: R in the low byte
            SubmitFrame(32, 18, std::move(pixels));
            SubmitFrame(0, 0, {}); // ignored
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
            RunEventLoop([&] { return std::chrono::steady_clock::now() < until; });

            SDL_Window* window = nullptr;
            for (Uint32 id = 1; id < 64 && !window; id++)
                window = SDL_GetWindowFromID(id);
            SDL_Renderer* renderer = window ? SDL_GetRenderer(window) : nullptr;
            int w = 0, h = 0;
            if (renderer)
                SDL_GetRendererOutputSize(renderer, &w, &h);
            std::vector<uint32_t> shot(size_t(std::max(w, 1)) * std::max(h, 1));
            const bool read = renderer &&
                SDL_RenderReadPixels(renderer, nullptr, SDL_PIXELFORMAT_ABGR8888, shot.data(), w * 4) == 0;
            Check(read, "window pixels can be read back");
            if (read)
            {
                auto at = [&](int x, int y) { return shot[size_t(y) * w + x] & 0x00FFFFFFu; };
                Check(at(w / 4, h / 2) == 0x0000FF && at(3 * w / 4, h / 2) == 0xFF0000,
                      "the submitted frame fills the window (red left, blue right)");
                // A 16:9 frame in a non-16:9 window leaves bars of the clear colour.
                const bool wide = w * 9 > h * 16;
                const uint32_t edge = wide ? at(0, h / 2) : at(w / 2, 0);
                Check(w * 9 == h * 16 || edge == ((0x10u << 16) | (0x0Cu << 8) | 0x0Cu),
                      "letterbox / pillarbox bars are the clear colour");
            }
            Shutdown();
        }
    }

    std::printf("\n%s: %d/%d checks passed\n", g_failures ? "FAILED" : "ALL PASSED", g_checks - g_failures, g_checks);
    return g_failures ? 1 : 0;
}
