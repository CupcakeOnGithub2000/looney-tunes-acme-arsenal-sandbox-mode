// Command processor: fetches PM4 packets from the ring buffer (and the
// indirect buffers it points to) and executes them.
//
// Packet types (first dword, bits 30-31):
//   0: write N consecutive registers (or one register N times)
//   1: write two registers
//   2: no-op
//   3: opcode + payload (draws, constants, shader loads, fences, ...)
#include "runtime/gpu/gpu_internal.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string>

namespace acme::gpu
{
    uint32_t g_regs[reg::kCount];
    AtomicStats g_stats;

    namespace
    {
        Options g_options;
        std::atomic<bool> g_running{false};
        std::thread g_cpThread, g_vblankThread;
        WorkerPool g_pool;

        uint32_t g_imagePhysBegin = 0, g_imagePhysEnd = 0;

        std::mutex g_ringMutex;         // guards the ring state against re-initialisation
        uint32_t g_ringBase = 0;        // guest address
        uint32_t g_ringDwords = 0;
        uint32_t g_writeback = 0;       // guest address of the read-pointer write-back (0 = off)
        uint32_t g_rptr = 0;            // dwords
        std::atomic<bool> g_ringReady{false};

        uint64_t g_binMask = ~0ull, g_binSelect = ~0ull;
        std::atomic<uint32_t> g_swapCounter{0};

        bool LogEnabled()
        {
            static const bool on = [] { const char* v = std::getenv("ACME_LOG_GPU"); return v && v[0] && v[0] != '0'; }();
            return on;
        }

        // ACME_LOG_GPU=1: every resolve and swap, and every draw of the first three frames.
        void TraceDraw(const DrawCall& call)
        {
            if (!LogEnabled())
                return;
            const uint32_t mode = g_regs[reg::RB_MODECONTROL] & 7;
            if (mode == uint32_t(EdramMode::kCopy))
            {
                Log("gpu: resolve: copy control 0x%08X -> 0x%08X (dest info 0x%08X, pitch 0x%08X)",
                    g_regs[reg::RB_COPY_CONTROL], g_regs[reg::RB_COPY_DEST_BASE], g_regs[reg::RB_COPY_DEST_INFO],
                    g_regs[reg::RB_COPY_DEST_PITCH]);
                return;
            }
            if (g_stats.swaps.load() >= 3)
                return;
            Log("gpu: draw: primitive 0x%02X, %u indices (%s%s), mode %u, surface 0x%08X, colour 0x%08X, depth 0x%08X",
                uint32_t(call.primitive), call.indexCount,
                call.source == IndexSource::kAuto ? "auto" : call.source == IndexSource::kDma ? "dma" : "immediate",
                call.index32 ? ", 32-bit" : "", mode, g_regs[reg::RB_SURFACE_INFO], g_regs[reg::RB_COLOR_INFO],
                g_regs[reg::RB_DEPTH_INFO]);
        }

        void LogOnce(const std::string& key, const char* fmt, uint32_t a = 0, uint32_t b = 0)
        {
            static std::mutex mutex;
            static std::vector<std::string> seen;
            {
                std::lock_guard lock(mutex);
                if (std::find(seen.begin(), seen.end(), key) != seen.end())
                    return;
                seen.push_back(key);
            }
            Log(fmt, a, b);
        }

        // An acquire load: the guest writes packets, then the write pointer; reads of
        // the ring must not be moved ahead of reading the pointer.
        uint32_t MmioRead(uint32_t index)
        {
            const uint32_t v = __atomic_load_n(reinterpret_cast<const uint32_t*>(g_base + kMmioBase + index * 4), __ATOMIC_ACQUIRE);
            return __builtin_bswap32(v);
        }

        // ---- Packet reader over a ring (wraps) or a linear buffer --------------------
        struct Reader
        {
            uint32_t base = 0;  // guest address of dword 0
            uint32_t size = 0;  // ring size in dwords; 0 = linear
            uint32_t pos = 0, end = 0;

            uint32_t Available() const { return size ? (end + size - pos) % size : end - pos; }
            uint32_t Read()
            {
                const uint32_t v = LoadBE32(base + pos * 4);
                pos = size ? (pos + 1) % size : pos + 1;
                return v;
            }
            void Skip(uint32_t n) { pos = size ? (pos + n) % size : pos + n; }
        };

        enum class PacketResult { kOk, kIncomplete };

        bool Compare(uint32_t function, uint32_t value, uint32_t reference)
        {
            switch (function & 7)
            {
            case 0: return false;
            case 1: return value < reference;
            case 2: return value <= reference;
            case 3: return value == reference;
            case 4: return value != reference;
            case 5: return value >= reference;
            case 6: return value > reference;
            default: return true;
            }
        }

        uint32_t PollValue(uint32_t waitInfo, uint32_t address)
        {
            if (waitInfo & 0x10) // memory
                return GpuRead32(PhysToGuest(address & ~3u), address & 3);
            const uint32_t index = address & 0xFFFF;
            return index < reg::kCount ? MmioRead(index) : 0;
        }

        // Waits until (poll & mask) <function> reference. Memory waits last as
        // long as the GPU runs (the CPU will write eventually); register waits
        // give up after two seconds, since only this thread changes most registers.
        void WaitRegMem(uint32_t waitInfo, uint32_t address, uint32_t reference, uint32_t mask)
        {
            const bool memory = (waitInfo & 0x10) != 0;
            const auto start = std::chrono::steady_clock::now();
            for (uint32_t spin = 0;; ++spin)
            {
                if (Compare(waitInfo, PollValue(waitInfo, address) & mask, reference))
                    return;
                const auto waited = std::chrono::steady_clock::now() - start;
                if ((!memory || !g_running) && waited > std::chrono::seconds(2))
                {
                    LogOnce("wait" + std::to_string(address),
                        memory ? "gpu: WAIT_REG_MEM on memory 0x%08X never matched; continuing"
                               : "gpu: WAIT_REG_MEM on register 0x%04X never matched; continuing",
                        address);
                    return;
                }
                if (memory && !g_running && waited > std::chrono::seconds(1))
                    return;
                if (spin < 64)
                    std::this_thread::yield();
                else
                    std::this_thread::sleep_for(std::chrono::microseconds(spin < 1000 ? 50 : 500));
            }
        }

        void RaiseInterrupt(uint32_t source, uint32_t cpu)
        {
            if (g_options.interrupt)
                g_options.interrupt(source, cpu);
        }

        uint32_t ConstantBase(uint32_t type)
        {
            switch (type)
            {
            case 0: return reg::SHADER_CONSTANT_000_X;
            case 1: return reg::SHADER_CONSTANT_FETCH_00_0;
            case 2: return reg::SHADER_CONSTANT_BOOL_000_031;
            case 3: return reg::SHADER_CONSTANT_LOOP_00;
            case 4: return 0x2000;
            default: return 0xFFFFFFFF;
            }
        }

        PacketResult ExecutePacket(Reader& r, int depth);

        void ExecuteBuffer(Reader& r, int depth)
        {
            while (r.Available() > 0)
            {
                const uint32_t start = r.pos;
                if (ExecutePacket(r, depth) == PacketResult::kIncomplete)
                {
                    r.pos = start;
                    Log("gpu: truncated packet 0x%08X at the end of a command buffer", LoadBE32(r.base + start * 4));
                    return;
                }
            }
        }

        void ExecuteType3(Reader& r, uint32_t opcode, uint32_t count, int depth)
        {
            uint32_t consumed = 0;
            auto read = [&]() -> uint32_t
            {
                if (consumed >= count)
                    return 0;
                ++consumed;
                return r.Read();
            };

            switch (opcode)
            {
            case pm4::ME_INIT: case pm4::NOP: case pm4::WAIT_FOR_IDLE: case pm4::CONTEXT_UPDATE:
            case pm4::INVALIDATE_STATE: case pm4::SET_SHADER_BASES: case pm4::VIZ_QUERY:
            case pm4::WAIT_UNTIL_READ: case pm4::WAIT_IB_PFD_COMPLETE: case pm4::SET_STATE:
            case pm4::SET_BIN_BASE_OFFSET: case pm4::IM_STORE: case pm4::EVENT_WRITE_CFL:
            case pm4::COND_EXEC: case pm4::MEM_WRITE_CNTR:
                break;

            case pm4::INTERRUPT:
            {
                const uint32_t cpuMask = read();
                for (uint32_t cpu = 0; cpu < 6; cpu++)
                    if (cpuMask & (1u << cpu))
                        RaiseInterrupt(1, cpu);
                break;
            }

            case pm4::INDIRECT_BUFFER:
            case pm4::INDIRECT_BUFFER_PFD:
            {
                const uint32_t address = read();
                const uint32_t length = read() & 0xFFFFF;
                if (depth >= 4)
                {
                    LogOnce("ibdepth", "gpu: indirect buffers nested too deep; ignored");
                    break;
                }
                Reader ib;
                ib.base = PhysToGuest(address & ~3u);
                ib.end = length;
                ExecuteBuffer(ib, depth + 1);
                break;
            }

            case pm4::WAIT_REG_MEM:
            {
                const uint32_t info = read(), address = read(), reference = read(), mask = read();
                read(); // wait interval
                WaitRegMem(info, address, reference, mask);
                break;
            }
            case pm4::WAIT_REG_EQ:
            case pm4::WAIT_REG_GTE:
            {
                const uint32_t index = read(), reference = read();
                WaitRegMem(opcode == pm4::WAIT_REG_EQ ? 3 : 5, index, reference, 0xFFFFFFFF);
                break;
            }

            case pm4::REG_RMW:
            {
                const uint32_t info = read(), andMask = read(), orMask = read();
                const uint32_t index = info & 0x1FFF;
                uint32_t value = MmioRead(index);
                value &= (info >> 31) ? MmioRead(andMask & 0x1FFF) : andMask;
                value |= ((info >> 30) & 1) ? MmioRead(orMask & 0x1FFF) : orMask;
                WriteRegister(index, value);
                break;
            }

            case pm4::REG_TO_MEM:
            {
                const uint32_t index = read() & 0xFFFF, address = read();
                GpuWrite32(PhysToGuest(address & ~3u), index < reg::kCount ? MmioRead(index) : 0, address & 3);
                break;
            }

            case pm4::MEM_WRITE:
            {
                const uint32_t address = read();
                const uint32_t guest = PhysToGuest(address & ~3u);
                for (uint32_t i = 0; i + 1 < count; i++)
                    GpuWrite32(guest + i * 4, read(), address & 3);
                break;
            }

            case pm4::COND_WRITE:
            {
                const uint32_t info = read(), poll = read(), reference = read(), mask = read();
                const uint32_t writeAddress = read(), data = read();
                if (Compare(info, PollValue(info, poll) & mask, reference))
                {
                    if (info & 0x100)
                        GpuWrite32(PhysToGuest(writeAddress & ~3u), data, writeAddress & 3);
                    else
                        WriteRegister(writeAddress & 0xFFFF, data);
                }
                break;
            }

            case pm4::EVENT_WRITE:
                WriteRegister(reg::VGT_EVENT_INITIATOR, read() & 0x3F);
                break;

            case pm4::EVENT_WRITE_SHD:
            {
                // The fence D3D waits on: write a value (or the swap counter) to memory.
                const uint32_t initiator = read(), address = read(), value = read();
                WriteRegister(reg::VGT_EVENT_INITIATOR, initiator & 0x3F);
                const uint32_t data = (initiator >> 31) ? g_swapCounter.load() : value;
                GpuWrite32(PhysToGuest(address & ~3u), data, address & 3);
                break;
            }

            case pm4::EVENT_WRITE_EXT:
            {
                // Screen extents: report "everything".
                const uint32_t initiator = read(), address = read();
                WriteRegister(reg::VGT_EVENT_INITIATOR, initiator & 0x3F);
                const uint16_t extents[6] = { 0, 2560 >> 3, 0, 2560 >> 3, 0, 1 };
                const uint32_t guest = PhysToGuest(address & ~3u);
                for (int i = 0; i < 6; i++)
                {
                    g_base[guest + i * 2] = uint8_t(extents[i] >> 8);
                    g_base[guest + i * 2 + 1] = uint8_t(extents[i]);
                }
                break;
            }

            case pm4::EVENT_WRITE_ZPD:
                // Occlusion query end: no sample counts are tracked.
                WriteRegister(reg::VGT_EVENT_INITIATOR, read() & 0x3F);
                break;

            case pm4::DRAW_INDX:
            case pm4::DRAW_INDX_BIN:
            {
                read(); // viz query
                const uint32_t initiator = read();
                WriteRegister(reg::VGT_DRAW_INITIATOR, initiator);
                DrawCall call;
                call.primitive = PrimitiveType(initiator & 0x3F);
                call.source = IndexSource((initiator >> 6) & 3);
                call.index32 = (initiator >> 11) & 1;
                call.indexCount = initiator >> 16;
                if (call.source == IndexSource::kDma)
                {
                    call.indexBase = PhysToGuest(read());
                    call.indexEndian = read() >> 30;
                }
                else if (call.source == IndexSource::kImmediate)
                {
                    while (consumed < count)
                        call.immediate.push_back(read());
                }
                TraceDraw(call);
                Draw(call);
                break;
            }
            case pm4::DRAW_INDX_2:
            case pm4::DRAW_INDX_2_BIN:
            {
                const uint32_t initiator = read();
                WriteRegister(reg::VGT_DRAW_INITIATOR, initiator);
                DrawCall call;
                call.primitive = PrimitiveType(initiator & 0x3F);
                call.source = IndexSource((initiator >> 6) & 3);
                call.index32 = (initiator >> 11) & 1;
                call.indexCount = initiator >> 16;
                if (call.source == IndexSource::kDma)
                    call.source = IndexSource::kAuto; // DRAW_INDX_2 carries no index buffer
                while (consumed < count)
                    call.immediate.push_back(read());
                TraceDraw(call);
                Draw(call);
                break;
            }

            case pm4::SET_CONSTANT:
            {
                const uint32_t offsetType = read();
                const uint32_t base = ConstantBase((offsetType >> 16) & 0xFF);
                if (base == 0xFFFFFFFF)
                    break;
                uint32_t index = base + (offsetType & 0x7FF);
                while (consumed < count)
                    WriteRegister(index++, read());
                break;
            }
            case pm4::SET_CONSTANT2:
            case pm4::SET_SHADER_CONSTANTS:
            {
                uint32_t index = read() & 0xFFFF;
                while (consumed < count)
                    WriteRegister(index++, read());
                break;
            }
            case pm4::LOAD_ALU_CONSTANT:
            case pm4::LOAD_CONSTANT_CONTEXT:
            {
                const uint32_t address = read() & 0x3FFFFFFF;
                const uint32_t offsetType = read();
                const uint32_t size = read() & 0xFFF;
                const uint32_t base = ConstantBase((offsetType >> 16) & 0xFF);
                if (base == 0xFFFFFFFF)
                    break;
                const uint32_t index = base + (offsetType & 0x7FF);
                const uint32_t guest = PhysToGuest(address);
                for (uint32_t i = 0; i < size; i++)
                    WriteRegister(index + i, LoadBE32(guest + i * 4));
                break;
            }

            case pm4::IM_LOAD:
            {
                const uint32_t addressType = read(), startSize = read();
                const uint32_t size = startSize & 0xFFFF;
                const uint32_t guest = PhysToGuest(addressType & ~3u);
                std::vector<uint32_t> code(size);
                for (uint32_t i = 0; i < size; i++)
                    code[i] = LoadBE32(guest + i * 4);
                LoadShaderMicrocode(addressType & 3, code.data(), size);
                break;
            }
            case pm4::IM_LOAD_IMMEDIATE:
            {
                const uint32_t type = read() & 3;
                const uint32_t size = std::min(read() & 0xFFFF, count - consumed);
                std::vector<uint32_t> code(size);
                for (uint32_t i = 0; i < size; i++)
                    code[i] = read();
                LoadShaderMicrocode(type, code.data(), size);
                break;
            }

            case pm4::SET_BIN_MASK_LO: g_binMask = (g_binMask & ~0xFFFFFFFFull) | read(); break;
            case pm4::SET_BIN_MASK_HI: g_binMask = (g_binMask & 0xFFFFFFFFull) | (uint64_t(read()) << 32); break;
            case pm4::SET_BIN_SELECT_LO: g_binSelect = (g_binSelect & ~0xFFFFFFFFull) | read(); break;
            case pm4::SET_BIN_SELECT_HI: g_binSelect = (g_binSelect & 0xFFFFFFFFull) | (uint64_t(read()) << 32); break;
            case pm4::SET_BIN_MASK: { const uint64_t hi = read(); g_binMask = (hi << 32) | read(); break; }
            case pm4::SET_BIN_SELECT: { const uint64_t hi = read(); g_binSelect = (hi << 32) | read(); break; }

            case pm4::XE_SWAP:
            {
                const uint32_t signature = read(), frontBuffer = read(), width = read(), height = read();
                if (signature != pm4::kSwapSignature)
                    break;
                if (LogEnabled())
                    Log("gpu: swap %llu: front buffer 0x%08X, %ux%u", (unsigned long long)g_stats.swaps.load() + 1,
                        frontBuffer, width, height);
                Swap(frontBuffer, width, height, g_options.present);
                g_swapCounter++;
                g_stats.swaps++;
                break;
            }

            default:
                LogOnce("op" + std::to_string(opcode), "gpu: unhandled PM4 type-3 opcode 0x%02X (skipped)", opcode);
                break;
            }
            if (consumed < count)
                r.Skip(count - consumed);
        }

        PacketResult ExecutePacket(Reader& r, int depth)
        {
            const uint32_t header = r.Read();
            g_stats.packets++;
            switch (header >> 30)
            {
            case 0:
            {
                const uint32_t count = ((header >> 16) & 0x3FFF) + 1;
                if (r.Available() < count)
                    return PacketResult::kIncomplete;
                const uint32_t base = header & 0x7FFF;
                const bool oneRegister = (header >> 15) & 1;
                for (uint32_t i = 0; i < count; i++)
                    WriteRegister(base + (oneRegister ? 0 : i), r.Read());
                return PacketResult::kOk;
            }
            case 1:
            {
                if (r.Available() < 2)
                    return PacketResult::kIncomplete;
                const uint32_t a = r.Read(), b = r.Read();
                WriteRegister(header & 0x7FF, a);
                WriteRegister((header >> 11) & 0x7FF, b);
                return PacketResult::kOk;
            }
            case 2:
                return PacketResult::kOk;
            default:
            {
                const uint32_t count = ((header >> 16) & 0x3FFF) + 1;
                if (r.Available() < count)
                    return PacketResult::kIncomplete;
                const uint32_t opcode = (header >> 8) & 0x7F;
                if ((header & 1) && (g_binSelect & g_binMask) == 0)
                {
                    r.Skip(count); // predicated off for this bin
                    return PacketResult::kOk;
                }
                ExecuteType3(r, opcode, count, depth);
                return PacketResult::kOk;
            }
            }
        }

        void PublishReadPointer()
        {
            g_regs[reg::CP_RB_RPTR] = g_rptr;
            StoreBE32(kMmioBase + reg::CP_RB_RPTR * 4, g_rptr);
            if (g_writeback)
                StoreBE32(g_writeback, g_rptr);
        }

        void CommandProcessorMain()
        {
            uint32_t idle = 0;
            while (g_running)
            {
                if (!g_ringReady)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    continue;
                }
                std::unique_lock lock(g_ringMutex);
                const uint32_t wptr = MmioRead(reg::CP_RB_WPTR) % g_ringDwords;
                bool waiting = wptr == g_rptr;
                if (!waiting)
                {
                    Reader r;
                    r.base = g_ringBase;
                    r.size = g_ringDwords;
                    r.pos = g_rptr;
                    r.end = wptr;
                    while (r.Available() > 0)
                    {
                        const uint32_t start = r.pos;
                        if (ExecutePacket(r, 0) == PacketResult::kIncomplete)
                        {
                            r.pos = start; // the CPU has not written the rest yet
                            waiting = true;
                            break;
                        }
                        g_rptr = r.pos;
                        PublishReadPointer();
                    }
                }
                lock.unlock();

                if (!waiting)
                {
                    idle = 0;
                    continue;
                }
                ++idle;
                if (idle < 256)
                    std::this_thread::yield();
                else
                    std::this_thread::sleep_for(std::chrono::microseconds(idle < 4096 ? 50 : 250));
            }
        }

        void VblankMain()
        {
            using clock = std::chrono::steady_clock;
            const auto period = std::chrono::microseconds(16667);
            auto next = clock::now() + period;
            while (g_running)
            {
                std::this_thread::sleep_until(next);
                next += period;
                if (clock::now() > next + period * 4)
                    next = clock::now() + period; // fell far behind (debugger, suspend): don't burst
                g_stats.vblanks++;
                RaiseInterrupt(0, 2);
            }
        }
    }

    // ---- Public ---------------------------------------------------------------------

    void SetImageRange(uint32_t virtualBase, uint32_t size)
    {
        g_imagePhysBegin = virtualBase & 0x1FFFFFFF;
        g_imagePhysEnd = g_imagePhysBegin + size;
    }

    uint32_t PhysToGuest(uint32_t address)
    {
        if (address >= 0x40000000u && address < 0x80000000u)
            return address; // virtual heap or MMIO: already a guest address
        const uint32_t physical = address & 0x1FFFFFFFu;
        if (physical >= g_imagePhysBegin && physical < g_imagePhysEnd)
            return 0x80000000u | physical;
        return 0xA0000000u | physical;
    }

    uint32_t ReadRegister(uint32_t index) { return index < reg::kCount ? MmioRead(index) : 0; }

    void WriteRegister(uint32_t index, uint32_t value)
    {
        if (index >= reg::kCount)
            return;
        if (index == reg::COHER_STATUS_HOST)
            value &= ~0x80000000u; // this GPU is always coherent: the flush completes at once
        g_regs[index] = value;
        StoreBE32(kMmioBase + index * 4, value);

        if (index >= reg::SCRATCH_REG0 && index < reg::SCRATCH_REG0 + 8)
        {
            const uint32_t n = index - reg::SCRATCH_REG0;
            if (g_regs[reg::SCRATCH_UMSK] & (1u << n))
                StoreBE32(PhysToGuest(g_regs[reg::SCRATCH_ADDR] + n * 4), value);
        }
    }

    void ExecuteCommandBuffer(uint32_t guestAddress, uint32_t dwordCount)
    {
        Reader r;
        r.base = guestAddress;
        r.end = dwordCount;
        ExecuteBuffer(r, 0);
    }

    void InitializeRingBuffer(uint32_t address, uint32_t sizeLog2)
    {
        std::lock_guard lock(g_ringMutex);
        g_ringBase = PhysToGuest(address & ~3u);
        g_ringDwords = std::max(1u, (1u << std::min(sizeLog2 + 3, 26u)) / 4);
        g_rptr = 0;
        WriteRegister(reg::CP_RB_BASE, address);
        WriteRegister(reg::CP_RB_CNTL, sizeLog2);
        StoreBE32(kMmioBase + reg::CP_RB_WPTR * 4, 0);
        g_regs[reg::CP_RB_WPTR] = 0;
        PublishReadPointer();
        g_ringReady = true;
        Log("gpu: ring buffer at 0x%08X, %u dwords", g_ringBase, g_ringDwords);
    }

    void EnableReadPointerWriteBack(uint32_t address, uint32_t blockLog2)
    {
        std::lock_guard lock(g_ringMutex);
        g_writeback = address ? PhysToGuest(address & ~3u) : 0;
        WriteRegister(reg::CP_RB_RPTR_ADDR, address);
        PublishReadPointer();
        if (LogEnabled())
            Log("gpu: read pointer write-back at 0x%08X (block 2^%u)", g_writeback, blockLog2);
    }

    void Init(const Options& options)
    {
        g_options = options;
        std::memset(g_regs, 0, sizeof(g_regs));
        std::memset(g_base + kMmioBase, 0, reg::kCount * 4);
        // Values the CPU reads from the display controller and EDRAM.
        WriteRegister(reg::RB_EDRAM_TIMING, 0x08100748);
        WriteRegister(reg::RB_BC_CONTROL, 0x0000200E);
        WriteRegister(reg::D1MODE_V_COUNTER, 0x000002D0);
        WriteRegister(reg::D1MODE_INTERRUPT_STATUS, 1);
        WriteRegister(reg::D1MODE_VIEWPORT_SIZE, 0x050002D0); // 1280x720
        g_binMask = g_binSelect = ~0ull;

        const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
        const unsigned threads = options.workerThreads ? options.workerThreads : std::max(1u, cores - 1);
        g_pool.Start(threads - 1); // the command processor thread works too
        ResetPipeline();

        g_running = true;
        g_cpThread = std::thread(CommandProcessorMain);
        if (options.vblank)
            g_vblankThread = std::thread(VblankMain);
        Log("gpu: software Xenos GPU, %u raster thread%s", threads, threads == 1 ? "" : "s");
    }

    void Shutdown()
    {
        if (!g_running.exchange(false))
            return;
        if (g_cpThread.joinable())
            g_cpThread.join();
        if (g_vblankThread.joinable())
            g_vblankThread.join();
        g_pool.Stop();
        g_ringReady = false;
    }

    Stats GetStats()
    {
        Stats s;
        s.packets = g_stats.packets;
        s.draws = g_stats.draws;
        s.primitives = g_stats.primitives;
        s.pixels = g_stats.pixels;
        s.resolves = g_stats.resolves;
        s.swaps = g_stats.swaps;
        s.vblanks = g_stats.vblanks;
        return s;
    }

    WorkerPool& Workers() { return g_pool; }

    // ---- Worker pool -------------------------------------------------------------------

    void WorkerPool::Start(unsigned threads)
    {
        Stop();
        m_stop = false;
        for (unsigned i = 0; i < threads; i++)
            m_threads.emplace_back([this] { WorkerMain(); });
    }

    void WorkerPool::Stop()
    {
        {
            std::lock_guard lock(m_mutex);
            m_stop = true;
        }
        m_wake.notify_all();
        for (auto& t : m_threads)
            t.join();
        m_threads.clear();
    }

    void WorkerPool::RunItems()
    {
        for (;;)
        {
            const uint32_t i = m_next.fetch_add(1);
            if (i >= m_count)
                return;
            (*m_fn)(i);
            if (m_finished.fetch_add(1) + 1 == m_count)
            {
                std::lock_guard lock(m_mutex);
                m_done.notify_all();
            }
        }
    }

    void WorkerPool::WorkerMain()
    {
        uint64_t seen = 0;
        for (;;)
        {
            {
                std::unique_lock lock(m_mutex);
                m_wake.wait(lock, [&] { return m_stop || (m_fn != nullptr && m_generation != seen); });
                if (m_stop)
                    return;
                seen = m_generation;
                ++m_busy;
            }
            RunItems();
            {
                std::lock_guard lock(m_mutex);
                --m_busy;
            }
            m_done.notify_all();
        }
    }

    void WorkerPool::ParallelFor(uint32_t count, const std::function<void(uint32_t)>& fn)
    {
        if (count == 0)
            return;
        if (m_threads.empty() || count == 1)
        {
            for (uint32_t i = 0; i < count; i++)
                fn(i);
            return;
        }
        {
            std::lock_guard lock(m_mutex);
            m_fn = &fn;
            m_count = count;
            m_next = 0;
            m_finished = 0;
            ++m_generation;
        }
        m_wake.notify_all();
        RunItems();
        std::unique_lock lock(m_mutex);
        m_done.wait(lock, [&] { return m_finished.load() >= m_count && m_busy == 0; });
        m_fn = nullptr;
    }
}
