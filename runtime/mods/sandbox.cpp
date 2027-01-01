#include "runtime/mods/sandbox.h"
#include "runtime/guest.h"
#include "runtime/memory.h"
#include "runtime/platform.h"

#include <toml++/toml.hpp>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

namespace acme::sandbox
{
    namespace
    {
        // A stage or character ID as the game passes it: an integer, or a
        // string (asset/level name) when stage_argument = "string".
        struct Entry
        {
            std::string name;
            bool isString = false;
            int64_t number = -1;
            std::string text;
            bool valid = false;

            bool Matches(uint32_t reg) const
            {
                if (!valid)
                    return false;
                if (!isString)
                    return uint32_t(number) == reg;
                return reg != 0 && Lower(ReadCString(reg, 256)) == Lower(text);
            }
            std::string Describe() const
            {
                if (!valid) return "not set";
                return isString ? "\"" + text + "\"" : std::to_string(number);
            }
            static std::string Lower(std::string s)
            {
                std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
                return s;
            }
        };

        struct State
        {
            bool active = false;
            bool discover = false;
            bool stageIsString = false;
            uint32_t localPlayerIndex = 0;
            uint32_t enemyCount = 3;
            bool infiniteAmmo = true;
            uint32_t ammoValue = 99;
            bool unlockAllWeapons = true;
            bool endlessMatch = true;

            std::vector<Entry> stages;
            std::vector<Entry> characters;
            int selectedStage = -1;
            int selectedCharacter = -1;

            uint32_t stageStringBuffer = 0; // guest copy of the chosen stage name
        };

        std::mutex g_mutex;
        State g_state;
        std::filesystem::path g_discoveredPath = "userdata/sandbox_discovered.toml";
        std::set<std::string> g_discovered;

        Entry ParseEntry(const toml::table& t, bool wantString)
        {
            Entry e;
            e.name = t["name"].value_or<std::string>("");
            if (auto s = t["id"].value<std::string>())
            {
                e.isString = true;
                e.text = *s;
                e.valid = !s->empty();
            }
            else if (auto n = t["id"].value<int64_t>())
            {
                e.number = *n;
                e.valid = *n >= 0;
            }
            if (e.valid && e.isString != wantString)
                Log("sandbox: entry \"%s\" id type does not match stage_argument", e.name.c_str());
            return e;
        }

        bool LoadConfig(const std::filesystem::path& path, State& state)
        {
            toml::table root;
#if TOML_EXCEPTIONS
            try
            {
                root = toml::parse_file(path.string());
            }
            catch (const toml::parse_error& err)
            {
                Log("sandbox: cannot parse %s: %s", path.string().c_str(), std::string(err.description()).c_str());
                return false;
            }
#else
            auto result = toml::parse_file(path.string());
            if (!result)
            {
                Log("sandbox: cannot parse %s: %s", path.string().c_str(), std::string(result.error().description()).c_str());
                return false;
            }
            root = std::move(result).table();
#endif
            const auto& cfg = root["sandbox"];
            state.stageIsString = cfg["stage_argument"].value_or<std::string>("id") == "string";
            state.localPlayerIndex = cfg["local_player_index"].value_or(0u);
            state.enemyCount = cfg["enemy_count"].value_or(3u);
            state.infiniteAmmo = cfg["infinite_ammo"].value_or(true);
            state.ammoValue = cfg["ammo_value"].value_or(99u);
            state.unlockAllWeapons = cfg["unlock_all_weapons"].value_or(true);
            state.endlessMatch = cfg["endless_match"].value_or(true);

            state.stages.clear();
            state.characters.clear();
            if (auto arr = root["stages"].as_array())
                for (auto& node : *arr)
                    if (auto t = node.as_table())
                        state.stages.push_back(ParseEntry(*t, state.stageIsString));
            if (auto arr = root["characters"].as_array())
                for (auto& node : *arr)
                    if (auto t = node.as_table())
                        state.characters.push_back(ParseEntry(*t, false));
            return true;
        }

        int FindEntry(const std::vector<Entry>& list, const std::string& key)
        {
            if (key.empty())
                return -1;
            char* end = nullptr;
            const long index = std::strtol(key.c_str(), &end, 10);
            if (end && *end == '\0' && index >= 0 && size_t(index) < list.size())
                return int(index);
            for (size_t i = 0; i < list.size(); i++)
                if (Entry::Lower(list[i].name) == Entry::Lower(key))
                    return int(i);
            return -1;
        }

        void PrintList(const char* title, const std::vector<Entry>& list, int selected)
        {
            std::printf("%s:\n", title);
            if (list.empty())
                std::printf("   (none configured: see docs/SANDBOX.md, run with --sandbox-discover)\n");
            for (size_t i = 0; i < list.size(); i++)
                std::printf(" %c %2zu  %-28s id: %s\n", int(i) == selected ? '*' : ' ', i,
                    list[i].name.c_str(), list[i].Describe().c_str());
        }

        void PrintStatusLocked()
        {
            std::printf("sandbox %s | stage: %s | character: %s | enemies %u | ammo %s | weapons %s | endless %s%s\n",
                g_state.active ? "ON" : "OFF",
                g_state.selectedStage >= 0 ? g_state.stages[g_state.selectedStage].name.c_str() : "(game's choice)",
                g_state.selectedCharacter >= 0 ? g_state.characters[g_state.selectedCharacter].name.c_str() : "(game's choice)",
                g_state.enemyCount, g_state.infiniteAmmo ? "infinite" : "normal",
                g_state.unlockAllWeapons ? "all" : "normal", g_state.endlessMatch ? "yes" : "no",
                g_state.discover ? " | DISCOVER" : "");
            std::fflush(stdout);
        }

        int Prompt(const char* title, const std::vector<Entry>& list)
        {
            PrintList(title, list, -1);
            if (list.empty())
                return -1;
            std::printf("pick %s [number or name, Enter = let the game choose]: ", title);
            std::fflush(stdout);
            std::string line;
            if (!platform::ReadStdinLine(line) || line.empty())
                return -1;
            const int i = FindEntry(list, line);
            if (i < 0)
                std::printf("no such entry, letting the game choose\n");
            else if (!list[i].valid)
                std::printf("\"%s\" has no id yet; it will have no effect until you set one\n", list[i].name.c_str());
            return i;
        }

        void Discovered(const char* kind, const std::string& value, const char* extra = "")
        {
            const std::string key = std::string(kind) + ":" + value;
            std::lock_guard lock(g_mutex);
            if (!g_discovered.insert(key).second)
                return;
            Log("sandbox discover: %s id %s %s", kind, value.c_str(), extra);
            std::filesystem::create_directories(g_discoveredPath.parent_path());
            std::ofstream out(g_discoveredPath, std::ios::app);
            out << "[[" << kind << "]]\nname = \"" << kind << " " << g_discovered.size() << "\"  # rename\nid = "
                << value << "\n\n";
        }

        void ConsoleThread()
        {
            std::printf("[sandbox] console ready. Type 'help' for commands.\n");
            std::string line;
            while (platform::ReadStdinLine(line))
            {
                std::string cmd, arg;
                const size_t sp = line.find(' ');
                cmd = line.substr(0, sp);
                if (sp != std::string::npos)
                    arg = line.substr(sp + 1);

                std::lock_guard lock(g_mutex);
                if (cmd == "help")
                {
                    std::printf("  on | off              enable/disable sandbox overrides\n"
                                "  stages | chars        list stages / characters\n"
                                "  stage <n|name|->      pick the stage for the next battle load ('-' = game's choice)\n"
                                "  char <n|name|->       pick the local player's character\n"
                                "  enemies <n>           AI opponents in the next match\n"
                                "  ammo on|off           infinite ammo\n"
                                "  weapons on|off        all weapons unlocked\n"
                                "  endless on|off        suppress end of match\n"
                                "  discover on|off       log stage/character ids the game uses\n"
                                "  status\n");
                    continue;
                }
                auto onOff = [&](bool& flag) { flag = arg == "on" || arg == "1" || arg == "true"; };
                if (cmd == "on") g_state.active = true;
                else if (cmd == "off") g_state.active = false;
                else if (cmd == "stages") { PrintList("stages", g_state.stages, g_state.selectedStage); continue; }
                else if (cmd == "chars") { PrintList("characters", g_state.characters, g_state.selectedCharacter); continue; }
                else if (cmd == "stage") g_state.selectedStage = arg == "-" ? -1 : FindEntry(g_state.stages, arg);
                else if (cmd == "char") g_state.selectedCharacter = arg == "-" ? -1 : FindEntry(g_state.characters, arg);
                else if (cmd == "enemies") g_state.enemyCount = uint32_t(std::strtoul(arg.c_str(), nullptr, 10));
                else if (cmd == "ammo") onOff(g_state.infiniteAmmo);
                else if (cmd == "weapons") onOff(g_state.unlockAllWeapons);
                else if (cmd == "endless") onOff(g_state.endlessMatch);
                else if (cmd == "discover") onOff(g_state.discover);
                else if (cmd != "status" && !cmd.empty()) { std::printf("unknown command '%s' (try 'help')\n", cmd.c_str()); continue; }
                PrintStatusLocked();
            }
        }

        // Writes the chosen stage string into guest memory and returns its address.
        uint32_t GuestStageString(const std::string& text)
        {
            if (g_state.stageStringBuffer == 0)
                g_state.stageStringBuffer = AllocKernel(256);
            const size_t n = std::min<size_t>(text.size(), 255);
            std::memcpy(ToHost(g_state.stageStringBuffer), text.data(), n);
            Write8(g_state.stageStringBuffer + uint32_t(n), 0);
            return g_state.stageStringBuffer;
        }
    }

    void PrintLists(const std::filesystem::path& config)
    {
        State s;
        if (!LoadConfig(config, s))
            return;
        PrintList("stages", s.stages, -1);
        PrintList("characters", s.characters, -1);
    }

    void Init(const Options& options)
    {
        if (!options.enable && !options.discover)
            return;

        {
            std::lock_guard lock(g_mutex);
            if (!LoadConfig(options.config, g_state))
                Log("sandbox: using defaults (no stages or characters)");
            g_state.active = options.enable;
            g_state.discover = options.discover;
            g_state.selectedStage = FindEntry(g_state.stages, options.stage);
            g_state.selectedCharacter = FindEntry(g_state.characters, options.character);
        }

        if (options.enable)
        {
            std::printf("\n=== Acme Arsenal: SANDBOX MODE ===\n"
                        "Start Battle Mode from the game's menu; the stage and character below replace the game's choice.\n\n");
            if (options.stage.empty())
            {
                const int i = Prompt("stage", g_state.stages);
                std::lock_guard lock(g_mutex);
                g_state.selectedStage = i;
            }
            if (options.character.empty())
            {
                const int i = Prompt("character", g_state.characters);
                std::lock_guard lock(g_mutex);
                g_state.selectedCharacter = i;
            }
        }

        {
            std::lock_guard lock(g_mutex);
            PrintStatusLocked();
        }
        std::thread(ConsoleThread).detach();
    }
}

// =============================================================================
// Mid-asm hooks. Names and signatures must match the [[midasm_hook]] entries in
// config/575207D2.toml. The recompiler emits `extern void Name(PPCRegister&...)`
// (or `extern bool` for return_on_true hooks) at global scope.
// =============================================================================
using namespace acme;
using acme::sandbox::g_mutex;
using acme::sandbox::g_state;

// Stage load. Place at the first instruction of the game's "load battle stage"
// function; `stage` is the register that carries the stage id or name pointer.
// It only replaces a stage that is in the [[stages]] list, so menus and other
// levels that go through the same function are left alone.
void SandboxStageHook(PPCRegister& stage)
{
    std::unique_lock lock(g_mutex);
    if (g_state.discover)
    {
        const std::string value = g_state.stageIsString
            ? "\"" + ReadCString(stage.u32, 256) + "\"" : std::to_string(stage.u32);
        lock.unlock();
        sandbox::Discovered("stages", value);
        lock.lock();
    }
    if (!g_state.active || g_state.selectedStage < 0)
        return;

    const bool isBattleStage = std::any_of(g_state.stages.begin(), g_state.stages.end(),
        [&](const auto& e) { return e.Matches(stage.u32); });
    const auto& pick = g_state.stages[g_state.selectedStage];
    if (!isBattleStage || !pick.valid)
        return;

    if (pick.isString)
        stage.u64 = sandbox::GuestStageString(pick.text);
    else
        stage.u64 = uint64_t(pick.number);
    Log("sandbox: stage -> %s (%s)", pick.name.c_str(), pick.Describe().c_str());
}

// Character assignment. Place where a player slot's character is chosen or
// spawned: `player` = player/controller index, `character` = character id.
void SandboxCharacterHook(PPCRegister& player, PPCRegister& character)
{
    std::unique_lock lock(g_mutex);
    if (g_state.discover)
    {
        const std::string value = std::to_string(character.u32);
        const std::string extra = "(player " + std::to_string(player.u32) + ")";
        lock.unlock();
        sandbox::Discovered("characters", value, extra.c_str());
        lock.lock();
    }
    if (!g_state.active || g_state.selectedCharacter < 0 || player.u32 != g_state.localPlayerIndex)
        return;
    const auto& pick = g_state.characters[g_state.selectedCharacter];
    if (!pick.valid)
        return;
    character.u64 = uint64_t(pick.number);
    Log("sandbox: player %u character -> %s (%lld)", player.u32, pick.name.c_str(), (long long)pick.number);
}

// AI opponent count. Place after the instruction that loads the battle-mode
// bot/CPU-player count into `count` (after_instruction = true).
void SandboxEnemyCountHook(PPCRegister& count)
{
    std::lock_guard lock(g_mutex);
    if (g_state.discover)
        Log("sandbox discover: enemy count read = %u", count.u32);
    if (g_state.active)
        count.u64 = g_state.enemyCount;
}

// Weapon-unlocked query. Place at the first instruction of the "is weapon
// unlocked/available" function with return_on_true = true: returning true
// makes that function return immediately with r3 = 1.
bool SandboxWeaponUnlockedHook(PPCRegister& r3)
{
    std::lock_guard lock(g_mutex);
    if (!g_state.active || !g_state.unlockAllWeapons)
        return false;
    r3.u64 = 1;
    return true;
}

// Ammo. Place after the instruction that computes the decremented ammo count
// (after_instruction = true), before it is stored back.
void SandboxAmmoHook(PPCRegister& ammo)
{
    std::lock_guard lock(g_mutex);
    if (g_state.active && g_state.infiniteAmmo)
        ammo.u64 = g_state.ammoValue;
}

// End of match. Place at the first instruction of the "is match over / has a
// player won" check with return_on_true = true: the function returns r3 = 0.
bool SandboxMatchOverHook(PPCRegister& r3)
{
    std::lock_guard lock(g_mutex);
    if (!g_state.active || !g_state.endlessMatch)
        return false;
    r3.u64 = 0;
    return true;
}
