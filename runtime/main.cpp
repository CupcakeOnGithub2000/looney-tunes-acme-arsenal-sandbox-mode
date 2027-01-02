// AcmeArsenalRecomp entry point. Run from the project root:
//     ./bin/AcmeArsenalRecomp [options]
#include "runtime/crash.h"
#include "runtime/guest.h"
#include "runtime/gpu/gpu.h"
#include "runtime/input/input.h"
#include "runtime/kernel/kernel.h"
#include "runtime/kernel/video.h"
#include "runtime/loader.h"
#include "runtime/memory.h"
#include "runtime/mods/sandbox.h"
#include "runtime/platform.h"
#include "runtime/thread.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>

namespace
{
    void Usage()
    {
        std::printf(
            "Usage: AcmeArsenalRecomp [options]\n"
            "  --xex <path>               XEX to load (default: game/default_patched.xex if present,\n"
            "                             else game/default.xex; must match the one used for codegen)\n"
            "  --game-dir <path>          extracted disc root, mounted as game:\\ d:\\ \\Device\\Cdrom0 (default: game)\n"
            "  --user-dir <path>          writable storage for hdd:/cache:/saves (default: userdata)\n"
            "\n"
            "Display & input (docs/CONTROLS.md):\n"
            "  --fullscreen               start fullscreen (F11 or Alt+Enter toggles)\n"
            "  --input-config <path>      keyboard & mouse bindings (default: config/input.toml)\n"
            "  --headless                 no window; controllers only\n"
            "  --gpu-threads <n>          software GPU threads (default: one per CPU core)\n"
            "  --gpu-stats                log draw / pixel / frame counts every 5 seconds\n"
            "\n"
            "Sandbox mode (docs/SANDBOX.md):\n"
            "  --sandbox                  enable sandbox mode; asks for stage and character before boot\n"
            "  --sandbox-stage <n|name>   pre-select the stage (skips the stage prompt)\n"
            "  --sandbox-character <n|name>  pre-select the character (skips the character prompt)\n"
            "  --sandbox-config <path>    sandbox config (default: config/sandbox.toml)\n"
            "  --sandbox-discover         log every stage/character id the game uses to\n"
            "                             userdata/sandbox_discovered.toml\n"
            "  --sandbox-list             print the configured stages and characters, then exit\n"
            "\n"
            "Environment:\n"
            "  ACME_LOG_IO=1              log every file open/read/write and APC\n"
            "  ACME_ASYNC_PENDING=1       async reads return STATUS_PENDING instead of STATUS_SUCCESS\n"
            "  ACME_TRAP_UNIMPLEMENTED=1  debug-trap on every unimplemented import call\n"
            "  ACME_NO_NULL_GUARD=1       map guest page 0 instead of faulting on it\n"
            "  ACME_LOG_GPU=1             log GPU swaps, resolves and the first frames' draws\n"
            "  ACME_SWAP_RB=1             show red and blue exchanged (docs/GRAPHICS.md)\n");
    }
}

int main(int argc, char** argv)
{
    using namespace acme;

    std::filesystem::path xex;
    sandbox::Options sandboxOptions;
    bool listSandbox = false;
    input::Options inputOptions;
    gpu::Options gpuOptions;
    bool gpuStats = false;

    for (int i = 1; i < argc; i++)
    {
        const std::string_view arg = argv[i];
        auto value = [&]() -> const char*
        {
            if (i + 1 >= argc)
            {
                std::fprintf(stderr, "%s needs a value\n", argv[i]);
                std::exit(2);
            }
            return argv[++i];
        };

        if (arg == "--help" || arg == "-h") { Usage(); return 0; }
        else if (arg == "--xex") xex = value();
        else if (arg == "--game-dir") platform::SetEnv("ACME_GAME_DIR", value());
        else if (arg == "--user-dir") platform::SetEnv("ACME_USER_DIR", value());
        else if (arg == "--sandbox") sandboxOptions.enable = true;
        else if (arg == "--sandbox-discover") sandboxOptions.discover = true;
        else if (arg == "--sandbox-stage") { sandboxOptions.enable = true; sandboxOptions.stage = value(); }
        else if (arg == "--sandbox-character") { sandboxOptions.enable = true; sandboxOptions.character = value(); }
        else if (arg == "--sandbox-config") sandboxOptions.config = value();
        else if (arg == "--sandbox-list") listSandbox = true;
        else if (arg == "--fullscreen") inputOptions.fullscreen = true;
        else if (arg == "--headless") inputOptions.headless = true;
        else if (arg == "--input-config") inputOptions.bindings = value();
        else if (arg == "--gpu-threads") gpuOptions.workerThreads = unsigned(std::strtoul(value(), nullptr, 10));
        else if (arg == "--gpu-stats") gpuStats = true;
        else
        {
            std::fprintf(stderr, "unknown option %s\n\n", argv[i]);
            Usage();
            return 2;
        }
    }

    if (listSandbox)
    {
        sandbox::PrintLists(sandboxOptions.config);
        return 0;
    }

    const char* gameDirEnv = std::getenv("ACME_GAME_DIR");
    const std::filesystem::path gameDir = gameDirEnv ? gameDirEnv : "game";
    if (xex.empty())
        xex = std::filesystem::exists(gameDir / "default_patched.xex") ? gameDir / "default_patched.xex" : gameDir / "default.xex";

    // The game itself is never shipped: it comes from your own disc, installed
    // with acme_install, which checks the title ID before copying anything.
    if (!std::filesystem::is_regular_file(xex))
    {
        std::fprintf(stderr,
            "error: Looney Tunes: Acme Arsenal is not installed (%s not found).\n"
            "\n"
            "This is a recompilation of the Xbox 360 game and needs your own copy of it.\n"
            "Install it from your disc image (.iso) or extracted disc folder:\n"
            "    ./install-game.sh <your-acme-arsenal.iso>      (downloaded package)\n"
            "    ./build.sh --game <your-acme-arsenal.iso>      (building from source)\n",
            xex.string().c_str());
        return 1;
    }

    InstallCrashHandlers();
    MemoryInit();
    TimeInit();
    LoadXex(xex);
    if (g_image.titleId != uint32_t(ACME_TITLE_ID))
    {
        std::fprintf(stderr, "error: %s is title %08X, not Looney Tunes: Acme Arsenal (575207D2).\n",
            xex.string().c_str(), g_image.titleId);
        return 1;
    }
    StartKernelTimers();
    sandbox::Init(sandboxOptions);

    if (!input::Init(inputOptions))
        Log("input unavailable; the game will see no controllers");

    // Software Xenos GPU: runs the game's command buffers, shaders and
    // resolves on host threads and hands finished frames to the window.
    gpuOptions.interrupt = video::DispatchInterrupt;
    gpuOptions.present = [](gpu::Frame&& frame)
    {
        input::SubmitFrame(frame.width, frame.height, std::move(frame.pixels));
    };
    gpu::Init(gpuOptions);
    if (gpuStats)
    {
        std::thread([]
        {
            gpu::Stats last{};
            for (;;)
            {
                std::this_thread::sleep_for(std::chrono::seconds(5));
                const gpu::Stats now = gpu::GetStats();
                Log("gpu: %.1f fps, %llu draws, %llu primitives, %llu pixels, %llu resolves in the last 5 s",
                    double(now.swaps - last.swaps) / 5.0, (unsigned long long)(now.draws - last.draws),
                    (unsigned long long)(now.primitives - last.primitives), (unsigned long long)(now.pixels - last.pixels),
                    (unsigned long long)(now.resolves - last.resolves));
                last = now;
            }
        }).detach();
    }

    static std::atomic<bool> s_running{ true };
    static std::atomic<uint32_t> s_exitCode{ 0 };
    Log("calling entry point 0x%08X", g_image.entry);
    StartEntryPoint(g_image.entry, g_image.defaultStackSize, [](uint32_t code)
    {
        Log("entry point returned 0x%08X", code);
        s_exitCode = code;
        s_running = false;
    });

    // SDL needs the main thread for the window and controller events.
    const bool closedByUser = !input::RunEventLoop([] { return s_running.load(); });
    video::Shutdown();
    input::Shutdown();
    if (closedByUser)
    {
        Log("window closed");
        std::_Exit(0); // guest and GPU threads are still running; don't run their destructors
    }
    gpu::Shutdown();
    return int(s_exitCode.load());
}
