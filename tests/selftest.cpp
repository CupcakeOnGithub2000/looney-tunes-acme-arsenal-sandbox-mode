// Runtime self-test. Calls the kernel imports directly, the way recompiled
// code calls them, against a scratch disc/user directory. Needs no XEX.
//
//   cmake --build build --target acme_selftest && ./build/acme_selftest
#include "runtime/guest.h"
#include "runtime/gpu/gpu.h"
#include "runtime/gpu/registers.h"
#include "runtime/gpu/texture.h"
#include "runtime/memory.h"
#include "runtime/mods/sandbox.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include "runtime/platform.h"
#include <vector>

PPC_EXTERN_FUNC(__imp__NtCreateFile);
PPC_EXTERN_FUNC(__imp__NtReadFile);
PPC_EXTERN_FUNC(__imp__NtWriteFile);
PPC_EXTERN_FUNC(__imp__NtClose);
PPC_EXTERN_FUNC(__imp__NtCreateEvent);
PPC_EXTERN_FUNC(__imp__NtWaitForSingleObjectEx);
PPC_EXTERN_FUNC(__imp__NtQueryInformationFile);
PPC_EXTERN_FUNC(__imp__NtSetInformationFile);
PPC_EXTERN_FUNC(__imp__NtQueryDirectoryFile);
PPC_EXTERN_FUNC(__imp__NtQueryFullAttributesFile);
PPC_EXTERN_FUNC(__imp__NtCreateIoCompletion);
PPC_EXTERN_FUNC(__imp__NtRemoveIoCompletion);
PPC_EXTERN_FUNC(__imp__VdInitializeRingBuffer);
PPC_EXTERN_FUNC(__imp__VdEnableRingBufferRPtrWriteBack);
PPC_EXTERN_FUNC(__imp__VdGetSystemCommandBuffer);
PPC_EXTERN_FUNC(__imp__VdQueryVideoFlags);
PPC_EXTERN_FUNC(__imp__VdInitializeScalerCommandBuffer);
PPC_EXTERN_FUNC(__imp__VdSwap);
void SandboxStageHook(PPCRegister& stage);
void SandboxCharacterHook(PPCRegister& player, PPCRegister& character);
bool SandboxWeaponUnlockedHook(PPCRegister& r3);

using namespace acme;
namespace fs = std::filesystem;

namespace
{
    int g_failures = 0;

    void Check(bool ok, const char* what)
    {
        std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
        if (!ok) g_failures++;
    }

    uint32_t g_scratch = 0;
    uint32_t g_scratchTop = 0;
    uint32_t Scratch(uint32_t size)
    {
        const uint32_t a = g_scratchTop;
        g_scratchTop += (size + 0xF) & ~0xFu;
        return a;
    }

    // OBJECT_ATTRIBUTES + ANSI_STRING + text in guest memory.
    uint32_t ObjectAttributes(const std::string& path, uint32_t root = 0)
    {
        const uint32_t text = Scratch(uint32_t(path.size() + 1));
        std::memcpy(ToHost(text), path.c_str(), path.size() + 1);
        const uint32_t ansi = Scratch(8);
        Write16(ansi, uint16_t(path.size()));
        Write16(ansi + 2, uint16_t(path.size() + 1));
        Write32(ansi + 4, text);
        const uint32_t oa = Scratch(12);
        Write32(oa, root);
        Write32(oa + 4, ansi);
        Write32(oa + 8, 0x40); // OBJ_CASE_INSENSITIVE
        return oa;
    }

    uint32_t Open(PPCContext& ctx, const std::string& path, uint32_t access, uint32_t disposition, uint32_t options,
        uint32_t* handle, uint32_t* information = nullptr)
    {
        const uint32_t out = Scratch(4), iosb = Scratch(8);
        ctx.r3.u64 = out; ctx.r4.u64 = access; ctx.r5.u64 = ObjectAttributes(path); ctx.r6.u64 = iosb;
        ctx.r7.u64 = 0; ctx.r8.u64 = 0; ctx.r9.u64 = 7; ctx.r10.u64 = disposition;
        Write32(ctx.r1.u32 + 0x54, options); // 9th argument: CreateOptions
        __imp__NtCreateFile(ctx, g_base);
        *handle = Read32(out);
        if (information) *information = Read32(iosb + 4);
        return ctx.r3.u32;
    }

    uint32_t Read(PPCContext& ctx, uint32_t handle, uint32_t event, uint32_t apcContext, uint32_t buffer,
        uint32_t length, int64_t offset, bool useOffset, uint32_t* iosbOut)
    {
        const uint32_t iosb = Scratch(8), off = Scratch(8);
        Write64(off, uint64_t(offset));
        ctx.r3.u64 = handle; ctx.r4.u64 = event; ctx.r5.u64 = 0; ctx.r6.u64 = apcContext;
        ctx.r7.u64 = iosb; ctx.r8.u64 = buffer; ctx.r9.u64 = length; ctx.r10.u64 = useOffset ? off : 0;
        __imp__NtReadFile(ctx, g_base);
        *iosbOut = iosb;
        return ctx.r3.u32;
    }
}

int main()
{
    const fs::path root = fs::temp_directory_path() / ("acme_selftest_" + std::to_string(acme::platform::ProcessId()));
    fs::create_directories(root / "game" / "Data" / "Levels");
    std::vector<uint8_t> content(5000);
    for (size_t i = 0; i < content.size(); i++) content[i] = uint8_t(i * 7);
    std::ofstream(root / "game" / "Data" / "Levels" / "Test.BIN", std::ios::binary)
        .write(reinterpret_cast<const char*>(content.data()), std::streamsize(content.size()));
    std::ofstream(root / "game" / "Data" / "Levels" / "readme.txt") << "x";
    acme::platform::SetEnv("ACME_GAME_DIR", (root / "game").string().c_str());
    acme::platform::SetEnv("ACME_USER_DIR", (root / "user").string().c_str());

    MemoryInit();
    g_scratch = g_scratchTop = AllocKernel(0x100000);
    auto ctx = std::make_unique<PPCContext>();
    ctx->r1.u64 = AllocKernel(0x10000) + 0x8000;

    std::printf("file I/O\n");
    uint32_t handle = 0, info = 0;
    Check(Open(*ctx, "game:\\data\\LEVELS\\test.bin", 0x80000000, 1, 0x40, &handle, &info) == status::SUCCESS && info == 1,
        "case-insensitive NtCreateFile(game:\\data\\LEVELS\\test.bin), Information = FILE_OPENED");
    uint32_t h2 = 0;
    Check(Open(*ctx, "\\Device\\Cdrom0\\Data\\Levels\\Test.BIN", 0x80000000, 1, 0, &h2) == status::SUCCESS,
        "\\Device\\Cdrom0 path resolves to the same disc root");
    Check(Open(*ctx, "game:\\data\\missing.bin", 0x80000000, 1, 0, &h2) == status::OBJECT_NAME_NOT_FOUND,
        "missing file -> STATUS_OBJECT_NAME_NOT_FOUND");
    Check(Open(*ctx, "game:\\nodir\\missing.bin", 0x80000000, 1, 0, &h2) == status::OBJECT_PATH_NOT_FOUND,
        "missing directory -> STATUS_OBJECT_PATH_NOT_FOUND");
    Check(Open(*ctx, "game:\\new.bin", 0x40000000, 2, 0, &h2) == status::ACCESS_DENIED,
        "creating a file on the read-only disc -> STATUS_ACCESS_DENIED");

    // Event-based "async" read.
    const uint32_t evOut = Scratch(4);
    ctx->r3.u64 = evOut; ctx->r4.u64 = 0; ctx->r5.u64 = 1 /*SynchronizationEvent*/; ctx->r6.u64 = 0;
    __imp__NtCreateEvent(*ctx, g_base);
    const uint32_t event = Read32(evOut);
    const uint32_t buffer = Scratch(0x1000);
    uint32_t iosb = 0;
    uint32_t st = Read(*ctx, handle, event, 0, buffer, 2048, 4096, true, &iosb);
    Check(st == status::SUCCESS && Read32(iosb) == 0 && Read32(iosb + 4) == 904,
        "NtReadFile(off 4096, len 2048) on a 5000-byte file: SUCCESS, IOSB = {0, 904}");
    Check(std::memcmp(ToHost(buffer), content.data() + 4096, 904) == 0, "read data matches the file");

    const uint32_t zeroTimeout = Scratch(8);
    Write64(zeroTimeout, 0);
    auto waitEvent = [&] {
        ctx->r3.u64 = event; ctx->r4.u64 = 1; ctx->r5.u64 = 0; ctx->r6.u64 = zeroTimeout;
        __imp__NtWaitForSingleObjectEx(*ctx, g_base);
        return ctx->r3.u32;
    };
    Check(waitEvent() == status::SUCCESS, "event is signalled when the read completes");
    Check(waitEvent() == status::TIMEOUT, "auto-reset event is consumed by the wait");

    st = Read(*ctx, handle, 0, 0, buffer, 16, 5000, true, &iosb);
    Check(st == status::END_OF_FILE && Read32(iosb) == status::END_OF_FILE && Read32(iosb + 4) == 0,
        "read at EOF -> STATUS_END_OF_FILE in both r3 and the IOSB");

    // File pointer: set to 10, read 4 bytes with ByteOffset = NULL, expect position 14.
    const uint32_t pos = Scratch(8), posIosb = Scratch(8);
    Write64(pos, 10);
    ctx->r3.u64 = handle; ctx->r4.u64 = posIosb; ctx->r5.u64 = pos; ctx->r6.u64 = 8; ctx->r7.u64 = 14;
    __imp__NtSetInformationFile(*ctx, g_base);
    st = Read(*ctx, handle, 0, 0, buffer, 4, 0, false, &iosb);
    ctx->r3.u64 = handle; ctx->r4.u64 = posIosb; ctx->r5.u64 = pos; ctx->r6.u64 = 8; ctx->r7.u64 = 14;
    __imp__NtQueryInformationFile(*ctx, g_base);
    Check(st == status::SUCCESS && std::memcmp(ToHost(buffer), content.data() + 10, 4) == 0 && Read64(pos) == 14,
        "ByteOffset = NULL reads at the file pointer and advances it");

    // FILE_USE_FILE_POINTER_POSITION
    st = Read(*ctx, handle, 0, 0, buffer, 2, -2, true, &iosb);
    Check(st == status::SUCCESS && std::memcmp(ToHost(buffer), content.data() + 14, 2) == 0,
        "ByteOffset = FILE_USE_FILE_POINTER_POSITION behaves like NULL");

    const uint32_t stdInfo = Scratch(0x18);
    ctx->r3.u64 = handle; ctx->r4.u64 = posIosb; ctx->r5.u64 = stdInfo; ctx->r6.u64 = 0x18; ctx->r7.u64 = 5;
    __imp__NtQueryInformationFile(*ctx, g_base);
    Check(ctx->r3.u32 == 0 && Read64(stdInfo + 8) == 5000, "FileStandardInformation EndOfFile = 5000");

    // I/O completion port.
    const uint32_t portOut = Scratch(4);
    ctx->r3.u64 = portOut; __imp__NtCreateIoCompletion(*ctx, g_base);
    const uint32_t port = Read32(portOut);
    const uint32_t completionInfo = Scratch(8);
    Write32(completionInfo, port); Write32(completionInfo + 4, 0xC0DE);
    ctx->r3.u64 = handle; ctx->r4.u64 = posIosb; ctx->r5.u64 = completionInfo; ctx->r6.u64 = 8; ctx->r7.u64 = 30;
    __imp__NtSetInformationFile(*ctx, g_base);
    Read(*ctx, handle, 0, 0x1234, buffer, 100, 0, true, &iosb);
    const uint32_t keyOut = Scratch(4), ctxOut = Scratch(4), packetIosb = Scratch(8);
    ctx->r3.u64 = port; ctx->r4.u64 = keyOut; ctx->r5.u64 = ctxOut; ctx->r6.u64 = packetIosb; ctx->r7.u64 = zeroTimeout;
    __imp__NtRemoveIoCompletion(*ctx, g_base);
    Check(ctx->r3.u32 == 0 && Read32(keyOut) == 0xC0DE && Read32(ctxOut) == 0x1234 && Read32(packetIosb + 4) == 100,
        "read on a port-associated handle posts {key, ApcContext, status, bytes}");

    // Directory enumeration with a mask.
    uint32_t dir = 0;
    Open(*ctx, "game:\\DATA\\levels", 0x80000000, 1, 0x1, &dir);
    const uint32_t mask = ObjectAttributes("*.bin");
    const uint32_t dirBuf = Scratch(0x200), dirIosb = Scratch(8);
    auto next = [&] {
        ctx->r3.u64 = dir; ctx->r4.u64 = 0; ctx->r5.u64 = 0; ctx->r6.u64 = 0; ctx->r7.u64 = dirIosb;
        ctx->r8.u64 = dirBuf; ctx->r9.u64 = 0x200; ctx->r10.u64 = Read32(mask + 4);
        Write32(ctx->r1.u32 + 0x54, 0);
        __imp__NtQueryDirectoryFile(*ctx, g_base);
        return ctx->r3.u32;
    };
    const bool first = next() == status::SUCCESS &&
        std::string(reinterpret_cast<char*>(ToHost(dirBuf + 0x40)), Read32(dirBuf + 0x3C)) == "Test.BIN" &&
        Read64(dirBuf + 0x28) == 5000;
    Check(first, "NtQueryDirectoryFile(\"*.bin\") returns Test.BIN with size 5000");
    Check(next() == status::NO_MORE_FILES, "then STATUS_NO_MORE_FILES (readme.txt filtered out)");

    // Writable user storage.
    uint32_t save = 0;
    Check(Open(*ctx, "hdd:\\Saves\\..\\slot0.sav", 0x40000000 | 0x80000000, 5, 0, &save) == status::SUCCESS,
        "create on hdd: (writable, '..' collapsed)");
    const uint32_t wIosb = Scratch(8);
    std::memcpy(ToHost(buffer), "ACME", 4);
    ctx->r3.u64 = save; ctx->r4.u64 = 0; ctx->r5.u64 = 0; ctx->r6.u64 = 0; ctx->r7.u64 = wIosb;
    ctx->r8.u64 = buffer; ctx->r9.u64 = 4; ctx->r10.u64 = 0;
    __imp__NtWriteFile(*ctx, g_base);
    ctx->r3.u64 = save; __imp__NtClose(*ctx, g_base);
    std::ifstream saved(root / "user" / "hdd" / "slot0.sav");
    std::string savedText((std::istreambuf_iterator<char>(saved)), {});
    Check(savedText == "ACME", "NtWriteFile data lands in userdata/hdd/slot0.sav");

    std::printf("sandbox\n");
    const fs::path cfg = root / "sandbox.toml";
    std::ofstream(cfg) << "[sandbox]\nstage_argument = \"id\"\nlocal_player_index = 0\n"
                          "[[stages]]\nname = \"Arena A\"\nid = 7\n[[stages]]\nname = \"Arena B\"\nid = 9\n"
                          "[[characters]]\nname = \"Hero\"\nid = 2\n[[characters]]\nname = \"Boss\"\nid = 11\n";
    sandbox::Options options;
    options.enable = true;
    options.stage = "Arena B";
    options.character = "1";
    options.config = cfg;
    sandbox::Init(options);

    PPCRegister stageReg{}, player{}, character{}, r3{};
    stageReg.u64 = 7;
    SandboxStageHook(stageReg);
    Check(stageReg.u32 == 9, "battle stage 7 is redirected to the picked stage 9");
    stageReg.u64 = 42;
    SandboxStageHook(stageReg);
    Check(stageReg.u32 == 42, "non-battle stage 42 (menu/story) is left alone");
    player.u64 = 0; character.u64 = 2;
    SandboxCharacterHook(player, character);
    Check(character.u32 == 11, "local player 0 gets the picked character (Boss = 11)");
    player.u64 = 1; character.u64 = 3;
    SandboxCharacterHook(player, character);
    Check(character.u32 == 3, "other players keep their character");
    Check(SandboxWeaponUnlockedHook(r3) && r3.u32 == 1, "weapon-unlocked hook forces TRUE and returns early");

    // ---- Video: Vd* imports drive the software GPU --------------------------------
    std::printf("video\n");
    {
        // The physical heap keeps clear of the image's physical alias.
        const uint32_t big = g_physicalHeap.Alloc(0x3000000, 0x1000);
        const uint32_t imagePhys = PPC_IMAGE_BASE & 0x1FFFFFFF;
        Check(big != 0 && ((big & 0x1FFFFFFF) >= imagePhys + PPC_IMAGE_SIZE || (big & 0x1FFFFFFF) + 0x3000000 <= imagePhys),
            "physical allocations never alias the XEX image's physical range");
        g_physicalHeap.Free(big);

        static std::mutex frameMutex;
        static std::vector<gpu::Frame> frames;
        gpu::Options options;
        options.workerThreads = 2;
        options.vblank = false;
        options.present = [](gpu::Frame&& f) { std::lock_guard lock(frameMutex); frames.push_back(std::move(f)); };
        gpu::Init(options);

        const uint32_t p0 = Scratch(0x94), p1 = Scratch(4);
        ctx->r3.u64 = p0; ctx->r4.u64 = p1;
        __imp__VdGetSystemCommandBuffer(*ctx, g_base);
        Check(Read32(p0) == 0xBEEF0000 && Read32(p1) == 0xBEEF0001, "VdGetSystemCommandBuffer markers");
        __imp__VdQueryVideoFlags(*ctx, g_base);
        Check(ctx->r3.u32 == 3, "VdQueryVideoFlags: widescreen, 720p");

        const uint32_t ring = g_physicalHeap.Alloc(0x1000, 0x1000);
        const uint32_t writeback = g_physicalHeap.Alloc(64, 64);
        ctx->r3.u64 = ring & 0x1FFFFFFF; ctx->r4.u64 = 9; // 4 KiB
        __imp__VdInitializeRingBuffer(*ctx, g_base);
        ctx->r3.u64 = writeback & 0x1FFFFFFF; ctx->r4.u64 = 6;
        __imp__VdEnableRingBufferRPtrWriteBack(*ctx, g_base);

        // Scaler command buffer: (10 parameters), destination, dword count.
        const uint32_t scaler = g_physicalHeap.Alloc(64, 16);
        const uint32_t stack = ctx->r1.u32;
        Write32(stack + 0x54 + (10 - 8) * 8, scaler);
        Write32(stack + 0x54 + (11 - 8) * 8, 16);
        __imp__VdInitializeScalerCommandBuffer(*ctx, g_base);
        Check(ctx->r3.u32 == 16 && Read32(scaler) == 0x80000000 && Read32(scaler + 60) == 0x80000000,
            "VdInitializeScalerCommandBuffer fills its buffer with NOPs");

        // A 40x20 tiled 8_8_8_8 front buffer, as a resolve leaves it.
        const uint32_t fb = g_physicalHeap.Alloc(64 * 32 * 4, 0x1000);
        for (uint32_t y = 0; y < 20; y++)
            for (uint32_t x = 0; x < 40; x++)
                Write32(fb + gpu::TiledOffset2D(x, y, 64, 4) * 4, (x * 5) | ((y * 10) << 8) | (99u << 16));
        const uint32_t fetch = Scratch(24);
        const uint32_t fetchDwords[6] = { 2u | (1u << 31) | (2u << 22), 0x80u | (fb & 0x1FFFF000), 39u | (19u << 13), 0, 0, 1u << 9 };
        for (int i = 0; i < 6; i++)
            Write32(fetch + 4 * i, fetchDwords[i]);
        const uint32_t fbPtr = Scratch(4), formatPtr = Scratch(4), colorSpacePtr = Scratch(4), widthPtr = Scratch(4), heightPtr = Scratch(4);
        Write32(fbPtr, fb & 0x1FFFFFFF);
        Write32(formatPtr, 6);
        Write32(colorSpacePtr, 0);
        Write32(widthPtr, 40);
        Write32(heightPtr, 20);
        ctx->r3.u64 = ring; ctx->r4.u64 = fetch; ctx->r5.u64 = 0; ctx->r6.u64 = p0; ctx->r7.u64 = p1;
        ctx->r8.u64 = fbPtr; ctx->r9.u64 = formatPtr; ctx->r10.u64 = colorSpacePtr;
        Write32(stack + 0x54, widthPtr);
        Write32(stack + 0x54 + 8, heightPtr);
        __imp__VdSwap(*ctx, g_base);
        Check(Read32(ring + 7 * 4) == gpu::pm4::Type3(gpu::pm4::XE_SWAP, 4) && Read32(ring + 8 * 4) == gpu::pm4::kSwapSignature,
            "VdSwap writes the swap packet into the ring");

        // The game then advances the write pointer; the GPU thread presents the frame.
        Write32(gpu::kMmioBase + gpu::reg::CP_RB_WPTR * 4, 64);
        bool presented = false;
        for (int i = 0; i < 500 && !presented; i++)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            std::lock_guard lock(frameMutex);
            presented = !frames.empty();
        }
        Check(presented, "the GPU thread runs the ring and presents the swapped frame");
        if (presented)
        {
            std::lock_guard lock(frameMutex);
            const gpu::Frame& f = frames[0];
            Check(f.width == 40 && f.height == 20 && f.pixels[7 * 40 + 9] == (45u | (70u << 8) | (99u << 16) | 0xFF000000u),
                "presented frame has the front buffer's size and pixels");
        }
        for (int i = 0; i < 200 && Read32(writeback) != 64; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        Check(Read32(writeback) == 64, "read pointer written back after the swap");
        Check(gpu::GetStats().swaps == 1, "one swap counted");
        gpu::Shutdown();
    }

    std::fprintf(stderr, "selftest: cleaning up\n");
    std::error_code ec;
    fs::remove_all(root, ec);
    if (ec)
        std::fprintf(stderr, "selftest: could not remove %s: %s\n", root.string().c_str(), ec.message().c_str());
    std::printf("%s (%d failure%s)\n", g_failures ? "FAILED" : "ALL PASSED", g_failures, g_failures == 1 ? "" : "s");
    // Detached runtime threads (I/O completion dispatcher, sandbox console) are
    // still running. Leave the way the game does, without static destructors
    // that would tear down state those threads use.
    std::fflush(nullptr);
    std::_Exit(g_failures ? 1 : 0);
}
