// AcmeArsenalRecomp entry point. Run from the project root:
//     ./bin/AcmeArsenalRecomp [options]
#include "runtime/crash.h"
#include "runtime/guest.h"
#include "runtime/kernel/kernel.h"
#include "runtime/loader.h"
#include "runtime/memory.h"
#include "runtime/mods/sandbox.h"
#include "runtime/thread.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>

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
            "  ACME_NO_NULL_GUARD=1       map guest page 0 instead of faulting on it\n");
    }
}

int main(int argc, char** argv)
{
    using namespace acme;

    std::filesystem::path xex;
    sandbox::Options sandboxOptions;
    bool listSandbox = false;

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
        else if (arg == "--game-dir") setenv("ACME_GAME_DIR", value(), 1);
        else if (arg == "--user-dir") setenv("ACME_USER_DIR", value(), 1);
        else if (arg == "--sandbox") sandboxOptions.enable = true;
        else if (arg == "--sandbox-discover") sandboxOptions.discover = true;
        else if (arg == "--sandbox-stage") { sandboxOptions.enable = true; sandboxOptions.stage = value(); }
        else if (arg == "--sandbox-character") { sandboxOptions.enable = true; sandboxOptions.character = value(); }
        else if (arg == "--sandbox-config") sandboxOptions.config = value();
        else if (arg == "--sandbox-list") listSandbox = true;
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

    if (xex.empty())
    {
        const char* gameDir = std::getenv("ACME_GAME_DIR");
        const std::filesystem::path root = gameDir ? gameDir : "game";
        xex = std::filesystem::exists(root / "default_patched.xex") ? root / "default_patched.xex" : root / "default.xex";
    }

    if (!std::filesystem::is_regular_file(xex))
    {
        std::fprintf(stderr, "error: %s not found. Run from the project root with the extracted disc in game/, or pass --xex.\n",
            xex.c_str());
        return 1;
    }

    InstallCrashHandlers();
    MemoryInit();
    TimeInit();
    LoadXex(xex);
    StartKernelTimers();
    sandbox::Init(sandboxOptions);

    Log("calling entry point 0x%08X", g_image.entry);
    const uint32_t exitCode = RunEntryPoint(g_image.entry, g_image.defaultStackSize);
    Log("entry point returned 0x%08X", exitCode);
    return int(exitCode);
}
