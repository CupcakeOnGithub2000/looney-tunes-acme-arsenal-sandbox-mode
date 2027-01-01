#pragma once
// Sandbox mode: play any Battle Mode stage as a free-play sandbox with any
// character, AI enemies, all weapons unlocked, infinite ammo and no
// end-of-match.
//
// How it plugs in: you start Battle Mode from the game's own menu as usual.
// While sandbox mode is ON, mid-asm hooks (declared in config/575207D2.toml,
// implemented in sandbox.cpp) replace:
//   * the stage being loaded    -> the stage you picked
//   * the local player's character -> the character you picked
//   * the AI opponent count     -> enemy_count
//   * weapon-unlocked checks    -> always unlocked
//   * ammo after each shot      -> ammo_value
//   * the match-over check      -> never over
//
// Stage and character IDs are game data. You discover them once with
// --sandbox-discover (docs/SANDBOX.md).
#include <filesystem>
#include <string>
#include <vector>

namespace acme::sandbox
{
    struct Options
    {
        bool enable = false;            // --sandbox
        bool discover = false;          // --sandbox-discover
        std::string stage;              // --sandbox-stage <index|name>
        std::string character;          // --sandbox-character <index|name>
        std::filesystem::path config = "config/sandbox.toml";
    };

    // Loads the config, runs the pre-boot picker if needed, and starts the
    // console command thread. Call before the game's entry point runs.
    void Init(const Options& options);

    // Prints the configured stages and characters (--sandbox-list).
    void PrintLists(const std::filesystem::path& config);
}
