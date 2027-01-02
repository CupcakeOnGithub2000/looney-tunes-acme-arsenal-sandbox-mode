// Software GPU tests: tiling, number formats, PM4 packets, the ring buffer,
// shader ALU / control flow / fetch, draws with depth, blending and
// texturing, EDRAM resolves and presentation. Needs no game files.
//   cmake --build build --target acme_gpu_test && ./build/acme_gpu_test
#include "runtime/gpu/formats.h"
#include "runtime/gpu/gpu.h"
#include "runtime/gpu/gpu_internal.h"
#include "runtime/gpu/registers.h"
#include "runtime/gpu/shader.h"
#include "runtime/gpu/texture.h"
#include "runtime/platform.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdlib>
#include <functional>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace acme
{
    uint8_t* g_base = nullptr;
    void Log(const char* fmt, ...)
    {
        if (!std::getenv("ACME_GPU_TEST_LOG"))
            return;
        va_list args;
        va_start(args, fmt);
        std::vfprintf(stderr, fmt, args);
        va_end(args);
        std::fputc('\n', stderr);
    }
}

using namespace acme;
using namespace acme::gpu;

namespace
{
    int g_failures = 0, g_checks = 0;

#define CHECK(cond) \
    do { ++g_checks; if (!(cond)) { ++g_failures; std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_NEAR(a, b, eps) \
    do { ++g_checks; const double va_ = (a), vb_ = (b); if (!(std::fabs(va_ - vb_) <= (eps))) { ++g_failures; \
        std::printf("  FAIL %s:%d: %s = %g, expected %g\n", __FILE__, __LINE__, #a, va_, vb_); } } while (0)

    // ---- Guest memory helpers (the CPU side is big-endian) --------------------------
    void W32(uint32_t a, uint32_t v) { v = __builtin_bswap32(v); std::memcpy(g_base + a, &v, 4); }
    uint32_t R32(uint32_t a) { uint32_t v; std::memcpy(&v, g_base + a, 4); return __builtin_bswap32(v); }
    void W16(uint32_t a, uint16_t v) { g_base[a] = uint8_t(v >> 8); g_base[a + 1] = uint8_t(v); }
    void WF(uint32_t a, float f) { uint32_t v; std::memcpy(&v, &f, 4); W32(a, v); }
    uint32_t FBits(float f) { uint32_t v; std::memcpy(&v, &f, 4); return v; }

    // Guest addresses in the physical heap, and the physical addresses the GPU is given.
    constexpr uint32_t kPhysBase = 0xA0000000;
    uint32_t Phys(uint32_t guest) { return guest & 0x1FFFFFFF; }

    // A command buffer being written at a guest address.
    struct Commands
    {
        uint32_t base, pos = 0;
        explicit Commands(uint32_t b) : base(b) {}
        Commands& operator<<(uint32_t v) { W32(base + 4 * pos++, v); return *this; }
        void Run() { ExecuteCommandBuffer(base, pos); pos = 0; }
    };

    // ---- Microcode assembler ------------------------------------------------------------
    namespace as
    {
        struct Src { uint8_t reg; bool temp; uint8_t swz; bool neg; };
        uint8_t Comp(char c) { return c == 'x' ? 0 : c == 'y' ? 1 : c == 'z' ? 2 : 3; }
        uint8_t Swz(const char* s)
        {
            uint8_t v = 0;
            for (int j = 0; j < 4; j++)
                v |= uint8_t(((Comp(s[j]) - j) & 3) << (2 * j));
            return v;
        }
        Src R(uint8_t r, const char* s = "xyzw", bool neg = false) { return { r, true, Swz(s), neg }; }
        Src C(uint8_t c, const char* s = "xyzw", bool neg = false) { return { c, false, Swz(s), neg }; }

        struct Instr { std::array<uint32_t, 3> w{}; bool fetch = false; };

        struct AluOpts
        {
            uint32_t sop = 50, sdst = 0, smask = 0;
            bool exportData = false;
            int pred = -1; // -1 not predicated, else the condition
            bool vclamp = false;
            bool vdstRel = false, const0Rel = false, addressAbsolute = false;
        };

        Instr Alu(uint32_t vop, uint32_t vdst, uint32_t vmask, Src s1, Src s2, Src s3, AluOpts o = {})
        {
            Instr i;
            i.w[0] = vdst | (uint32_t(o.vdstRel) << 6) | (o.sdst << 8) | (uint32_t(o.exportData) << 15) | (vmask << 16) |
                     (o.smask << 20) | (uint32_t(o.vclamp) << 24) | (o.sop << 26);
            i.w[1] = s3.swz | (uint32_t(s2.swz) << 8) | (uint32_t(s1.swz) << 16) | (uint32_t(s3.neg) << 24) |
                     (uint32_t(s2.neg) << 25) | (uint32_t(s1.neg) << 26) | (uint32_t(o.pred == 1) << 27) |
                     (uint32_t(o.pred >= 0) << 28) | (uint32_t(o.addressAbsolute) << 29) | (uint32_t(o.const0Rel) << 31);
            i.w[2] = s3.reg | (uint32_t(s2.reg) << 8) | (uint32_t(s1.reg) << 16) | (vop << 24) | (uint32_t(s3.temp) << 29) |
                     (uint32_t(s2.temp) << 30) | (uint32_t(s1.temp) << 31);
            return i;
        }
        // Scalar-only: the vector half writes nothing.
        Instr Scalar(uint32_t sop, uint32_t sdst, uint32_t smask, Src s3, AluOpts o = {})
        {
            o.sop = sop;
            o.sdst = sdst;
            o.smask = smask;
            return Alu(0, 0, 0, R(0), R(0), s3, o);
        }
        // Export `src` to export register `index` (vs: 62 position, 0-15 interpolators; ps: 0 colour).
        Instr Export(uint32_t index, Src src, uint32_t mask = 0xF)
        {
            AluOpts o;
            o.exportData = true;
            return Alu(2 /* max */, index, mask, src, src, R(0), o);
        }

        uint32_t DstSwz(const char* s)
        {
            uint32_t v = 0;
            for (int i = 0; i < 4; i++)
            {
                const char c = s[i];
                const uint32_t code = c == 'x' ? 0 : c == 'y' ? 1 : c == 'z' ? 2 : c == 'w' ? 3 : c == '0' ? 4 : c == '1' ? 5 : 7;
                v |= code << (3 * i);
            }
            return v;
        }

        Instr VFetch(uint32_t dst, uint32_t src, uint32_t srcComp, uint32_t slot, uint32_t format, uint32_t stride,
                     int32_t offset, const char* dstSwz = "xyzw", bool isSigned = false, bool integer = false, bool mini = false)
        {
            Instr i;
            i.fetch = true;
            i.w[0] = 0 | (src << 5) | (dst << 12) | (1u << 19) | ((slot / 3) << 20) | ((slot % 3) << 25) | (srcComp << 30);
            i.w[1] = DstSwz(dstSwz) | (uint32_t(isSigned) << 12) | (uint32_t(integer) << 13) | (format << 16) | (uint32_t(mini) << 30);
            i.w[2] = stride | ((uint32_t(offset) & 0x7FFFFF) << 8);
            return i;
        }

        Instr TFetch(uint32_t dst, uint32_t src, uint32_t texture, const char* srcSwz = "xyz", const char* dstSwz = "xyzw")
        {
            Instr i;
            i.fetch = true;
            uint32_t s = 0;
            for (int k = 0; k < 3; k++)
                s |= uint32_t(Comp(srcSwz[k])) << (2 * k);
            i.w[0] = 1 | (src << 5) | (dst << 12) | (texture << 20) | (s << 26);
            i.w[1] = DstSwz(dstSwz) | (3u << 12) | (3u << 14);
            i.w[2] = 1u << 14; // 2D
            return i;
        }

        // Control flow (48-bit words).
        uint64_t Exec(uint32_t address, const std::vector<Instr>& ins, uint32_t first, uint32_t count, uint32_t opcode = 1,
                      uint32_t boolAddress = 0, bool condition = false)
        {
            uint32_t seq = 0;
            for (uint32_t k = 0; k < count; k++)
                if (ins[first + k].fetch)
                    seq |= 1u << (2 * k);
            return (address + first) | (count << 12) | (uint64_t(seq) << 16) | (uint64_t(boolAddress) << 34) |
                   (uint64_t(condition) << 42) | (uint64_t(opcode) << 44);
        }
        uint64_t LoopStart(uint32_t skip, uint32_t id) { return skip | (id << 16) | (uint64_t(7) << 44); }
        uint64_t LoopEnd(uint32_t body, uint32_t id, bool predBreak = false, bool condition = false)
        {
            return body | (id << 16) | (uint32_t(predBreak) << 21) | (uint64_t(condition) << 42) | (uint64_t(8) << 44);
        }
        uint64_t Jump(uint32_t target, bool unconditional, uint32_t boolAddress = 0, bool condition = false)
        {
            return target | (uint32_t(unconditional) << 13) | (uint64_t(boolAddress) << 34) | (uint64_t(condition) << 42) |
                   (uint64_t(11) << 44);
        }
        uint64_t Call(uint32_t target) { return target | (1u << 13) | (uint64_t(9) << 44); }
        uint64_t Return() { return uint64_t(10) << 44; }

        // Instructions start after ceil(cf / 2) slots.
        uint32_t CodeBase(size_t cfCount) { return uint32_t((cfCount + 1) / 2); }

        std::vector<uint32_t> Build(std::vector<uint64_t> cf, const std::vector<Instr>& ins)
        {
            if (cf.size() & 1)
                cf.push_back(0);
            std::vector<uint32_t> out;
            for (size_t i = 0; i < cf.size(); i += 2)
            {
                const uint64_t a = cf[i], b = cf[i + 1];
                out.push_back(uint32_t(a));
                out.push_back(uint32_t((a >> 32) & 0xFFFF) | uint32_t((b & 0xFFFF) << 16));
                out.push_back(uint32_t(b >> 16));
            }
            for (const Instr& i : ins)
                out.insert(out.end(), i.w.begin(), i.w.end());
            return out;
        }

        // The common case: one exec_end running every instruction.
        std::vector<uint32_t> Simple(const std::vector<Instr>& ins)
        {
            return Build({ Exec(CodeBase(1), ins, 0, uint32_t(ins.size()), 2) }, ins);
        }
    }

    // ---- Shader interpreter harness -----------------------------------------------------
    struct Env
    {
        float constants[256][4] = {};
        uint32_t bools[8] = {}, loops[32] = {}, fetch[192] = {};
        TextureInfo textures[32];
        ShaderEnv Get() { return { constants, bools, loops, fetch, textures }; }
    };

    ShaderState RunProgram(const std::vector<uint32_t>& code, Env& env, ShaderType type = ShaderType::kVertex)
    {
        auto shader = DecodeShader(type, code.data(), uint32_t(code.size()));
        static ShaderState st;
        ResetState(*shader, st);
        RunShader(*shader, env.Get(), st);
        return st;
    }

    // ---- Tests ---------------------------------------------------------------------------

    void TestFormats()
    {
        std::printf("formats\n");
        for (float f : { 0.0f, 1.0f, -2.5f, 65504.0f, 0.000061035156f, 0.5f, -0.0009765625f })
            CHECK(HalfToFloat(FloatToHalf(f)) == f);
        CHECK(FloatToHalf(1.0f) == 0x3C00);
        CHECK(std::isinf(HalfToFloat(0x7C00)));
        CHECK_NEAR(HalfToFloat(FloatToHalf(3.14159f)), 3.140625, 1e-6);
        CHECK(FloatToHalf(5.9604645e-8f) == 0x0001); // smallest denormal
        for (float f : { 0.0f, 1.0f, 0.5f, 0.25f, 0.75f, 1.5f })
        {
            CHECK_NEAR(Float20e4ToFloat(FloatTo20e4(f)), f, 1e-6);
            CHECK_NEAR(Float7e3ToFloat(FloatTo7e3(f)), f, f * 0.02 + 1e-6);
        }
        CHECK(PackUnorm(1.0f, 8) == 255 && PackUnorm(0.0f, 8) == 0 && PackUnorm(0.5f, 8) == 128);
        CHECK_NEAR(UnpackSnorm(0x81, 8), -1.0, 1e-6);
        CHECK_NEAR(UnpackSnorm(0x7F, 8), 1.0, 1e-6);
        CHECK(SignExtend(0x3F, 6) == -1 && SignExtend(0x1F, 6) == 31);
    }

    void TestTiling()
    {
        std::printf("tiling\n");
        for (uint32_t bpp : { 1u, 2u, 4u, 8u, 16u })
        {
            for (auto [w, h] : { std::pair{ 32u, 32u }, std::pair{ 64u, 64u }, std::pair{ 128u, 32u }, std::pair{ 96u, 64u } })
            {
                std::set<uint32_t> seen;
                bool inRange = true;
                for (uint32_t y = 0; y < h; y++)
                    for (uint32_t x = 0; x < w; x++)
                    {
                        const uint32_t o = TiledOffset2D(x, y, w, bpp);
                        inRange &= o < w * h;
                        seen.insert(o);
                    }
                // 1- and 2-byte texels: the XDK formula spreads a 32x32 tile over more than w*h bytes.
                CHECK(inRange || bpp < 4);
                CHECK(seen.size() == size_t(w) * h);
            }
        }
        CHECK(TiledOffset2D(0, 0, 64, 4) == 0);
    }

    void TestTextures()
    {
        std::printf("textures\n");
        // 8x8 tiled 8_8_8_8 texture with a known pattern.
        const uint32_t tex = kPhysBase + 0x200000;
        for (uint32_t y = 0; y < 8; y++)
            for (uint32_t x = 0; x < 8; x++)
                W32(tex + TiledOffset2D(x, y, 32, 4) * 4, (x * 30) | ((y * 30) << 8) | (0x40u << 16) | (0xFFu << 24));
        uint32_t f[6] = {};
        f[0] = 2 | (2u << 10) | (2u << 13) | (1u << 22) | (1u << 31);
        f[1] = 6 | (kEndian8in32 << 6) | Phys(tex);
        f[2] = 7 | (7u << 13);
        f[3] = (0 | (1 << 3) | (2 << 6) | (3 << 9)) << 1;
        f[5] = 1u << 9;
        TextureInfo t;
        CHECK(ParseTextureFetch(f, t));
        CHECK(t.width == 8 && t.height == 8 && t.tiled && t.format == 6);
        float c[4];
        LoadTexel(t, 5, 3, 0, c);
        CHECK_NEAR(c[0], 150 / 255.0, 1e-6);
        CHECK_NEAR(c[1], 90 / 255.0, 1e-6);
        CHECK_NEAR(c[2], 0x40 / 255.0, 1e-6);
        CHECK_NEAR(c[3], 1.0, 1e-6);

        // Point sample the centre of texel (5, 3); swizzle the fetch to zyxw.
        f[3] = (2 | (1 << 3) | (0 << 6) | (3 << 9)) << 1;
        ParseTextureFetch(f, t);
        const float uv[3] = { 5.5f / 8, 3.5f / 8, 0 };
        SampleOptions o;
        SampleTexture(t, uv, o, c);
        CHECK_NEAR(c[0], 0x40 / 255.0, 1e-6);
        CHECK_NEAR(c[2], 150 / 255.0, 1e-6);
        // Bilinear half way between texels 5 and 6 in x.
        o.linear = true;
        const float uv2[3] = { 6.0f / 8, 3.5f / 8, 0 };
        SampleTexture(t, uv2, o, c);
        CHECK_NEAR(c[2], 165 / 255.0, 1e-5);
        // Repeat addressing wraps.
        f[0] = 2 | (0u << 10) | (0u << 13) | (1u << 22) | (1u << 31);
        f[3] = (0 | (1 << 3) | (2 << 6) | (3 << 9)) << 1;
        ParseTextureFetch(f, t);
        o.linear = false;
        const float uv3[3] = { 1.0f + 5.5f / 8, -1.0f + 3.5f / 8, 0 };
        SampleTexture(t, uv3, o, c);
        CHECK_NEAR(c[0], 150 / 255.0, 1e-6);
        CHECK_NEAR(c[1], 90 / 255.0, 1e-6);

        // DXT1: red / blue endpoints; big-endian 16-bit words as the console stores them.
        const uint32_t dxt = kPhysBase + 0x210000;
        const uint32_t indices = (1u << 2) | (2u << 4) | (3u << 6); // row 0: 0 1 2 3
        W16(dxt + 0, 0xF800);
        W16(dxt + 2, 0x001F);
        W16(dxt + 4, uint16_t(indices));
        W16(dxt + 6, uint16_t(indices >> 16));
        uint32_t fd[6] = {};
        fd[0] = 2 | (1u << 22);
        fd[1] = 18 | (kEndian8in16 << 6) | Phys(dxt);
        fd[2] = 3 | (3u << 13);
        fd[3] = (0 | (1 << 3) | (2 << 6) | (3 << 9)) << 1;
        fd[5] = 1u << 9;
        CHECK(ParseTextureFetch(fd, t));
        CHECK(t.blockW == 4 && t.bytesPerBlock == 8);
        LoadTexel(t, 0, 0, 0, c);
        CHECK_NEAR(c[0], 1.0, 1e-6); CHECK_NEAR(c[2], 0.0, 1e-6);
        LoadTexel(t, 1, 0, 0, c);
        CHECK_NEAR(c[0], 0.0, 1e-6); CHECK_NEAR(c[2], 1.0, 1e-6);
        LoadTexel(t, 2, 0, 0, c);
        CHECK_NEAR(c[0], 170 / 255.0, 1e-6); CHECK_NEAR(c[2], 85 / 255.0, 1e-6);
        LoadTexel(t, 0, 1, 0, c);
        CHECK_NEAR(c[0], 1.0, 1e-6);
        CHECK_NEAR(c[3], 1.0, 1e-6);

        // Encode / decode round trip of resolve formats.
        uint8_t bytes[16];
        const float v[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
        CHECK(EncodeTexel(6, v, bytes));
        CHECK(bytes[0] == 64 && bytes[1] == 128 && bytes[2] == 191 && bytes[3] == 255);
        CHECK(EncodeTexel(32, v, bytes));
        uint16_t h;
        std::memcpy(&h, bytes + 2, 2);
        CHECK(HalfToFloat(h) == 0.5f);
    }

    void TestAlu()
    {
        std::printf("shader ALU\n");
        using namespace as;
        Env env;
        auto set = [&](int i, float x, float y, float z, float w) { env.constants[i][0] = x; env.constants[i][1] = y; env.constants[i][2] = z; env.constants[i][3] = w; };
        set(0, 1, 2, 3, 4);
        set(1, 0.5f, -1, 2, 0);
        set(2, 10, 20, 30, 40);
        set(3, 0.25f, 0.25f, 0.25f, 0.25f);

        struct VecCase { uint32_t op; std::array<float, 4> expect; };
        const VecCase cases[] = {
            { 0, { 1.5f, 1, 5, 4 } },           // add
            { 1, { 0.5f, -2, 6, 0 } },          // mul
            { 2, { 1, 2, 3, 4 } },              // max
            { 3, { 0.5f, -1, 2, 0 } },          // min
            { 5, { 1, 1, 1, 1 } },              // sgt
            { 11, { 10.5f, 18, 36, 40 } },      // mad
            { 15, { 0.5f - 2 + 6 + 0, 4.5f, 4.5f, 4.5f } }, // dp4
            { 16, { 4.5f, 4.5f, 4.5f, 4.5f } }, // dp3
            { 17, { 0.5f - 2 + 10, 8.5f, 8.5f, 8.5f } },    // dp2add
            { 19, { 4, 4, 4, 4 } },             // max4 (src1)
        };
        for (const VecCase& k : cases)
        {
            std::vector<Instr> ins = {
                Alu(2, 1, 0xF, C(0), C(0), R(0)),
                Alu(2, 2, 0xF, C(1), C(1), R(0)),
                Alu(2, 3, 0xF, C(2), C(2), R(0)),
                Alu(k.op, 4, 0xF, R(1), R(2), R(3)),
            };
            const ShaderState st = RunProgram(Simple(ins), env);
            bool ok = true;
            for (int i = 0; i < 4; i++)
                ok &= std::fabs(st.r[4][i] - k.expect[i]) < 1e-5f;
            if (!ok)
                std::printf("    vector op %u -> %g %g %g %g\n", k.op, st.r[4][0], st.r[4][1], st.r[4][2], st.r[4][3]);
            CHECK(ok);
        }

        // Swizzle, negate, write mask and clamp.
        {
            AluOpts o;
            o.vclamp = true;
            std::vector<Instr> ins = {
                Alu(2, 1, 0xF, C(0, "wzyx"), C(0, "wzyx"), R(0)),
                Alu(0, 2, 0x5, R(1, "xxxx", true), C(3), R(0)),
                Alu(0, 3, 0xF, C(0), C(3), R(0), o),
            };
            const ShaderState st = RunProgram(Simple(ins), env);
            CHECK(st.r[1][0] == 4 && st.r[1][3] == 1);
            CHECK(st.r[2][0] == -3.75f && st.r[2][1] == 0 && st.r[2][2] == -3.75f);
            CHECK(st.r[3][0] == 1.0f && st.r[3][3] == 1.0f);
        }

        // Scalar ops read src3.w (a) and src3.x (b) through the swizzle.
        struct ScalarCase { uint32_t op; std::array<float, 4> src; float expect; };
        const ScalarCase scalars[] = {
            { 0, { 2, 0, 0, 3 }, 5 },           // adds: w + x
            { 2, { 2, 0, 0, 3 }, 6 },           // muls
            { 5, { 2, 0, 0, 3 }, 3 },           // maxs
            { 13, { 0, 0, 0, -1.5f }, -2 },     // floors
            { 14, { 0, 0, 0, 3 }, 8 },          // exp
            { 16, { 0, 0, 0, 8 }, 3 },          // log
            { 19, { 0, 0, 0, 4 }, 0.25f },      // rcp
            { 22, { 0, 0, 0, 16 }, 0.25f },     // rsq
            { 25, { 1, 0, 0, 3 }, 2 },          // subs: w - x
            { 40, { 0, 0, 0, 9 }, 3 },          // sqrt
            { 48, { 0, 0, 0, 0 }, 0 },          // sin
            { 49, { 0, 0, 0, 0 }, 1 },          // cos
        };
        for (const ScalarCase& k : scalars)
        {
            set(10, k.src[0], k.src[1], k.src[2], k.src[3]);
            std::vector<Instr> ins = {
                Alu(2, 3, 0xF, C(10), C(10), R(0)),
                Scalar(k.op, 5, 0xF, R(3)),
            };
            const ShaderState st = RunProgram(Simple(ins), env);
            if (std::fabs(st.r[5][0] - k.expect) > 1e-5f)
                std::printf("    scalar op %u -> %g, expected %g\n", k.op, st.r[5][0], k.expect);
            CHECK(std::fabs(st.r[5][0] - k.expect) <= 1e-5f && st.r[5][3] == st.r[5][0]);
        }

        // mulsc: constant (component a) * temp (register from src3 fields, component b).
        {
            set(11, 0, 0, 0, 7);
            std::vector<Instr> ins = { Alu(2, 2, 0xF, C(0), C(0), R(0)) };
            // temp register = (op & 1) | (src3_sel << 1) | (swizzle & 0x3C): r2 needs op 42, src3_sel 1
            // src3_reg = constant c11 (component a = .w); src3_sel = 1 selects r2, component b = .x.
            ins.push_back(Scalar(42, 6, 0x1, R(11, "xyzw")));
            const ShaderState st = RunProgram(Simple(ins), env);
            CHECK(st.r[6][0] == 7.0f); // c11.w (7) * r2.x (1)
        }

        // Predicates: setp_gt on 2 > 0, then predicated writes.
        {
            AluOpts yes, no;
            yes.pred = 1;
            no.pred = 0;
            set(12, 2, 0, 0, 2);
            std::vector<Instr> ins = {
                Alu(2, 3, 0xF, C(12), C(12), R(0)),
                Scalar(29, 4, 0x1, R(3)),
                Alu(2, 5, 0xF, C(0), C(0), R(0), yes),
                Alu(2, 6, 0xF, C(0), C(0), R(0), no),
            };
            const ShaderState st = RunProgram(Simple(ins), env);
            CHECK(st.pred);
            CHECK(st.r[4][0] == 0.0f);
            CHECK(st.r[5][0] == 1.0f);
            CHECK(st.r[6][0] == 0.0f);
        }

        // Kill.
        {
            std::vector<Instr> ins = { Alu(25, 1, 0xF, C(0), C(3), R(0)) }; // kill_gt: 1 > 0.25
            const ShaderState st = RunProgram(Simple(ins), env, ShaderType::kPixel);
            CHECK(st.killed);
            std::vector<Instr> keep = { Alu(25, 1, 0xF, C(3), C(0), R(0)) };
            CHECK(!RunProgram(Simple(keep), env, ShaderType::kPixel).killed);
        }

        // maxa sets a0; constant addressing relative to a0.
        {
            set(20, 0, 0, 0, 2);
            AluOpts rel;
            rel.const0Rel = true;
            rel.addressAbsolute = true;
            std::vector<Instr> ins = {
                Alu(29, 1, 0xF, C(20), C(20), R(0)),   // a0 = 2
                Alu(2, 2, 0xF, C(0), C(0), R(0), rel), // r2 = c[0 + a0] = c2
            };
            const ShaderState st = RunProgram(Simple(ins), env);
            CHECK(st.a0 == 2);
            CHECK(st.r[2][0] == 10.0f && st.r[2][3] == 40.0f);
        }
    }

    void TestControlFlow()
    {
        std::printf("shader control flow\n");
        using namespace as;
        Env env;
        for (int i = 0; i < 4; i++)
        {
            env.constants[i][0] = float(1 << i);
            env.constants[i][1] = env.constants[i][2] = env.constants[i][3] = 1;
        }
        env.loops[0] = 3 | (0u << 8) | (1u << 16); // 3 iterations, aL = 0, 1, 2

        // loop { r0 += c[aL] }  ->  1 + 2 + 4 = 7
        {
            AluOpts rel;
            rel.const0Rel = true;
            std::vector<Instr> ins = {
                Alu(0, 0, 0xF, R(0), C(0), R(0), rel),
                Alu(2, 1, 0xF, R(0), R(0), R(0)),
            };
            const uint32_t base = CodeBase(4);
            const std::vector<uint64_t> cf = {
                LoopStart(3, 0),
                Exec(base, ins, 0, 1),
                LoopEnd(1, 0),
                Exec(base, ins, 1, 1, 2),
            };
            const ShaderState st = RunProgram(Build(cf, ins), env);
            CHECK(st.r[0][0] == 7.0f);
            CHECK(st.r[1][0] == 7.0f);
            CHECK(st.aL == 0);
        }

        // Zero iterations skip the body.
        {
            env.loops[1] = 0;
            std::vector<Instr> ins = { Alu(0, 0, 0xF, R(0), C(0), R(0)), Alu(2, 1, 0xF, C(1), C(1), R(0)) };
            const uint32_t base = CodeBase(4);
            const std::vector<uint64_t> cf = { LoopStart(3, 1), Exec(base, ins, 0, 1), LoopEnd(1, 1), Exec(base, ins, 1, 1, 2) };
            const ShaderState st = RunProgram(Build(cf, ins), env);
            CHECK(st.r[0][0] == 0.0f);
            CHECK(st.r[1][0] == 2.0f);
        }

        // Bool-conditional exec and jumps, call / return.
        {
            env.bools[0] = 0b10; // b1 = true
            std::vector<Instr> ins = {
                Alu(2, 1, 0xF, C(0), C(0), R(0)), // 0: r1 = 1 (if b0)
                Alu(2, 2, 0xF, C(1), C(1), R(0)), // 1: r2 = 2 (if b1)
                Alu(2, 3, 0xF, C(2), C(2), R(0)), // 2: r3 = 4 (subroutine)
                Alu(2, 4, 0xF, C(3), C(3), R(0)), // 3: r4 = 8 (skipped by a jump)
            };
            const uint32_t base = CodeBase(8);
            const std::vector<uint64_t> cf = {
                Exec(base, ins, 0, 1, 3, 0, true),  // 0 cond_exec b0 == true: not run
                Exec(base, ins, 1, 1, 3, 1, true),  // 1 cond_exec b1 == true: run
                Call(5),                            // 2
                Jump(7, true),                      // 3 skip 4
                Exec(base, ins, 3, 1),              // 4
                Exec(base, ins, 2, 1),              // 5 subroutine
                Return(),                           // 6
                Exec(base, ins, 0, 0, 2),           // 7 end
            };
            const ShaderState st = RunProgram(Build(cf, ins), env);
            CHECK(st.r[1][0] == 0.0f);
            CHECK(st.r[2][0] == 2.0f);
            CHECK(st.r[3][0] == 4.0f);
            CHECK(st.r[4][0] == 0.0f);
        }
    }

    void TestVertexFetch()
    {
        std::printf("vertex fetch\n");
        using namespace as;
        Env env;
        const uint32_t vb = kPhysBase + 0x220000;
        // Vertex 1 of a 4-dword stride: float3, then short2 (norm), then ubyte4.
        WF(vb + 16, 1.5f); WF(vb + 20, -2.0f); WF(vb + 24, 3.0f);
        W16(vb + 28, 0x7FFF); W16(vb + 30, 0x8001);
        env.fetch[0] = Phys(vb) | 3;
        env.fetch[1] = kEndian8in32;
        std::vector<Instr> ins = {
            VFetch(1, 0, 0, 0, 57, 4, 0),
            VFetch(2, 0, 0, 0, 25, 4, 3, "xy01", true, false, true),
            VFetch(3, 0, 0, 0, 6, 4, 3, "xyzw", false, false, true),
        };
        auto shader = DecodeShader(ShaderType::kVertex, Simple(ins).data(), uint32_t(Simple(ins).size()));
        static ShaderState st;
        ResetState(*shader, st);
        st.r[0][0] = 1.0f; // vertex index
        RunShader(*shader, env.Get(), st);
        CHECK(st.r[1][0] == 1.5f && st.r[1][1] == -2.0f && st.r[1][2] == 3.0f && st.r[1][3] == 1.0f);
        CHECK_NEAR(st.r[2][0], 1.0, 1e-6);
        CHECK_NEAR(st.r[2][1], -1.0, 1e-6);
        CHECK(st.r[2][2] == 0.0f && st.r[2][3] == 1.0f);
        // The same dword as ubyte4 (8in32): x is the lowest byte = the last byte in memory.
        CHECK_NEAR(st.r[3][0], 0x01 / 255.0, 1e-6);
        CHECK_NEAR(st.r[3][3], 0x7F / 255.0, 1e-6);
    }

    // ---- Full pipeline ---------------------------------------------------------------------

    void SetupTarget(uint32_t size, uint32_t colorFormat = 0)
    {
        WriteRegister(reg::RB_SURFACE_INFO, size);
        WriteRegister(reg::RB_COLOR_INFO, 0 | (colorFormat << 16));
        WriteRegister(reg::RB_DEPTH_INFO, 64);
        WriteRegister(reg::RB_COLOR_MASK, 0xF);
        WriteRegister(reg::RB_BLENDCONTROL0, 0x00010001);
        WriteRegister(reg::RB_DEPTHCONTROL, 0);
        WriteRegister(reg::RB_COLORCONTROL, 0);
        WriteRegister(reg::RB_MODECONTROL, uint32_t(EdramMode::kColorDepth));
        WriteRegister(reg::PA_SC_WINDOW_OFFSET, 0);
        WriteRegister(reg::PA_SC_WINDOW_SCISSOR_TL, 0x80000000u);
        WriteRegister(reg::PA_SC_WINDOW_SCISSOR_BR, size | (size << 16));
        WriteRegister(reg::PA_SC_SCREEN_SCISSOR_TL, 0);
        WriteRegister(reg::PA_SC_SCREEN_SCISSOR_BR, 0);
        WriteRegister(reg::PA_CL_VTE_CNTL, 0x43F); // viewport scale / offset on, W exported (as D3D sets it)
        const float half = float(size) / 2;
        WriteRegister(reg::PA_CL_VPORT_XSCALE + 0, FBits(half));
        WriteRegister(reg::PA_CL_VPORT_XSCALE + 1, FBits(half));
        WriteRegister(reg::PA_CL_VPORT_XSCALE + 2, FBits(-half));
        WriteRegister(reg::PA_CL_VPORT_XSCALE + 3, FBits(half));
        WriteRegister(reg::PA_CL_VPORT_XSCALE + 4, FBits(1.0f));
        WriteRegister(reg::PA_CL_VPORT_XSCALE + 5, FBits(0.0f));
        WriteRegister(reg::PA_SU_SC_MODE_CNTL, 0);
        WriteRegister(reg::PA_CL_CLIP_CNTL, 0);
        WriteRegister(reg::PA_SU_VTX_CNTL, 1); // pixel centres at +0.5
        WriteRegister(reg::VGT_INDX_OFFSET, 0);
    }

    void LoadShader(Commands& c, uint32_t type, const std::vector<uint32_t>& code)
    {
        c << pm4::Type3(pm4::IM_LOAD_IMMEDIATE, 2 + uint32_t(code.size())) << type << uint32_t(code.size());
        for (uint32_t v : code)
            c << v;
    }

    void SetPsColor(float r, float g, float b, float a)
    {
        const float v[4] = { r, g, b, a };
        for (int i = 0; i < 4; i++)
            WriteRegister(reg::SHADER_CONSTANT_256_X + i, FBits(v[i]));
    }

    // Vertex buffer of rectangle-list vertices: x, y, z, u, v.
    uint32_t WriteRect(uint32_t address, float x0, float y0, float x1, float y1, float z)
    {
        const float v[3][5] = { { x0, y1, z, 0, 0 }, { x1, y1, z, 1, 0 }, { x0, y0, z, 0, 1 } };
        for (int i = 0; i < 3; i++)
            for (int k = 0; k < 5; k++)
                WF(address + (i * 5 + k) * 4, v[i][k]);
        return address;
    }

    void Draw3(Commands& c, uint32_t vertices, PrimitiveType prim = PrimitiveType::kRectangleList)
    {
        WriteRegister(reg::SHADER_CONSTANT_FETCH_00_0, Phys(vertices) | 3);
        WriteRegister(reg::SHADER_CONSTANT_FETCH_00_0 + 1, kEndian8in32);
        c << pm4::Type3(pm4::DRAW_INDX_2, 1) << (uint32_t(prim) | (2u << 6) | (3u << 16));
        c.Run();
    }

    // Resolves the colour target (size x size) to a tiled 8_8_8_8 texture at `dest`.
    void ResolveTo(Commands& c, uint32_t dest, uint32_t size, uint32_t copyControl = 0, uint32_t format = 6,
                   uint32_t endian = kEndian8in32)
    {
        const uint32_t rect = kPhysBase + 0x2F0000;
        WF(rect + 0, 0); WF(rect + 4, 0);
        WF(rect + 8, float(size)); WF(rect + 12, 0);
        WF(rect + 16, float(size)); WF(rect + 20, float(size));
        const uint32_t mode = ReadRegister(reg::RB_MODECONTROL);
        WriteRegister(reg::RB_MODECONTROL, uint32_t(EdramMode::kCopy));
        WriteRegister(reg::RB_COPY_CONTROL, copyControl);
        WriteRegister(reg::RB_COPY_DEST_BASE, Phys(dest));
        WriteRegister(reg::RB_COPY_DEST_PITCH, size | (size << 16));
        WriteRegister(reg::RB_COPY_DEST_INFO, endian | (format << 7));
        WriteRegister(reg::SHADER_CONSTANT_FETCH_00_0, Phys(rect) | 3);
        WriteRegister(reg::SHADER_CONSTANT_FETCH_00_0 + 1, kEndian8in32);
        c << pm4::Type3(pm4::DRAW_INDX_2, 1) << (uint32_t(PrimitiveType::kRectangleList) | (2u << 6) | (3u << 16));
        c.Run();
        WriteRegister(reg::RB_MODECONTROL, mode);
    }

    uint32_t Pixel(uint32_t dest, uint32_t x, uint32_t y, uint32_t pitch)
    {
        uint32_t v;
        std::memcpy(&v, g_base + dest + TiledOffset2D(x, y, pitch, 4) * 4, 4);
        return __builtin_bswap32(v); // undo 8in32: x (red) in the low byte
    }

    uint32_t Rgba(int r, int g, int b, int a) { return uint32_t(r) | (uint32_t(g) << 8) | (uint32_t(b) << 16) | (uint32_t(a) << 24); }

    bool Near(uint32_t got, uint32_t want, int tolerance = 1)
    {
        for (int i = 0; i < 32; i += 8)
            if (std::abs(int((got >> i) & 0xFF) - int((want >> i) & 0xFF)) > tolerance)
                return false;
        return true;
    }

    void TestDraw()
    {
        std::printf("draw, depth, blend, resolve\n");
        using namespace as;
        Commands c(kPhysBase + 0x100000);
        const uint32_t size = 16;
        SetupTarget(size);

        // VS: position from the vertex buffer (stride 5), uv to interpolator 0.
        const std::vector<Instr> vs = {
            VFetch(1, 0, 0, 0, 57, 5, 0),
            VFetch(2, 0, 0, 0, 37, 5, 3, "xy01", false, false, true),
            Export(62, R(1)),
            Export(0, R(2)),
        };
        // PS: flat colour c0.
        const std::vector<Instr> ps = { Export(0, C(0)) };
        LoadShader(c, 0, Simple(vs));
        LoadShader(c, 1, Simple(ps));
        c.Run();

        // Clear colour to blue and depth to 1.0 through a resolve with clears (no copy).
        WriteRegister(reg::RB_COLOR_CLEAR, Rgba(0, 0, 255, 255));
        WriteRegister(reg::RB_DEPTH_CLEAR, 0xFFFFFF00u);
        const uint32_t dest = kPhysBase + 0x300000;
        ResolveTo(c, dest, size, (1u << 8) | (1u << 9) | (3u << 20));

        // Left half, near, red; then everything, far, green: depth keeps red on the left.
        WriteRegister(reg::RB_DEPTHCONTROL, (1u << 1) | (1u << 2) | (1u << 4)); // z enable, write, less
        SetPsColor(1, 0, 0, 1);
        Draw3(c, WriteRect(kPhysBase + 0x280000, -1, -1, 0, 1, 0.25f));
        SetPsColor(0, 1, 0, 1);
        Draw3(c, WriteRect(kPhysBase + 0x280100, -1, -1, 1, 1, 0.75f));
        ResolveTo(c, dest, size);
        CHECK(Pixel(dest, 2, 5, size) == Rgba(255, 0, 0, 255));
        CHECK(Pixel(dest, 12, 5, size) == Rgba(0, 255, 0, 255));
        CHECK(Pixel(dest, 7, 15, size) == Rgba(255, 0, 0, 255));
        CHECK(Pixel(dest, 8, 0, size) == Rgba(0, 255, 0, 255));

        // Half-transparent white over everything: src alpha / inverse src alpha.
        WriteRegister(reg::RB_DEPTHCONTROL, 0);
        WriteRegister(reg::RB_BLENDCONTROL0, 6 | (7u << 8) | (1u << 16));
        SetPsColor(1, 1, 1, 0.5f);
        Draw3(c, WriteRect(kPhysBase + 0x280200, -1, -1, 1, 1, 0.5f));
        WriteRegister(reg::RB_BLENDCONTROL0, 0x00010001);
        ResolveTo(c, dest, size);
        // Alpha blends with one / zero: 0.5.
        CHECK(Near(Pixel(dest, 2, 5, size), Rgba(255, 128, 128, 128)));
        CHECK(Near(Pixel(dest, 12, 5, size), Rgba(128, 255, 128, 128)));

        // A triangle list: one triangle covering the top-left half (inclusive of the diagonal's left side).
        SetPsColor(0, 0, 0, 1);
        const uint32_t tri = kPhysBase + 0x280300;
        const float v[3][5] = { { -1, 1, 0, 0, 0 }, { 1, 1, 0, 0, 0 }, { -1, -1, 0, 0, 0 } };
        for (int i = 0; i < 3; i++)
            for (int k = 0; k < 5; k++)
                WF(tri + (i * 5 + k) * 4, v[i][k]);
        Draw3(c, tri, PrimitiveType::kTriangleList);
        ResolveTo(c, dest, size);
        CHECK(Pixel(dest, 0, 0, size) == Rgba(0, 0, 0, 255));
        CHECK(Pixel(dest, 14, 0, size) == Rgba(0, 0, 0, 255));
        CHECK(Near(Pixel(dest, 15, 15, size), Rgba(128, 255, 128, 128)));
        // Pixel centres on the diagonal lie on a bottom-right edge and are left out: 15 + 14 + ... + 0.
        int black = 0;
        for (uint32_t y = 0; y < size; y++)
            for (uint32_t x = 0; x < size; x++)
                black += Pixel(dest, x, y, size) == Rgba(0, 0, 0, 255);
        CHECK(black == 120);

        // Back-face culling removes the same triangle when it faces away.
        WriteRegister(reg::PA_SU_SC_MODE_CNTL, 2); // cull back; front = counter-clockwise
        SetPsColor(1, 1, 1, 1);
        Draw3(c, tri, PrimitiveType::kTriangleList);
        WriteRegister(reg::PA_SU_SC_MODE_CNTL, 0);
        ResolveTo(c, dest, size);
        CHECK(Pixel(dest, 0, 0, size) == Rgba(0, 0, 0, 255));

        const Stats stats = GetStats();
        CHECK(stats.draws >= 5 && stats.resolves >= 5 && stats.pixels > 0);
    }

    void TestTexturedDraw()
    {
        std::printf("textured draw\n");
        using namespace as;
        Commands c(kPhysBase + 0x100000);
        const uint32_t size = 8;
        SetupTarget(size);

        // A linear 8x8 texture (pitch 32 texels) at texture fetch constant 1.
        const uint32_t tex = kPhysBase + 0x240000;
        for (uint32_t y = 0; y < 8; y++)
            for (uint32_t x = 0; x < 8; x++)
                W32(tex + (y * 32 + x) * 4, Rgba(int(x * 32), int(y * 32), 200, 255));
        const uint32_t f[6] = {
            2u | (2u << 10) | (2u << 13) | (1u << 22),
            6u | (kEndian8in32 << 6) | Phys(tex),
            7u | (7u << 13),
            (0u | (1u << 3) | (2u << 6) | (3u << 9)) << 1,
            0,
            1u << 9,
        };
        for (int i = 0; i < 6; i++)
            WriteRegister(reg::SHADER_CONSTANT_FETCH_00_0 + 6 + i, f[i]);

        const std::vector<Instr> vs = {
            VFetch(1, 0, 0, 0, 57, 5, 0),
            VFetch(2, 0, 0, 0, 37, 5, 3, "xy01", false, false, true),
            Export(62, R(1)),
            Export(0, R(2)),
        };
        const std::vector<Instr> ps = { TFetch(1, 0, 1, "xyz"), Export(0, R(1)) };
        LoadShader(c, 0, Simple(vs));
        LoadShader(c, 1, Simple(ps));
        c.Run();
        Draw3(c, WriteRect(kPhysBase + 0x280400, -1, -1, 1, 1, 0));
        const uint32_t dest = kPhysBase + 0x310000;
        ResolveTo(c, dest, size);
        bool all = true;
        for (uint32_t y = 0; y < size; y++)
            for (uint32_t x = 0; x < size; x++)
                all &= Pixel(dest, x, y, size) == Rgba(int(x * 32), int(y * 32), 200, 255);
        CHECK(all);
    }

    uint16_t R16(uint32_t a) { return uint16_t((g_base[a] << 8) | g_base[a + 1]); }

    void TestMoreRaster()
    {
        std::printf("msaa, stencil, 64-bit targets, perspective, clipping, strips\n");
        using namespace as;
        Commands c(kPhysBase + 0x100000);
        const uint32_t size = 16;
        const uint32_t dest = kPhysBase + 0x320000;
        const std::vector<Instr> vs = {
            VFetch(1, 0, 0, 0, 57, 5, 0),
            VFetch(2, 0, 0, 0, 37, 5, 3, "xy01", false, false, true),
            Export(62, R(1)),
            Export(0, R(2)),
        };
        const std::vector<Instr> flat = { Export(0, C(0)) };
        LoadShader(c, 0, Simple(vs));
        LoadShader(c, 1, Simple(flat));
        c.Run();

        // 4x MSAA: every sample of a covered pixel is written; a 4-sample average resolves to the colour.
        SetupTarget(size);
        WriteRegister(reg::RB_SURFACE_INFO, size | (2u << 16));
        WriteRegister(reg::RB_DEPTH_INFO, 256);
        SetPsColor(0.2f, 0.4f, 0.6f, 1.0f);
        Draw3(c, WriteRect(kPhysBase + 0x280500, -1, -1, 1, 1, 0));
        ResolveTo(c, dest, size, (6u << 4) | (1u << 20));
        CHECK(Near(Pixel(dest, 0, 0, size), Rgba(51, 102, 153, 255)));
        CHECK(Near(Pixel(dest, 15, 15, size), Rgba(51, 102, 153, 255)));
        ResolveTo(c, dest, size, 3u << 4); // raw copy of sample 3
        CHECK(Near(Pixel(dest, 9, 4, size), Rgba(51, 102, 153, 255)));

        // Stencil: mark the left half, then draw only where stencil == 1.
        SetupTarget(size);
        WriteRegister(reg::RB_COLOR_CLEAR, Rgba(0, 0, 0, 255));
        WriteRegister(reg::RB_DEPTH_CLEAR, 0xFFFFFF00u);
        ResolveTo(c, dest, size, (1u << 8) | (1u << 9) | (3u << 20));
        WriteRegister(reg::RB_STENCILREFMASK, 1u | (0xFFu << 8) | (0xFFu << 16));
        WriteRegister(reg::RB_DEPTHCONTROL, 1u | (7u << 8) | (2u << 14)); // always, zpass = replace
        WriteRegister(reg::RB_COLOR_MASK, 0);
        Draw3(c, WriteRect(kPhysBase + 0x280600, -1, -1, 0, 1, 0));
        WriteRegister(reg::RB_COLOR_MASK, 0xF);
        WriteRegister(reg::RB_DEPTHCONTROL, 1u | (2u << 8)); // equal, keep
        SetPsColor(0, 1, 0, 1);
        Draw3(c, WriteRect(kPhysBase + 0x280700, -1, -1, 1, 1, 0));
        WriteRegister(reg::RB_DEPTHCONTROL, 0);
        ResolveTo(c, dest, size);
        CHECK(Pixel(dest, 3, 3, size) == Rgba(0, 255, 0, 255));
        CHECK(Pixel(dest, 12, 3, size) == Rgba(0, 0, 0, 255));

        // 16_16_16_16_FLOAT target (64 bits per sample) resolved to a 16_16_16_16_FLOAT texture.
        SetupTarget(size, 7);
        SetPsColor(2.0f, 0.5f, -1.0f, 1.0f);
        Draw3(c, WriteRect(kPhysBase + 0x280800, -1, -1, 1, 1, 0));
        const uint32_t dest64 = kPhysBase + 0x340000;
        ResolveTo(c, dest64, size, 1u << 20, 32, kEndian8in16);
        const uint32_t texel = dest64 + TiledOffset2D(5, 6, size, 8) * 8;
        CHECK(HalfToFloat(R16(texel + 0)) == 2.0f);
        CHECK(HalfToFloat(R16(texel + 2)) == 0.5f);
        CHECK(HalfToFloat(R16(texel + 4)) == -1.0f);
        CHECK(HalfToFloat(R16(texel + 6)) == 1.0f);

        // Perspective-correct interpolation: w = 1 on the left, 3 on the right; PS outputs u.
        SetupTarget(size);
        const std::vector<Instr> vs4 = {
            VFetch(1, 0, 0, 0, 38, 6, 0),
            VFetch(2, 0, 0, 0, 37, 6, 4, "xy01", false, false, true),
            Export(62, R(1)),
            Export(0, R(2)),
        };
        const std::vector<Instr> showUv = { Export(0, R(0, "xyzw")) };
        LoadShader(c, 0, Simple(vs4));
        LoadShader(c, 1, Simple(showUv));
        c.Run();
        const uint32_t quad = kPhysBase + 0x280900;
        const float qv[6][6] = {
            { -1, 1, 0, 1, 0, 0 }, { 3, 3, 0, 3, 1, 0 }, { -1, -1, 0, 1, 0, 0 },
            { 3, 3, 0, 3, 1, 0 }, { 3, -3, 0, 3, 1, 0 }, { -1, -1, 0, 1, 0, 0 },
        };
        for (int i = 0; i < 6; i++)
            for (int k = 0; k < 6; k++)
                WF(quad + (i * 6 + k) * 4, qv[i][k]);
        WriteRegister(reg::SHADER_CONSTANT_FETCH_00_0, Phys(quad) | 3);
        WriteRegister(reg::SHADER_CONSTANT_FETCH_00_0 + 1, kEndian8in32);
        c << pm4::Type3(pm4::DRAW_INDX_2, 1) << (uint32_t(PrimitiveType::kTriangleList) | (2u << 6) | (6u << 16));
        c.Run();
        ResolveTo(c, dest, size);
        {
            const double sx = 8.5 / 16.0; // screen position of pixel 8's centre
            const double u = (sx / 3.0) / (sx / 3.0 + (1.0 - sx) / 1.0);
            const uint32_t p = Pixel(dest, 8, 8, size);
            CHECK(std::abs(int(p & 0xFF) - int(std::lround(u * 255))) <= 1);
            CHECK(std::abs(int(p & 0xFF) - int(std::lround(sx * 255))) > 20); // not affine
        }

        // Near clipping: a triangle with one vertex behind the eye draws only its finite part.
        SetupTarget(size);
        WriteRegister(reg::RB_COLOR_CLEAR, 0);
        ResolveTo(c, dest, size, (1u << 8) | (3u << 20));
        LoadShader(c, 1, Simple(flat));
        c.Run();
        SetPsColor(1, 1, 1, 1);
        const float cv[3][6] = { { -1, -1, 0, 1, 0, 0 }, { 1, -1, 0, 1, 0, 0 }, { 0, 1, 0, -1, 0, 0 } };
        for (int i = 0; i < 3; i++)
            for (int k = 0; k < 6; k++)
                WF(quad + (i * 6 + k) * 4, cv[i][k]);
        const uint64_t before = GetStats().pixels;
        c << pm4::Type3(pm4::DRAW_INDX_2, 1) << (uint32_t(PrimitiveType::kTriangleList) | (2u << 6) | (3u << 16));
        c.Run();
        CHECK(GetStats().pixels - before <= size * size);
        // Entirely behind the eye: nothing.
        for (int i = 0; i < 3; i++)
            WF(quad + (i * 6 + 3) * 4, -1.0f);
        const uint64_t before2 = GetStats().pixels;
        c << pm4::Type3(pm4::DRAW_INDX_2, 1) << (uint32_t(PrimitiveType::kTriangleList) | (2u << 6) | (3u << 16));
        c.Run();
        CHECK(GetStats().pixels == before2);

        // Indexed triangle strip from a 16-bit index buffer, with a restart index.
        LoadShader(c, 0, Simple(vs));
        c.Run();
        SetupTarget(size);
        WriteRegister(reg::RB_COLOR_CLEAR, 0);
        ResolveTo(c, dest, size, (1u << 8) | (3u << 20));
        const uint32_t verts = kPhysBase + 0x280A00;
        const float sv[4][5] = { { -1, 1, 0, 0, 0 }, { 1, 1, 0, 0, 0 }, { -1, -1, 0, 0, 0 }, { 1, -1, 0, 0, 0 } };
        for (int i = 0; i < 4; i++)
            for (int k = 0; k < 5; k++)
                WF(verts + (i * 5 + k) * 4, sv[i][k]);
        WriteRegister(reg::SHADER_CONSTANT_FETCH_00_0, Phys(verts) | 3);
        WriteRegister(reg::SHADER_CONSTANT_FETCH_00_0 + 1, kEndian8in32);
        const uint32_t ib = kPhysBase + 0x280B00;
        const uint16_t strip[5] = { 0, 1, 2, 0xFFFF, 3 };
        for (int i = 0; i < 5; i++)
            W16(ib + i * 2, strip[i]);
        WriteRegister(reg::PA_SU_SC_MODE_CNTL, 1u << 21);
        WriteRegister(reg::VGT_MULTI_PRIM_IB_RESET_INDX, 0xFFFF);
        SetPsColor(1, 0, 1, 1);
        c << pm4::Type3(pm4::DRAW_INDX, 4) << 0 << (uint32_t(PrimitiveType::kTriangleStrip) | (0u << 6) | (5u << 16))
          << Phys(ib) << (5u | (kEndian8in16 << 30));
        c.Run();
        ResolveTo(c, dest, size);
        CHECK(Pixel(dest, 1, 1, size) == Rgba(255, 0, 255, 255));
        CHECK(Pixel(dest, 14, 14, size) == 0);
        // Without the restart the strip covers the whole quad.
        WriteRegister(reg::PA_SU_SC_MODE_CNTL, 0);
        W16(ib + 6, 3);
        WriteRegister(reg::SHADER_CONSTANT_FETCH_00_0, Phys(verts) | 3); // ResolveTo repointed fetch constant 0
        c << pm4::Type3(pm4::DRAW_INDX, 4) << 0 << (uint32_t(PrimitiveType::kTriangleStrip) | (0u << 6) | (4u << 16))
          << Phys(ib) << (4u | (kEndian8in16 << 30));
        c.Run();
        ResolveTo(c, dest, size);
        CHECK(Pixel(dest, 14, 14, size) == Rgba(255, 0, 255, 255));
        for (uint32_t y = 0; y < size && std::getenv("ACME_GPU_TEST_DUMP"); y++, std::printf("\n"))
            for (uint32_t x = 0; x < size; x++)
                std::printf("%c", Pixel(dest, x, y, size) ? '#' : '.');
    }

    // ACME_GPU_BENCH=1: 1280x720, full-screen textured draws with a resolve, timed.
    void Benchmark()
    {
        using namespace as;
        Commands c(kPhysBase + 0x100000);
        const uint32_t w = 1280, h = 720;
        SetupTarget(w);
        WriteRegister(reg::PA_SC_WINDOW_SCISSOR_BR, w | (h << 16));
        WriteRegister(reg::PA_CL_VPORT_XSCALE + 0, FBits(w / 2.0f));
        WriteRegister(reg::PA_CL_VPORT_XSCALE + 1, FBits(w / 2.0f));
        WriteRegister(reg::PA_CL_VPORT_XSCALE + 2, FBits(-(h / 2.0f)));
        WriteRegister(reg::PA_CL_VPORT_XSCALE + 3, FBits(h / 2.0f));
        WriteRegister(reg::RB_DEPTH_INFO, 1200);
        WriteRegister(reg::RB_DEPTHCONTROL, (1u << 1) | (1u << 2) | (3u << 4));
        WriteRegister(reg::RB_BLENDCONTROL0, 6 | (7u << 8) | (1u << 16));
        const uint32_t tex = kPhysBase + 0x1000000;
        for (uint32_t i = 0; i < 256 * 256; i++)
            W32(tex + i * 4, i * 2654435761u);
        const uint32_t f[6] = {
            2u | (1u << 31) | (8u << 22), 6u | (kEndian8in32 << 6) | Phys(tex), 255u | (255u << 13),
            ((0u | (1u << 3) | (2u << 6) | (3u << 9)) << 1) | (1u << 19), 0, 1u << 9,
        };
        for (int i = 0; i < 6; i++)
            WriteRegister(reg::SHADER_CONSTANT_FETCH_00_0 + 6 + i, f[i]);
        const std::vector<Instr> vs = {
            VFetch(1, 0, 0, 0, 57, 5, 0), VFetch(2, 0, 0, 0, 37, 5, 3, "xy01", false, false, true),
            Export(62, R(1)), Export(0, R(2)),
        };
        const std::vector<Instr> ps = { TFetch(1, 0, 1, "xyz"), Alu(1, 1, 0xF, R(1), C(0), R(0)), Export(0, R(1)) };
        LoadShader(c, 0, Simple(vs));
        LoadShader(c, 1, Simple(ps));
        c.Run();
        WriteRegister(reg::RB_DEPTH_CLEAR, 0xFFFFFF00u);
        WriteRegister(reg::PA_SC_WINDOW_SCISSOR_BR, w | (h << 16));
        ResolveTo(c, kPhysBase + 0x4000000, w, (1u << 9) | (3u << 20)); // clear depth to 1.0
        WriteRegister(reg::PA_SC_WINDOW_SCISSOR_BR, w | (h << 16));
        SetPsColor(1, 1, 1, 0.5f);
        const uint32_t quad = WriteRect(kPhysBase + 0x280C00, -1, -1, 1, 1, 0.5f);
        const int frames = std::getenv("ACME_GPU_BENCH_FRAMES") ? std::atoi(std::getenv("ACME_GPU_BENCH_FRAMES")) : 10;
        const uint64_t pixelsBefore = GetStats().pixels;
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < frames; i++)
        {
            Draw3(c, quad);
            ResolveTo(c, kPhysBase + 0x4000000, w);
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / frames;
        std::printf("benchmark: %.1f ms per 1280x720 textured, blended, depth-tested full-screen pass + resolve "
                    "(%u threads, %llu pixels shaded per pass)\n", ms, std::thread::hardware_concurrency(),
                    (unsigned long long)((GetStats().pixels - pixelsBefore) / frames));
    }

    std::mutex g_frameMutex;
    std::vector<Frame> g_frames;
    std::atomic<int> g_interrupts{0};

    void TestSwap()
    {
        std::printf("swap / present\n");
        Commands c(kPhysBase + 0x100000);
        const uint32_t fb = kPhysBase + 0x400000;
        const uint32_t w = 40, h = 20;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++)
            {
                const uint32_t v = Rgba(int(x * 6), int(y * 12), 7, 0);
                const uint32_t be = __builtin_bswap32(v); // 8in32, as a resolve writes it
                std::memcpy(g_base + fb + TiledOffset2D(x, y, 64, 4) * 4, &be, 4);
            }
        const uint32_t fetch[6] = {
            2u | (1u << 31) | (2u << 22),
            6u | (kEndian8in32 << 6) | Phys(fb),
            (w - 1) | ((h - 1) << 13),
            0, 0, 1u << 9,
        };
        c << pm4::Type0(reg::SHADER_CONSTANT_FETCH_00_0, 6);
        for (uint32_t v : fetch)
            c << v;
        c << pm4::Type3(pm4::XE_SWAP, 4) << pm4::kSwapSignature << Phys(fb) << w << h;
        c.Run();
        std::lock_guard lock(g_frameMutex);
        CHECK(g_frames.size() == 1);
        if (g_frames.size() == 1)
        {
            const Frame& f = g_frames[0];
            CHECK(f.width == w && f.height == h);
            CHECK(f.pixels[3 * w + 5] == Rgba(30, 36, 7, 255));
            CHECK(f.pixels[19 * w + 39] == Rgba(234, 228, 7, 255));
        }
        CHECK(GetStats().swaps == 1);
    }

    void TestPackets()
    {
        std::printf("PM4 packets\n");
        Commands c(kPhysBase + 0x100000);
        const uint32_t mem = kPhysBase + 0x500000;

        // Type 0, consecutive and single-register forms; type 1.
        c << pm4::Type0(reg::SCRATCH_REG0 + 1, 2) << 0x11111111 << 0x22222222;
        c << (pm4::Type0(reg::SCRATCH_REG0 + 4, 3) | 0x8000) << 1 << 2 << 3;
        c << (0x40000000u | (reg::SCRATCH_REG0 + 5) | ((reg::SCRATCH_REG0 + 6) << 11)) << 0x55 << 0x66;
        c << pm4::Type2();
        c.Run();
        CHECK(ReadRegister(reg::SCRATCH_REG0 + 1) == 0x11111111);
        CHECK(ReadRegister(reg::SCRATCH_REG0 + 2) == 0x22222222);
        CHECK(ReadRegister(reg::SCRATCH_REG0 + 4) == 3);
        CHECK(ReadRegister(reg::SCRATCH_REG0 + 5) == 0x55 && ReadRegister(reg::SCRATCH_REG0 + 6) == 0x66);
        CHECK(R32(kMmioBase + (reg::SCRATCH_REG0 + 1) * 4) == 0x11111111); // CPU-visible, big-endian

        // MEM_WRITE (8in32: the CPU reads back the same values).
        c << pm4::Type3(pm4::MEM_WRITE, 3) << (Phys(mem) | kEndian8in32) << 0xDEADBEEF << 0x01234567;
        // REG_TO_MEM
        c << pm4::Type3(pm4::REG_TO_MEM, 2) << (reg::SCRATCH_REG0 + 1) << (Phys(mem + 8) | kEndian8in32);
        // EVENT_WRITE_SHD with a value
        c << pm4::Type3(pm4::EVENT_WRITE_SHD, 3) << 0x07 << (Phys(mem + 12) | kEndian8in32) << 0xFEEDF00D;
        // SET_CONSTANT to ALU constant 5 (register 0x4005)
        c << pm4::Type3(pm4::SET_CONSTANT, 3) << 5 << 0x3F800000 << 0x40000000;
        // COND_WRITE: memory equal test, then write to memory
        c << pm4::Type3(pm4::COND_WRITE, 6) << (3u | 0x10 | 0x100) << (Phys(mem) | kEndian8in32) << 0xDEADBEEF
          << 0xFFFFFFFF << (Phys(mem + 16) | kEndian8in32) << 0xC0DE;
        c << pm4::Type3(pm4::COND_WRITE, 6) << (3u | 0x10 | 0x100) << (Phys(mem) | kEndian8in32) << 0x0
          << 0xFFFFFFFF << (Phys(mem + 20) | kEndian8in32) << 0xBAD;
        // Scratch register write-back to memory
        c << pm4::Type0(reg::SCRATCH_UMSK, 2) << 0x1 << Phys(mem + 32);
        c << pm4::Type0(reg::SCRATCH_REG0, 1) << 0xABCD;
        // Interrupt to CPU 0
        c << pm4::Type3(pm4::INTERRUPT, 1) << 1;
        c.Run();
        CHECK(R32(mem) == 0xDEADBEEF && R32(mem + 4) == 0x01234567);
        CHECK(R32(mem + 8) == 0x11111111);
        CHECK(R32(mem + 12) == 0xFEEDF00D);
        CHECK(ReadRegister(reg::SHADER_CONSTANT_000_X + 5) == 0x3F800000);
        CHECK(ReadRegister(reg::SHADER_CONSTANT_000_X + 6) == 0x40000000);
        CHECK(R32(mem + 16) == 0xC0DE);
        CHECK(R32(mem + 20) == 0);
        CHECK(R32(mem + 32) == 0xABCD);
        CHECK(g_interrupts.load() == 1);

        // Indirect buffer holding another MEM_WRITE.
        Commands ib(kPhysBase + 0x180000);
        ib << pm4::Type3(pm4::MEM_WRITE, 2) << (Phys(mem + 24) | kEndian8in32) << 0x1B1B1B1B;
        c << pm4::Type3(pm4::INDIRECT_BUFFER, 2) << Phys(ib.base) << ib.pos;
        c.Run();
        CHECK(R32(mem + 24) == 0x1B1B1B1B);

        // LOAD_ALU_CONSTANT from memory (big-endian dwords).
        W32(mem + 64, 0x41200000);
        c << pm4::Type3(pm4::LOAD_ALU_CONSTANT, 3) << Phys(mem + 64) << 9 << 1;
        c.Run();
        CHECK(ReadRegister(reg::SHADER_CONSTANT_000_X + 9) == 0x41200000);
    }

    void TestRing()
    {
        std::printf("ring buffer thread\n");
        const uint32_t ring = kPhysBase + 0x600000, writeback = kPhysBase + 0x610000, mem = kPhysBase + 0x620000;
        InitializeRingBuffer(Phys(ring), 9); // 4 KiB
        EnableReadPointerWriteBack(Phys(writeback), 2);
        uint32_t wptr = 0;
        auto put = [&](uint32_t v) { W32(ring + 4 * (wptr++ % 1024), v); };
        auto kick = [&] { W32(kMmioBase + reg::CP_RB_WPTR * 4, wptr % 1024); };
        auto wait = [&](const std::function<bool()>& done)
        {
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!done() && std::chrono::steady_clock::now() < until)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return done();
        };

        put(pm4::Type3(pm4::MEM_WRITE, 2)); put(Phys(mem) | kEndian8in32); put(0x600D600D);
        kick();
        CHECK(wait([&] { return R32(mem) == 0x600D600D; }));
        CHECK(wait([&] { return R32(writeback) == wptr; }));

        // A packet that straddles the end of the ring.
        while (wptr < 1022)
            put(pm4::Type2());
        kick();
        CHECK(wait([&] { return R32(writeback) == wptr; }));
        put(pm4::Type3(pm4::MEM_WRITE, 3)); put(Phys(mem + 4) | kEndian8in32); put(1); put(2);
        put(pm4::Type3(pm4::EVENT_WRITE_SHD, 3)); put(0x07); put(Phys(mem + 12) | kEndian8in32); put(0x77);
        kick();
        CHECK(wait([&] { return R32(mem + 12) == 0x77; }));
        CHECK(R32(mem + 4) == 1 && R32(mem + 8) == 2);
        CHECK(wait([&] { return R32(writeback) == wptr % 1024; }));
    }
}

int main()
{
    void* memory = platform::ReserveMemory(size_t(1) << 32);
    if (!memory)
    {
        std::printf("cannot reserve 4 GiB of address space\n");
        return 2;
    }
    g_base = static_cast<uint8_t*>(memory);
    SetImageRange(0x82000000, 0x01000000);

    Options options;
    options.workerThreads = std::getenv("ACME_GPU_THREADS") ? unsigned(std::atoi(std::getenv("ACME_GPU_THREADS"))) : std::getenv("ACME_GPU_BENCH") ? 0 : 4;
    options.vblank = false;
    options.interrupt = [](uint32_t source, uint32_t cpu) { if (source == 1 && cpu == 0) ++g_interrupts; };
    options.present = [](Frame&& frame)
    {
        std::lock_guard lock(g_frameMutex);
        g_frames.push_back(std::move(frame));
    };
    Init(options);

    CHECK(PhysToGuest(0x00100000) == 0xA0100000);
    CHECK(PhysToGuest(0x02001000) == 0x82001000);
    CHECK(PhysToGuest(0x41000000) == 0x41000000);

    TestFormats();
    TestTiling();
    TestTextures();
    TestAlu();
    TestControlFlow();
    TestVertexFetch();
    TestPackets();
    TestDraw();
    TestTexturedDraw();
    TestMoreRaster();
    TestSwap();
    TestRing();
    if (std::getenv("ACME_GPU_BENCH"))
        Benchmark();

    Shutdown();
    std::printf("%d/%d checks passed\n", g_checks - g_failures, g_checks);
    if (g_failures == 0)
        std::printf("ALL PASSED\n");
    return g_failures == 0 ? 0 : 1;
}
