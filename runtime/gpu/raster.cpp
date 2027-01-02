// Draws, resolves and presentation.
//
// EDRAM model: 10 MiB as 2048 tiles of 80x16 samples at 32 bits per sample
// (40x16 at 64 bits). A surface starts at a tile index and covers
// ceil(pitch / tile width) tiles per row of tiles. With 2x MSAA a pixel is
// 1x2 samples, with 4x 2x2. Colours are stored in the render target's own
// format (8_8_8_8: x in the low byte), depth as (depth24 << 8) | stencil.
// Rasterisation is per pixel; every sample of a covered pixel gets the same
// value (no real anti-aliasing), so resolves of any sample read back the image.
#include "runtime/gpu/formats.h"
#include "runtime/gpu/gpu_internal.h"
#include "runtime/gpu/shader.h"
#include "runtime/gpu/texture.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <string>
#include <unordered_map>

namespace acme::gpu
{
    namespace
    {
        constexpr uint32_t kEdramTiles = 2048;
        constexpr uint32_t kTileBytes = 5120;
        std::vector<uint8_t> g_edram(size_t(kEdramTiles) * kTileBytes);

        std::shared_ptr<const Shader> g_vertexShader, g_pixelShader;
        std::unordered_map<uint64_t, std::shared_ptr<const Shader>> g_shaderCache;

        void LogOnce(const std::string& key, const char* fmt, uint32_t a = 0)
        {
            static std::mutex mutex;
            static std::vector<std::string> seen;
            {
                std::lock_guard lock(mutex);
                if (std::find(seen.begin(), seen.end(), key) != seen.end())
                    return;
                seen.push_back(key);
            }
            Log(fmt, a);
        }

        inline uint32_t LE32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
        inline void PutLE32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }

        // ---- EDRAM surfaces ----------------------------------------------------------
        struct Surface
        {
            uint32_t base = 0, tilesPerRow = 1, tileWidth = 80, bytes = 4;

            void Init(uint32_t baseTile, uint32_t pitchPixels, uint32_t msaa, bool wide)
            {
                base = baseTile & 0xFFF;
                bytes = wide ? 8 : 4;
                tileWidth = wide ? 40 : 80;
                const uint32_t pitchSamples = std::max(1u, pitchPixels) * (msaa >= 2 ? 2 : 1);
                tilesPerRow = std::max(1u, (pitchSamples + tileWidth - 1) / tileWidth);
            }
            uint8_t* At(uint32_t sx, uint32_t sy) const
            {
                const uint32_t tile = (base + (sy / 16) * tilesPerRow + sx / tileWidth) % kEdramTiles;
                return g_edram.data() + size_t(tile) * kTileBytes + ((sy % 16) * tileWidth + sx % tileWidth) * bytes;
            }
        };

        inline uint32_t SampleCount(uint32_t msaa) { return msaa == 0 ? 1 : (msaa == 1 ? 2 : 4); }

        inline void SamplePosition(uint32_t msaa, uint32_t x, uint32_t y, uint32_t s, uint32_t& sx, uint32_t& sy)
        {
            if (msaa == 0) { sx = x; sy = y; }
            else if (msaa == 1) { sx = x; sy = y * 2 + s; }
            else { sx = x * 2 + (s & 1); sy = y * 2 + (s >> 1); }
        }

        inline bool IsColor64(uint32_t format) { return format == 5 || format == 7 || format == 15; }
        inline bool IsFixedColor(uint32_t format) { return format <= 2 || format == 10; }

        void DecodeColor(uint32_t format, const uint8_t* p, float c[4])
        {
            const uint32_t lo = LE32(p);
            const uint32_t hi = IsColor64(format) ? LE32(p + 4) : 0;
            c[0] = c[1] = c[2] = 0.0f;
            c[3] = 1.0f;
            switch (format)
            {
            case 1:
                for (int i = 0; i < 3; i++)
                    c[i] = GammaToLinear(float((lo >> (8 * i)) & 0xFF) / 255.0f);
                c[3] = float(lo >> 24) / 255.0f;
                break;
            case 2: case 10:
                c[0] = UnpackUnorm(lo & 1023, 10); c[1] = UnpackUnorm((lo >> 10) & 1023, 10);
                c[2] = UnpackUnorm((lo >> 20) & 1023, 10); c[3] = UnpackUnorm(lo >> 30, 2);
                break;
            case 3: case 12:
                c[0] = Float7e3ToFloat(lo); c[1] = Float7e3ToFloat(lo >> 10); c[2] = Float7e3ToFloat(lo >> 20);
                c[3] = UnpackUnorm(lo >> 30, 2);
                break;
            case 4:
                c[0] = UnpackSnorm(lo & 0xFFFF, 16) * 32.0f; c[1] = UnpackSnorm(lo >> 16, 16) * 32.0f;
                break;
            case 5:
                c[0] = UnpackSnorm(lo & 0xFFFF, 16) * 32.0f; c[1] = UnpackSnorm(lo >> 16, 16) * 32.0f;
                c[2] = UnpackSnorm(hi & 0xFFFF, 16) * 32.0f; c[3] = UnpackSnorm(hi >> 16, 16) * 32.0f;
                break;
            case 6:
                c[0] = HalfToFloat(uint16_t(lo)); c[1] = HalfToFloat(uint16_t(lo >> 16));
                break;
            case 7:
                c[0] = HalfToFloat(uint16_t(lo)); c[1] = HalfToFloat(uint16_t(lo >> 16));
                c[2] = HalfToFloat(uint16_t(hi)); c[3] = HalfToFloat(uint16_t(hi >> 16));
                break;
            case 14:
                c[0] = AsFloat(lo);
                break;
            case 15:
                c[0] = AsFloat(lo); c[1] = AsFloat(hi);
                break;
            default: // 0: 8_8_8_8
                for (int i = 0; i < 4; i++)
                    c[i] = float((lo >> (8 * i)) & 0xFF) / 255.0f;
                break;
            }
        }

        void EncodeColor(uint32_t format, const float c[4], uint8_t* p)
        {
            uint32_t lo = 0, hi = 0;
            switch (format)
            {
            case 1:
                for (int i = 0; i < 3; i++)
                    lo |= PackUnorm(LinearToGamma(c[i]), 8) << (8 * i);
                lo |= PackUnorm(c[3], 8) << 24;
                break;
            case 2: case 10:
                lo = PackUnorm(c[0], 10) | (PackUnorm(c[1], 10) << 10) | (PackUnorm(c[2], 10) << 20) | (PackUnorm(c[3], 2) << 30);
                break;
            case 3: case 12:
                lo = FloatTo7e3(c[0]) | (FloatTo7e3(c[1]) << 10) | (FloatTo7e3(c[2]) << 20) | (PackUnorm(c[3], 2) << 30);
                break;
            case 4:
                lo = PackSnorm(c[0] / 32.0f, 16) | (PackSnorm(c[1] / 32.0f, 16) << 16);
                break;
            case 5:
                lo = PackSnorm(c[0] / 32.0f, 16) | (PackSnorm(c[1] / 32.0f, 16) << 16);
                hi = PackSnorm(c[2] / 32.0f, 16) | (PackSnorm(c[3] / 32.0f, 16) << 16);
                break;
            case 6:
                lo = FloatToHalf(c[0]) | (uint32_t(FloatToHalf(c[1])) << 16);
                break;
            case 7:
                lo = FloatToHalf(c[0]) | (uint32_t(FloatToHalf(c[1])) << 16);
                hi = FloatToHalf(c[2]) | (uint32_t(FloatToHalf(c[3])) << 16);
                break;
            case 14:
                lo = AsBits(c[0]);
                break;
            case 15:
                lo = AsBits(c[0]);
                hi = AsBits(c[1]);
                break;
            default:
                for (int i = 0; i < 4; i++)
                    lo |= PackUnorm(c[i], 8) << (8 * i);
                break;
            }
            PutLE32(p, lo);
            if (IsColor64(format))
                PutLE32(p + 4, hi);
        }

        inline uint32_t EncodeDepth(float z, bool isFloat)
        {
            return isFloat ? FloatTo20e4(z) : uint32_t(Saturate(z) * 16777215.0f + 0.5f);
        }

        inline bool CompareFunc(uint32_t func, uint32_t a, uint32_t b)
        {
            switch (func & 7)
            {
            case 0: return false;
            case 1: return a < b;
            case 2: return a == b;
            case 3: return a <= b;
            case 4: return a > b;
            case 5: return a != b;
            case 6: return a >= b;
            default: return true;
            }
        }

        inline bool CompareFloat(uint32_t func, float a, float b)
        {
            switch (func & 7)
            {
            case 0: return false;
            case 1: return a < b;
            case 2: return a == b;
            case 3: return a <= b;
            case 4: return a > b;
            case 5: return a != b;
            case 6: return a >= b;
            default: return true;
            }
        }

        inline uint32_t StencilOp(uint32_t op, uint32_t s, uint32_t ref)
        {
            switch (op & 7)
            {
            case 1: return 0;
            case 2: return ref & 0xFF;
            case 3: return s < 255 ? s + 1 : 255;
            case 4: return s > 0 ? s - 1 : 0;
            case 5: return ~s & 0xFF;
            case 6: return (s + 1) & 0xFF;
            case 7: return (s - 1) & 0xFF;
            default: return s;
            }
        }

        struct Rect { int x0 = 0, y0 = 0, x1 = 0, y1 = 0; };

        Rect ComputeScissor(uint32_t pitch, uint32_t maxRows)
        {
            const uint32_t offset = g_regs[reg::PA_SC_WINDOW_OFFSET];
            const int ox = SignExtend(offset & 0x7FFF, 15), oy = SignExtend((offset >> 16) & 0x7FFF, 15);
            const uint32_t tl = g_regs[reg::PA_SC_WINDOW_SCISSOR_TL], br = g_regs[reg::PA_SC_WINDOW_SCISSOR_BR];
            Rect r;
            r.x0 = int(tl & 0x7FFF);
            r.y0 = int((tl >> 16) & 0x7FFF);
            r.x1 = int(br & 0x7FFF);
            r.y1 = int((br >> 16) & 0x7FFF);
            if (br == 0)
            {
                r.x1 = int(pitch);
                r.y1 = int(maxRows);
            }
            if (!(tl >> 31)) // window_offset_disable clear
            {
                r.x0 += ox; r.x1 += ox;
                r.y0 += oy; r.y1 += oy;
            }
            const uint32_t stl = g_regs[reg::PA_SC_SCREEN_SCISSOR_TL], sbr = g_regs[reg::PA_SC_SCREEN_SCISSOR_BR];
            if (sbr != 0)
            {
                r.x0 = std::max(r.x0, SignExtend(stl & 0x7FFF, 15));
                r.y0 = std::max(r.y0, SignExtend((stl >> 16) & 0x7FFF, 15));
                r.x1 = std::min(r.x1, SignExtend(sbr & 0x7FFF, 15));
                r.y1 = std::min(r.y1, SignExtend((sbr >> 16) & 0x7FFF, 15));
            }
            r.x0 = std::max(r.x0, 0);
            r.y0 = std::max(r.y0, 0);
            r.x1 = std::min(r.x1, int(pitch));
            r.y1 = std::min(r.y1, int(maxRows));
            return r;
        }

        // Rows of pixels a surface can hold before it wraps around EDRAM.
        uint32_t MaxRows(uint32_t tilesPerRow, uint32_t msaa)
        {
            const uint32_t sampleRows = (kEdramTiles / std::max(1u, tilesPerRow)) * 16;
            return std::min(sampleRows / (msaa == 0 ? 1 : 2), 8192u);
        }

        // ---- Draw state -----------------------------------------------------------------
        struct Vertex
        {
            float pos[4] = { 0, 0, 0, 1 };
            float pointSize = -1.0f;
            float params[16][4];
        };

        struct ScreenVertex
        {
            float x = 0, y = 0, z = 0, invW = 1;
            const Vertex* v = nullptr;
            bool clip = false; // W <= 0: needs clipping before projection
        };

        struct Triangle
        {
            ScreenVertex v[3];
            float a[3], b[3], c[3]; // edge functions, positive inside
            bool topLeft[3];
            float invArea = 0;
            bool front = true;
            int x0, y0, x1, y1;     // pixel bounds, exclusive max
        };

        struct DrawData
        {
            float constants[512][4];
            uint32_t bools[8], loops[32], fetch[192];
            TextureInfo textures[32];
            ShaderEnv vsEnv, psEnv;
            const Shader* vs = nullptr;
            const Shader* ps = nullptr;

            uint32_t msaa = 0, samples = 1;
            struct Target
            {
                bool on = false;
                Surface surface;
                uint32_t format = 0, mask = 0, blend = 0;
                bool blending = false;
                float expScale = 1.0f;
            } rt[4];
            Surface depth;
            bool depthFloat = false, zEnable = false, zWrite = false, stencil = false, backStencil = false;
            uint32_t zFunc = 7;
            struct StencilFace { uint32_t ref, mask, writeMask, func, fail, zPass, zFail; } face[2];
            bool alphaTest = false;
            uint32_t alphaFunc = 7;
            float alphaRef = 0.0f;
            float blendConstant[4] = {};
            Rect scissor;
            float sampleOffset = 0.0f;
            bool paramGen = false;
            uint32_t paramGenReg = 0;
            uint32_t params = 0;
            bool earlyZ = false;
            bool depthOrStencil = false;

            // Viewport transform
            uint32_t vte = 0;
            float scale[3] = { 1, 1, 1 }, offset[3] = {};
            float windowOffset[2] = {};
            bool clipEnabled = true;
        };

        void LoadConstants(DrawData& d)
        {
            for (uint32_t i = 0; i < 512; i++)
                for (uint32_t c = 0; c < 4; c++)
                    d.constants[i][c] = RegFloat(reg::SHADER_CONSTANT_000_X + i * 4 + c);
            std::memcpy(d.bools, g_regs + reg::SHADER_CONSTANT_BOOL_000_031, sizeof(d.bools));
            std::memcpy(d.loops, g_regs + reg::SHADER_CONSTANT_LOOP_00, sizeof(d.loops));
            std::memcpy(d.fetch, g_regs + reg::SHADER_CONSTANT_FETCH_00_0, sizeof(d.fetch));
            const uint32_t used = (d.vs ? d.vs->textureMask : 0) | (d.ps ? d.ps->textureMask : 0);
            for (uint32_t i = 0; i < 32; i++)
                if (used & (1u << i))
                    ParseTextureFetch(d.fetch + i * 6, d.textures[i]);
            d.vsEnv = { d.constants, d.bools, d.loops, d.fetch, d.textures };
            d.psEnv = { d.constants + 256, d.bools, d.loops, d.fetch, d.textures };
        }

        void ProjectVertex(const DrawData& d, const Vertex& v, ScreenVertex& out)
        {
            // vtx_xy_fmt / vtx_z_fmt: already divided by W. vtx_w0_fmt set: the shader
            // exported W (the usual case, D3D's 0x43F); clear: it exported 1/W.
            const bool xyDivided = d.vte & 0x100, zDivided = d.vte & 0x200, reciprocalW = !(d.vte & 0x400);
            const float w = v.pos[3];
            const float invW = reciprocalW ? w : (w != 0.0f ? 1.0f / w : 1.0f);
            const float clipW = reciprocalW ? (w != 0.0f ? 1.0f / w : 1.0f) : w;
            out.v = &v;
            out.clip = d.clipEnabled && !xyDivided && !(clipW > 1e-6f);
            const float nx = xyDivided ? v.pos[0] : v.pos[0] * invW;
            const float ny = xyDivided ? v.pos[1] : v.pos[1] * invW;
            const float nz = zDivided ? v.pos[2] : v.pos[2] * invW;
            out.x = nx * d.scale[0] + d.offset[0] + d.windowOffset[0];
            out.y = ny * d.scale[1] + d.offset[1] + d.windowOffset[1];
            out.z = nz * d.scale[2] + d.offset[2];
            out.invW = std::isfinite(invW) && invW != 0.0f ? invW : 1.0f;
        }

        bool SetupTriangle(const DrawData& d, const ScreenVertex& v0, const ScreenVertex& v1, const ScreenVertex& v2,
                           bool cull, Triangle& t)
        {
            for (const ScreenVertex* v : { &v0, &v1, &v2 })
                if (!std::isfinite(v->x) || !std::isfinite(v->y) || !std::isfinite(v->z))
                    return false;
            const float area = (v1.x - v0.x) * (v2.y - v0.y) - (v2.x - v0.x) * (v1.y - v0.y);
            if (area == 0.0f || !std::isfinite(area))
                return false;
            const uint32_t mode = g_regs[reg::PA_SU_SC_MODE_CNTL];
            const bool clockwise = area > 0.0f; // y points down
            t.front = (mode & 4) ? clockwise : !clockwise;
            if (cull && (((mode & 1) && t.front) || ((mode & 2) && !t.front)))
                return false;

            t.v[0] = v0;
            if (clockwise) { t.v[1] = v1; t.v[2] = v2; }
            else { t.v[1] = v2; t.v[2] = v1; }
            const float positiveArea = std::fabs(area);
            t.invArea = 1.0f / positiveArea;
            for (int i = 0; i < 3; i++)
            {
                const ScreenVertex& j = t.v[(i + 1) % 3];
                const ScreenVertex& k = t.v[(i + 2) % 3];
                t.a[i] = -(k.y - j.y);
                t.b[i] = k.x - j.x;
                t.c[i] = -(t.a[i] * j.x + t.b[i] * j.y);
                t.topLeft[i] = t.a[i] > 0.0f || (t.a[i] == 0.0f && t.b[i] > 0.0f);
            }
            const float minX = std::min({ v0.x, v1.x, v2.x }), maxX = std::max({ v0.x, v1.x, v2.x });
            const float minY = std::min({ v0.y, v1.y, v2.y }), maxY = std::max({ v0.y, v1.y, v2.y });
            const float so = d.sampleOffset;
            t.x0 = std::max(d.scissor.x0, int(std::floor(std::max(minX - so, -1.0f))));
            t.y0 = std::max(d.scissor.y0, int(std::floor(std::max(minY - so, -1.0f))));
            t.x1 = std::min(d.scissor.x1, int(std::ceil(std::min(maxX - so, 16384.0f))) + 1);
            t.y1 = std::min(d.scissor.y1, int(std::ceil(std::min(maxY - so, 16384.0f))) + 1);
            return t.x0 < t.x1 && t.y0 < t.y1;
        }

        float BlendFactor(uint32_t f, const float src[4], const float dst[4], const float k[4], int i)
        {
            switch (f)
            {
            case 0: return 0.0f;
            case 1: return 1.0f;
            case 4: return src[i];
            case 5: return 1.0f - src[i];
            case 6: return src[3];
            case 7: return 1.0f - src[3];
            case 8: return dst[i];
            case 9: return 1.0f - dst[i];
            case 10: return dst[3];
            case 11: return 1.0f - dst[3];
            case 12: return k[i];
            case 13: return 1.0f - k[i];
            case 14: return k[3];
            case 15: return 1.0f - k[3];
            case 16: return i == 3 ? 1.0f : std::min(src[3], 1.0f - dst[3]);
            default: return 1.0f;
            }
        }

        float BlendOp(uint32_t op, float s, float d)
        {
            switch (op)
            {
            case 1: return s - d;
            case 2: return std::min(s, d);
            case 3: return std::max(s, d);
            case 4: return d - s;
            default: return s + d;
            }
        }

        void Blend(uint32_t control, const float src[4], const float dst[4], const float k[4], float out[4])
        {
            const uint32_t cs = control & 0x1F, cop = (control >> 5) & 7, cd = (control >> 8) & 0x1F;
            const uint32_t as = (control >> 16) & 0x1F, aop = (control >> 21) & 7, ad = (control >> 24) & 0x1F;
            for (int i = 0; i < 3; i++)
            {
                const float s = cop >= 2 && cop <= 3 ? src[i] : src[i] * BlendFactor(cs, src, dst, k, i);
                const float dd = cop >= 2 && cop <= 3 ? dst[i] : dst[i] * BlendFactor(cd, src, dst, k, i);
                out[i] = BlendOp(cop, s, dd);
            }
            const float s = aop >= 2 && aop <= 3 ? src[3] : src[3] * BlendFactor(as, src, dst, k, 3);
            const float dd = aop >= 2 && aop <= 3 ? dst[3] : dst[3] * BlendFactor(ad, src, dst, k, 3);
            out[3] = BlendOp(aop, s, dd);
        }

        // Depth and stencil test for one pixel; updates the buffer. Returns whether the pixel passes.
        bool DepthStencil(const DrawData& d, uint32_t x, uint32_t y, float zf, bool front)
        {
            uint32_t sx, sy;
            SamplePosition(d.msaa, x, y, 0, sx, sy);
            uint8_t* p = d.depth.At(sx, sy);
            const uint32_t stored = LE32(p);
            uint32_t depth = stored >> 8, stencil = stored & 0xFF;
            const uint32_t z = EncodeDepth(zf, d.depthFloat);
            const DrawData::StencilFace& f = d.face[(d.backStencil && !front) ? 1 : 0];

            bool pass = true;
            uint32_t newStencil = stencil;
            if (d.stencil && !CompareFunc(f.func, f.ref & f.mask, stencil & f.mask))
            {
                newStencil = StencilOp(f.fail, stencil, f.ref);
                pass = false;
            }
            else if (d.zEnable && !CompareFunc(d.zFunc, z, depth))
            {
                if (d.stencil)
                    newStencil = StencilOp(f.zFail, stencil, f.ref);
                pass = false;
            }
            else
            {
                if (d.stencil)
                    newStencil = StencilOp(f.zPass, stencil, f.ref);
                if (d.zEnable && d.zWrite)
                    depth = z;
            }
            newStencil = (newStencil & f.writeMask) | (stencil & ~f.writeMask & 0xFF);
            const uint32_t value = (depth << 8) | (newStencil & 0xFF);
            if (value != stored)
            {
                for (uint32_t s = 0; s < d.samples; s++)
                {
                    SamplePosition(d.msaa, x, y, s, sx, sy);
                    PutLE32(d.depth.At(sx, sy), value);
                }
            }
            return pass;
        }

        void WriteColor(const DrawData& d, uint32_t target, uint32_t x, uint32_t y, const float in[4])
        {
            const DrawData::Target& t = d.rt[target];
            float src[4];
            for (int i = 0; i < 4; i++)
                src[i] = in[i] * t.expScale;
            if (IsFixedColor(t.format))
                for (float& v : src)
                    v = Saturate(v);

            uint32_t sx, sy;
            SamplePosition(d.msaa, x, y, 0, sx, sy);
            float out[4];
            const bool readDest = t.blending || t.mask != 0xF;
            float dst[4] = {};
            if (readDest)
                DecodeColor(t.format, t.surface.At(sx, sy), dst);
            if (t.blending)
                Blend(t.blend, src, dst, d.blendConstant, out);
            else
                std::memcpy(out, src, sizeof(out));
            for (int i = 0; i < 4; i++)
                if (!(t.mask & (1u << i)))
                    out[i] = dst[i];

            uint8_t encoded[8];
            EncodeColor(t.format, out, encoded);
            for (uint32_t s = 0; s < d.samples; s++)
            {
                SamplePosition(d.msaa, x, y, s, sx, sy);
                std::memcpy(t.surface.At(sx, sy), encoded, t.surface.bytes);
            }
        }

        thread_local ShaderState t_state;

        uint32_t RasterizeBand(const DrawData& d, const std::vector<Triangle>& tris, int bandY0, int bandY1)
        {
            ShaderState& st = t_state;
            uint32_t written = 0;
            const float so = d.sampleOffset;
            for (const Triangle& t : tris)
            {
                const int y0 = std::max(t.y0, bandY0), y1 = std::min(t.y1, bandY1);
                if (y0 >= y1)
                    continue;
                for (int y = y0; y < y1; y++)
                {
                    const float py = float(y) + so;
                    const float px0 = float(t.x0) + so;
                    // Edge functions at the row start, then stepped by a[i] per pixel.
                    float rowE[3];
                    for (int i = 0; i < 3; i++)
                        rowE[i] = t.a[i] * px0 + t.b[i] * py + t.c[i];
                    for (int x = t.x0; x < t.x1; x++)
                    {
                        const float step = float(x - t.x0);
                        float e[3];
                        bool inside = true;
                        for (int i = 0; i < 3 && inside; i++)
                        {
                            e[i] = rowE[i] + t.a[i] * step;
                            inside = e[i] > 0.0f || (e[i] == 0.0f && t.topLeft[i]);
                        }
                        if (!inside)
                            continue;
                        const float b0 = e[0] * t.invArea, b1 = e[1] * t.invArea, b2 = e[2] * t.invArea;
                        float z = b0 * t.v[0].z + b1 * t.v[1].z + b2 * t.v[2].z;
                        z = std::clamp(z, 0.0f, 1.0f);

                        if (d.earlyZ)
                        {
                            uint32_t sx, sy;
                            SamplePosition(d.msaa, uint32_t(x), uint32_t(y), 0, sx, sy);
                            if (!CompareFunc(d.zFunc, EncodeDepth(z, d.depthFloat), LE32(d.depth.At(sx, sy)) >> 8))
                                continue;
                        }

                        float color[4][4] = {};
                        if (d.ps)
                        {
                            ResetState(*d.ps, st);
                            const float w0 = b0 * t.v[0].invW, w1 = b1 * t.v[1].invW, w2 = b2 * t.v[2].invW;
                            const float sum = w0 + w1 + w2;
                            const float inv = sum != 0.0f ? 1.0f / sum : 0.0f;
                            const float q0 = w0 * inv, q1 = w1 * inv, q2 = w2 * inv;
                            for (uint32_t p = 0; p < d.params; p++)
                                for (int c = 0; c < 4; c++)
                                    st.r[p][c] = q0 * t.v[0].v->params[p][c] + q1 * t.v[1].v->params[p][c] + q2 * t.v[2].v->params[p][c];
                            if (d.paramGen)
                            {
                                float* g = st.r[d.paramGenReg & 63];
                                g[0] = (float(x) + 0.5f) * (t.front ? 1.0f : -1.0f);
                                g[1] = float(y) + 0.5f;
                                g[2] = g[3] = 0.0f;
                            }
                            RunShader(*d.ps, d.psEnv, st);
                            if (st.killed)
                                continue;
                            for (int i = 0; i < 4; i++)
                                std::memcpy(color[i], st.exports[i], sizeof(color[i]));
                            if (st.exportWritten & (1ull << 61))
                                z = std::clamp(st.exports[61][0], 0.0f, 1.0f);
                        }
                        if (d.alphaTest && !CompareFloat(d.alphaFunc, color[0][3], d.alphaRef))
                            continue;
                        if (d.depthOrStencil && !DepthStencil(d, uint32_t(x), uint32_t(y), z, t.front))
                            continue;
                        for (uint32_t i = 0; i < 4; i++)
                            if (d.rt[i].on)
                                WriteColor(d, i, uint32_t(x), uint32_t(y), color[i]);
                        ++written;
                    }
                }
            }
            return written;
        }

        // Sutherland-Hodgman against W > epsilon, in clip space.
        void ClipNear(const Vertex* in[3], uint32_t params, std::deque<Vertex>& storage, std::vector<const Vertex*>& out)
        {
            constexpr float kEps = 1e-5f;
            out.clear();
            for (int i = 0; i < 3; i++)
            {
                const Vertex* a = in[i];
                const Vertex* b = in[(i + 1) % 3];
                const float da = a->pos[3] - kEps, db = b->pos[3] - kEps;
                if (da > 0.0f)
                    out.push_back(a);
                if ((da > 0.0f) != (db > 0.0f))
                {
                    const float t = da / (da - db);
                    Vertex& v = storage.emplace_back();
                    for (int c = 0; c < 4; c++)
                        v.pos[c] = a->pos[c] + (b->pos[c] - a->pos[c]) * t;
                    v.pointSize = a->pointSize;
                    for (uint32_t p = 0; p < params; p++)
                        for (int c = 0; c < 4; c++)
                            v.params[p][c] = a->params[p][c] + (b->params[p][c] - a->params[p][c]) * t;
                    out.push_back(&v);
                }
            }
        }

        uint32_t FetchIndex(const DrawCall& call, uint32_t i)
        {
            if (call.source == IndexSource::kAuto)
                return i;
            if (call.source == IndexSource::kImmediate)
            {
                if (call.index32)
                    return i < call.immediate.size() ? call.immediate[i] : 0;
                const uint32_t word = i / 2 < call.immediate.size() ? call.immediate[i / 2] : 0;
                return (i & 1) ? word >> 16 : word & 0xFFFF;
            }
            if (call.index32)
                return GpuRead32(call.indexBase + i * 4, call.indexEndian);
            const uint32_t address = call.indexBase + i * 2;
            const uint32_t word = GpuRead32(address & ~3u, call.indexEndian);
            return (address & 2) ? word >> 16 : word & 0xFFFF;
        }
    }

    // ---- Shaders ---------------------------------------------------------------------

    void LoadShaderMicrocode(uint32_t type, const uint32_t* dwords, uint32_t count)
    {
        if (type > 1)
            return;
        uint64_t hash = 0xCBF29CE484222325ull ^ type;
        for (uint32_t i = 0; i < count; i++)
        {
            hash ^= dwords[i];
            hash *= 0x100000001B3ull;
        }
        auto it = g_shaderCache.find(hash);
        std::shared_ptr<const Shader> shader;
        if (it != g_shaderCache.end())
        {
            shader = it->second;
        }
        else
        {
            shader = DecodeShader(ShaderType(type), dwords, count);
            if (g_shaderCache.size() > 8192)
                g_shaderCache.clear();
            g_shaderCache.emplace(hash, shader);
        }
        (type == 0 ? g_vertexShader : g_pixelShader) = shader;
    }

    void ResetPipeline()
    {
        std::fill(g_edram.begin(), g_edram.end(), uint8_t(0));
        g_vertexShader.reset();
        g_pixelShader.reset();
        g_shaderCache.clear();
    }

    // ---- Draw ----------------------------------------------------------------------------

    void Draw(const DrawCall& call)
    {
        const EdramMode mode = EdramMode(g_regs[reg::RB_MODECONTROL] & 7);
        if (mode == EdramMode::kCopy)
        {
            Resolve();
            return;
        }
        if (mode != EdramMode::kColorDepth && mode != EdramMode::kDepth)
            return;
        if (!g_vertexShader || call.indexCount == 0 || call.primitive == PrimitiveType::kNone)
            return;
        g_stats.draws++;

        auto dataOwner = std::make_unique<DrawData>();
        DrawData& d = *dataOwner;
        d.vs = g_vertexShader.get();
        d.ps = g_pixelShader.get();
        LoadConstants(d);

        // ---- Fixed-function state ----
        const uint32_t surfaceInfo = g_regs[reg::RB_SURFACE_INFO];
        const uint32_t pitch = surfaceInfo & 0x3FFF;
        d.msaa = std::min((surfaceInfo >> 16) & 3, 2u);
        d.samples = SampleCount(d.msaa);
        const uint32_t colorInfo[4] = { g_regs[reg::RB_COLOR_INFO], g_regs[reg::RB_COLOR1_INFO], g_regs[reg::RB_COLOR2_INFO], g_regs[reg::RB_COLOR3_INFO] };
        const uint32_t blendControl[4] = { g_regs[reg::RB_BLENDCONTROL0], g_regs[reg::RB_BLENDCONTROL1], g_regs[reg::RB_BLENDCONTROL2], g_regs[reg::RB_BLENDCONTROL3] };
        const uint32_t colorMask = g_regs[reg::RB_COLOR_MASK];
        uint32_t tilesPerRow = 1;
        for (uint32_t i = 0; i < 4; i++)
        {
            DrawData::Target& t = d.rt[i];
            t.format = (colorInfo[i] >> 16) & 0xF;
            t.mask = (colorMask >> (4 * i)) & 0xF;
            t.on = mode == EdramMode::kColorDepth && t.mask != 0 && d.ps && (d.ps->exportMask & (1ull << i));
            t.surface.Init(colorInfo[i] & 0xFFF, pitch, d.msaa, IsColor64(t.format));
            t.blend = blendControl[i];
            t.blending = (t.blend & 0x1FFF1FFF) != 0x00010001;
            t.expScale = std::ldexp(1.0f, SignExtend((colorInfo[i] >> 20) & 0x3F, 6));
            if (i == 0)
                tilesPerRow = t.surface.tilesPerRow;
        }
        const uint32_t depthInfo = g_regs[reg::RB_DEPTH_INFO];
        d.depth.Init(depthInfo & 0xFFF, pitch, d.msaa, false);
        d.depthFloat = (depthInfo >> 16) & 1;
        const uint32_t depthControl = g_regs[reg::RB_DEPTHCONTROL];
        d.stencil = depthControl & 1;
        d.zEnable = (depthControl >> 1) & 1;
        d.zWrite = (depthControl >> 2) & 1;
        d.zFunc = (depthControl >> 4) & 7;
        d.backStencil = (depthControl >> 7) & 1;
        const uint32_t refMask[2] = { g_regs[reg::RB_STENCILREFMASK], g_regs[reg::RB_STENCILREFMASK_BF] };
        for (int f = 0; f < 2; f++)
        {
            const uint32_t shift = f == 0 ? 8 : 20;
            d.face[f] = { refMask[f] & 0xFF, (refMask[f] >> 8) & 0xFF, (refMask[f] >> 16) & 0xFF,
                          (depthControl >> shift) & 7, (depthControl >> (shift + 3)) & 7,
                          (depthControl >> (shift + 6)) & 7, (depthControl >> (shift + 9)) & 7 };
        }
        d.depthOrStencil = d.zEnable || d.stencil;
        const uint32_t colorControl = g_regs[reg::RB_COLORCONTROL];
        d.alphaFunc = colorControl & 7;
        d.alphaTest = (colorControl >> 3) & 1;
        d.alphaRef = RegFloat(reg::RB_ALPHA_REF);
        for (int i = 0; i < 4; i++)
            d.blendConstant[i] = RegFloat(reg::RB_BLEND_RED + i);
        d.earlyZ = d.zEnable && !d.stencil && !d.alphaTest && d.ps && !d.ps->kills &&
                   !(d.ps->exportMask & (1ull << 61));

        d.scissor = ComputeScissor(pitch ? pitch : 1280, MaxRows(tilesPerRow, d.msaa));
        if (d.scissor.x0 >= d.scissor.x1 || d.scissor.y0 >= d.scissor.y1)
            return;
        d.sampleOffset = (g_regs[reg::PA_SU_VTX_CNTL] & 1) ? 0.5f : 0.0f;
        d.paramGen = (g_regs[reg::SQ_PROGRAM_CNTL] >> 18) & 1;
        d.paramGenReg = (g_regs[reg::SQ_CONTEXT_MISC] >> 8) & 0xFF;
        d.params = d.vs->interpolatorCount();

        d.vte = g_regs[reg::PA_CL_VTE_CNTL];
        for (int i = 0; i < 3; i++)
        {
            d.scale[i] = (d.vte & (1u << (2 * i))) ? RegFloat(reg::PA_CL_VPORT_XSCALE + 2 * i) : 1.0f;
            d.offset[i] = (d.vte & (2u << (2 * i))) ? RegFloat(reg::PA_CL_VPORT_XSCALE + 2 * i + 1) : 0.0f;
        }
        const uint32_t modeControl = g_regs[reg::PA_SU_SC_MODE_CNTL];
        if (modeControl & (1u << 16))
        {
            const uint32_t offset = g_regs[reg::PA_SC_WINDOW_OFFSET];
            d.windowOffset[0] = float(SignExtend(offset & 0x7FFF, 15));
            d.windowOffset[1] = float(SignExtend((offset >> 16) & 0x7FFF, 15));
        }
        d.clipEnabled = !((g_regs[reg::PA_CL_CLIP_CNTL] >> 16) & 1);

        // ---- Indices ----
        constexpr uint32_t kRestart = 0xFFFFFFFF;
        const bool restartEnabled = (modeControl >> 21) & 1;
        const uint32_t restartIndex = g_regs[reg::VGT_MULTI_PRIM_IB_RESET_INDX] & (call.index32 ? 0xFFFFFFFF : 0xFFFF);
        const uint32_t indexOffset = g_regs[reg::VGT_INDX_OFFSET];
        std::vector<uint32_t> slots(call.indexCount);
        std::vector<uint32_t> unique;
        std::unordered_map<uint32_t, uint32_t> slotOf;
        const bool identity = call.source == IndexSource::kAuto;
        if (identity)
            unique.reserve(call.indexCount);
        for (uint32_t i = 0; i < call.indexCount; i++)
        {
            const uint32_t raw = FetchIndex(call, i);
            if (restartEnabled && call.source != IndexSource::kAuto && raw == restartIndex)
            {
                slots[i] = kRestart;
                continue;
            }
            const uint32_t index = (raw + indexOffset) & 0xFFFFFF;
            if (identity)
            {
                slots[i] = uint32_t(unique.size());
                unique.push_back(index);
                continue;
            }
            auto [it, inserted] = slotOf.emplace(index, uint32_t(unique.size()));
            if (inserted)
                unique.push_back(index);
            slots[i] = it->second;
        }

        // ---- Vertex shading (parallel) ----
        std::vector<Vertex> vertices(unique.size());
        std::vector<ScreenVertex> screen(unique.size());
        constexpr uint32_t kChunk = 64;
        const uint32_t chunks = uint32_t((unique.size() + kChunk - 1) / kChunk);
        Workers().ParallelFor(chunks, [&](uint32_t chunk)
        {
            ShaderState& st = t_state;
            const size_t end = std::min(unique.size(), size_t(chunk + 1) * kChunk);
            for (size_t i = size_t(chunk) * kChunk; i < end; i++)
            {
                ResetState(*d.vs, st);
                st.r[0][0] = float(unique[i]);
                RunShader(*d.vs, d.vsEnv, st);
                Vertex& v = vertices[i];
                if (st.exportWritten & (1ull << 62))
                    std::memcpy(v.pos, st.exports[62], sizeof(v.pos));
                if (st.exportWritten & (1ull << 63))
                    v.pointSize = st.exports[63][0];
                for (uint32_t p = 0; p < d.params; p++)
                {
                    if (st.exportWritten & (1ull << p))
                        std::memcpy(v.params[p], st.exports[p], sizeof(v.params[p]));
                    else
                        std::memset(v.params[p], 0, sizeof(v.params[p]));
                }
                ProjectVertex(d, v, screen[i]);
            }
        });

        // ---- Primitive assembly ----
        std::vector<Triangle> tris;
        std::deque<Vertex> extraVertices;
        std::deque<ScreenVertex> extraScreen;
        std::vector<const Vertex*> clipped;
        uint32_t primitives = 0;

        auto projected = [&](const Vertex& v) -> const ScreenVertex&
        {
            ScreenVertex& s = extraScreen.emplace_back();
            ProjectVertex(d, v, s);
            return s;
        };
        auto addTriangle = [&](uint32_t i0, uint32_t i1, uint32_t i2, bool cull)
        {
            if (i0 == kRestart || i1 == kRestart || i2 == kRestart)
                return;
            ++primitives;
            const ScreenVertex& a = screen[i0];
            const ScreenVertex& b = screen[i1];
            const ScreenVertex& c = screen[i2];
            Triangle t;
            if (!a.clip && !b.clip && !c.clip)
            {
                if (SetupTriangle(d, a, b, c, cull, t))
                    tris.push_back(t);
                return;
            }
            const Vertex* in[3] = { a.v, b.v, c.v };
            ClipNear(in, d.params, extraVertices, clipped);
            if (clipped.size() < 3)
                return;
            const ScreenVertex& first = projected(*clipped[0]);
            for (size_t k = 1; k + 1 < clipped.size(); k++)
            {
                const ScreenVertex& s1 = projected(*clipped[k]);
                const ScreenVertex& s2 = projected(*clipped[k + 1]);
                if (SetupTriangle(d, first, s1, s2, cull, t))
                    tris.push_back(t);
            }
        };
        // A screen-aligned quad (lines, points): four synthesised corners.
        auto addQuad = [&](const ScreenVertex& base, const Vertex* params, const float (&corners)[4][2])
        {
            const ScreenVertex* q[4];
            for (int k = 0; k < 4; k++)
            {
                ScreenVertex& s = extraScreen.emplace_back(base);
                s.x = corners[k][0];
                s.y = corners[k][1];
                s.v = params;
                s.clip = false;
                q[k] = &s;
            }
            Triangle t;
            if (SetupTriangle(d, *q[0], *q[1], *q[2], false, t))
                tris.push_back(t);
            if (SetupTriangle(d, *q[0], *q[2], *q[3], false, t))
                tris.push_back(t);
        };

        const uint32_t n = call.indexCount;
        switch (call.primitive)
        {
        case PrimitiveType::kTriangleList:
        case PrimitiveType::kTriangleWithWFlags:
            for (uint32_t i = 0; i + 2 < n; i += 3)
                addTriangle(slots[i], slots[i + 1], slots[i + 2], true);
            break;
        case PrimitiveType::kTriangleStrip:
        {
            uint32_t run = 0;
            for (uint32_t i = 0; i < n; i++)
            {
                if (slots[i] == kRestart)
                {
                    run = 0;
                    continue;
                }
                if (++run >= 3)
                {
                    if (run & 1)
                        addTriangle(slots[i - 2], slots[i - 1], slots[i], true);
                    else
                        addTriangle(slots[i - 1], slots[i - 2], slots[i], true);
                }
            }
            break;
        }
        case PrimitiveType::kTriangleFan:
        case PrimitiveType::kPolygon:
        {
            uint32_t start = 0;
            for (uint32_t i = 0; i < n; i++)
            {
                if (slots[i] == kRestart)
                {
                    start = i + 1;
                    continue;
                }
                if (i >= start + 2)
                    addTriangle(slots[start], slots[i - 1], slots[i], true);
            }
            break;
        }
        case PrimitiveType::kQuadList:
            for (uint32_t i = 0; i + 3 < n; i += 4)
            {
                addTriangle(slots[i], slots[i + 1], slots[i + 2], true);
                addTriangle(slots[i], slots[i + 2], slots[i + 3], true);
            }
            break;
        case PrimitiveType::kQuadStrip:
            for (uint32_t i = 0; i + 3 < n; i += 2)
            {
                addTriangle(slots[i], slots[i + 1], slots[i + 3], true);
                addTriangle(slots[i], slots[i + 3], slots[i + 2], true);
            }
            break;
        case PrimitiveType::kRectangleList:
            for (uint32_t i = 0; i + 2 < n; i += 3)
            {
                const uint32_t s[3] = { slots[i], slots[i + 1], slots[i + 2] };
                if (s[0] == kRestart || s[1] == kRestart || s[2] == kRestart)
                    continue;
                const ScreenVertex* v[3] = { &screen[s[0]], &screen[s[1]], &screen[s[2]] };
                if (v[0]->clip || v[1]->clip || v[2]->clip)
                    continue;
                // The longest edge is the diagonal; the fourth corner mirrors the third vertex across it.
                auto dist = [&](int a, int b) { const float dx = v[a]->x - v[b]->x, dy = v[a]->y - v[b]->y; return dx * dx + dy * dy; };
                int corner = 0;
                const float d01 = dist(0, 1), d02 = dist(0, 2), d12 = dist(1, 2);
                if (d01 >= d02 && d01 >= d12) corner = 2;
                else if (d02 >= d01 && d02 >= d12) corner = 1;
                const int e0 = (corner + 1) % 3, e1 = (corner + 2) % 3;
                Vertex& fourth = extraVertices.emplace_back();
                const Vertex& vc = *v[corner]->v;
                const Vertex& va = *v[e0]->v;
                const Vertex& vb = *v[e1]->v;
                for (int c = 0; c < 4; c++)
                    fourth.pos[c] = va.pos[c] + vb.pos[c] - vc.pos[c];
                for (uint32_t p = 0; p < d.params; p++)
                    for (int c = 0; c < 4; c++)
                        fourth.params[p][c] = va.params[p][c] + vb.params[p][c] - vc.params[p][c];
                ScreenVertex& sv = extraScreen.emplace_back();
                sv.x = v[e0]->x + v[e1]->x - v[corner]->x;
                sv.y = v[e0]->y + v[e1]->y - v[corner]->y;
                sv.z = v[e0]->z + v[e1]->z - v[corner]->z;
                sv.invW = v[e0]->invW + v[e1]->invW - v[corner]->invW;
                if (!(sv.invW > 0.0f))
                    sv.invW = v[corner]->invW;
                sv.v = &fourth;
                ++primitives;
                Triangle t;
                if (SetupTriangle(d, *v[corner], *v[e0], *v[e1], false, t))
                    tris.push_back(t);
                if (SetupTriangle(d, *v[e0], sv, *v[e1], false, t))
                    tris.push_back(t);
            }
            break;
        case PrimitiveType::kLineList:
        case PrimitiveType::kLineStrip:
        case PrimitiveType::kLineLoop:
        {
            auto line = [&](uint32_t i0, uint32_t i1)
            {
                if (i0 == kRestart || i1 == kRestart)
                    return;
                const ScreenVertex& a = screen[i0];
                const ScreenVertex& b = screen[i1];
                if (a.clip || b.clip)
                    return;
                ++primitives;
                float dx = b.x - a.x, dy = b.y - a.y;
                const float len = std::sqrt(dx * dx + dy * dy);
                if (!(len > 0.0f))
                    return;
                dx = -dy / len * 0.5f;
                dy = (b.x - a.x) / len * 0.5f;
                const float corners[4][2] = { { a.x + dx, a.y + dy }, { b.x + dx, b.y + dy }, { b.x - dx, b.y - dy }, { a.x - dx, a.y - dy } };
                addQuad(a, a.v, corners);
            };
            const uint32_t step = call.primitive == PrimitiveType::kLineList ? 2 : 1;
            for (uint32_t i = 0; i + 1 < n; i += step)
                line(slots[i], slots[i + 1]);
            if (call.primitive == PrimitiveType::kLineLoop && n > 2)
                line(slots[n - 1], slots[0]);
            break;
        }
        case PrimitiveType::kPointList:
        {
            const uint32_t pointSize = g_regs[reg::PA_SU_POINT_SIZE];
            const float defaultSize = float(pointSize >> 16) / 8.0f;
            for (uint32_t i = 0; i < n; i++)
            {
                if (slots[i] == kRestart)
                    continue;
                const ScreenVertex& p = screen[slots[i]];
                if (p.clip)
                    continue;
                ++primitives;
                const float size = p.v->pointSize > 0.0f ? p.v->pointSize : std::max(defaultSize, 1.0f);
                const float h = size * 0.5f;
                const float corners[4][2] = { { p.x - h, p.y - h }, { p.x + h, p.y - h }, { p.x + h, p.y + h }, { p.x - h, p.y + h } };
                addQuad(p, p.v, corners);
            }
            break;
        }
        default:
            LogOnce("prim" + std::to_string(uint32_t(call.primitive)), "gpu: primitive type 0x%X not supported", uint32_t(call.primitive));
            break;
        }
        g_stats.primitives += primitives;
        if (tris.empty())
            return;

        // ---- Rasterisation (parallel over bands of rows) ----
        constexpr int kBand = 16;
        const int bandStart = d.scissor.y0 / kBand * kBand;
        const uint32_t bands = uint32_t((d.scissor.y1 - bandStart + kBand - 1) / kBand);
        std::atomic<uint64_t> pixels{0};
        Workers().ParallelFor(bands, [&](uint32_t band)
        {
            const int y0 = bandStart + int(band) * kBand;
            pixels += RasterizeBand(d, tris, y0, y0 + kBand);
        });
        g_stats.pixels += pixels;
    }

    // ---- Resolve -------------------------------------------------------------------------

    void Resolve()
    {
        g_stats.resolves++;
        const uint32_t copyControl = g_regs[reg::RB_COPY_CONTROL];
        const uint32_t source = copyControl & 7;
        const uint32_t sampleSelect = (copyControl >> 4) & 7;
        const bool colorClear = (copyControl >> 8) & 1;
        const bool depthClear = (copyControl >> 9) & 1;
        const uint32_t command = (copyControl >> 20) & 3;

        // The rectangle: three float2 vertices from vertex fetch constant 0.
        const uint32_t fc0 = g_regs[reg::SHADER_CONSTANT_FETCH_00_0], fc1 = g_regs[reg::SHADER_CONSTANT_FETCH_00_0 + 1];
        const uint32_t vertexBase = PhysToGuest(fc0 & ~3u);
        float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
        for (uint32_t i = 0; i < 3; i++)
        {
            const float x = AsFloat(GpuRead32(vertexBase + i * 8, fc1 & 3));
            const float y = AsFloat(GpuRead32(vertexBase + i * 8 + 4, fc1 & 3));
            minX = std::min(minX, x); maxX = std::max(maxX, x);
            minY = std::min(minY, y); maxY = std::max(maxY, y);
        }
        if (!std::isfinite(minX) || !std::isfinite(maxX) || !std::isfinite(minY) || !std::isfinite(maxY))
            return;
        Rect r;
        r.x0 = int(std::lround(minX)); r.x1 = int(std::lround(maxX));
        r.y0 = int(std::lround(minY)); r.y1 = int(std::lround(maxY));
        if (g_regs[reg::PA_SU_SC_MODE_CNTL] & (1u << 16))
        {
            const uint32_t offset = g_regs[reg::PA_SC_WINDOW_OFFSET];
            const int ox = SignExtend(offset & 0x7FFF, 15), oy = SignExtend((offset >> 16) & 0x7FFF, 15);
            r.x0 += ox; r.x1 += ox; r.y0 += oy; r.y1 += oy;
        }

        const uint32_t surfaceInfo = g_regs[reg::RB_SURFACE_INFO];
        const uint32_t pitch = surfaceInfo & 0x3FFF;
        const uint32_t msaa = std::min((surfaceInfo >> 16) & 3, 2u);
        const uint32_t samples = SampleCount(msaa);
        const uint32_t colorInfoReg[4] = { reg::RB_COLOR_INFO, reg::RB_COLOR1_INFO, reg::RB_COLOR2_INFO, reg::RB_COLOR3_INFO };

        const bool isDepth = source >= 4;
        const uint32_t info = isDepth ? g_regs[reg::RB_DEPTH_INFO] : g_regs[colorInfoReg[source & 3]];
        const uint32_t format = isDepth ? 0 : (info >> 16) & 0xF;
        Surface surface;
        surface.Init(info & 0xFFF, pitch, msaa, !isDepth && IsColor64(format));
        const Rect scissor = ComputeScissor(pitch ? pitch : 1280, MaxRows(surface.tilesPerRow, msaa));
        r.x0 = std::max(r.x0, scissor.x0); r.y0 = std::max(r.y0, scissor.y0);
        r.x1 = std::min(r.x1, scissor.x1); r.y1 = std::min(r.y1, scissor.y1);
        if (r.x0 >= r.x1 || r.y0 >= r.y1)
            return;

        if (command != 3)
        {
            const uint32_t destBase = PhysToGuest(g_regs[reg::RB_COPY_DEST_BASE]);
            const uint32_t pitchInfo = g_regs[reg::RB_COPY_DEST_PITCH];
            const uint32_t destPitch = std::max(1u, pitchInfo & 0x3FFF);
            const uint32_t destHeight = (pitchInfo >> 16) & 0x3FFF;
            const uint32_t destInfo = g_regs[reg::RB_COPY_DEST_INFO];
            const uint32_t endian = destInfo & 7;
            const uint32_t destFormat = (destInfo >> 7) & 0x3F;
            const float expScale = std::ldexp(1.0f, SignExtend((destInfo >> 16) & 0x3F, 6));
            const bool swapRB = (destInfo >> 24) & 1;
            uint32_t bw, bh, bpb;
            FormatBlockInfo(destFormat, bw, bh, bpb);
            if (bpb == 0 || bw != 1 || bh != 1)
            {
                LogOnce("resolvefmt" + std::to_string(destFormat), "gpu: resolve to texture format %u not supported", destFormat);
            }
            else
            {
                const bool raw = isDepth || (command == 0 && surface.bytes == bpb && sampleSelect < 4);
                const int x1 = std::min(r.x1, int(destPitch));
                const int y1 = destHeight ? std::min(r.y1, int(destHeight)) : r.y1;
                Workers().ParallelFor(uint32_t(std::max(0, y1 - r.y0)), [&](uint32_t row)
                {
                    const uint32_t y = uint32_t(r.y0) + row;
                    for (uint32_t x = uint32_t(r.x0); x < uint32_t(x1); x++)
                    {
                        uint8_t bytes[16] = {};
                        uint32_t sx, sy;
                        if (raw)
                        {
                            SamplePosition(msaa, x, y, std::min(sampleSelect & 3, samples - 1), sx, sy);
                            std::memcpy(bytes, surface.At(sx, sy), surface.bytes);
                            if (swapRB && !isDepth && surface.bytes == 4 && (format == 0 || format == 1))
                                std::swap(bytes[0], bytes[2]);
                        }
                        else
                        {
                            uint32_t first = std::min(sampleSelect, 3u), count = 1;
                            if (sampleSelect == 4) { first = 0; count = 2; }
                            else if (sampleSelect == 5) { first = 2; count = 2; }
                            else if (sampleSelect >= 6) { first = 0; count = 4; }
                            float sum[4] = {};
                            uint32_t used = 0;
                            for (uint32_t s = first; s < first + count; s++)
                            {
                                if (s >= samples)
                                    continue;
                                SamplePosition(msaa, x, y, s, sx, sy);
                                float c[4];
                                DecodeColor(format, surface.At(sx, sy), c);
                                for (int i = 0; i < 4; i++)
                                    sum[i] += c[i];
                                ++used;
                            }
                            if (used == 0)
                            {
                                SamplePosition(msaa, x, y, 0, sx, sy);
                                DecodeColor(format, surface.At(sx, sy), sum);
                                used = 1;
                            }
                            for (float& v : sum)
                                v = v / float(used) * expScale;
                            if (swapRB)
                                std::swap(sum[0], sum[2]);
                            EncodeTexel(destFormat, sum, bytes);
                        }

                        const uint32_t address = destBase + TiledOffset2D(x, y, destPitch, bpb) * bpb;
                        if (bpb >= 4)
                        {
                            if (endian == 4 && bpb == 8) // 8in64
                            {
                                for (int i = 0; i < 8; i++)
                                    g_base[address + i] = bytes[7 - i];
                            }
                            else
                            {
                                for (uint32_t i = 0; i < bpb; i += 4)
                                    GpuWrite32(address + i, LE32(bytes + i), endian & 3);
                            }
                        }
                        else
                        {
                            const uint32_t aligned = address & ~3u;
                            uint32_t word = GpuRead32(aligned, endian & 3);
                            uint8_t w[4];
                            std::memcpy(w, &word, 4);
                            std::memcpy(w + (address & 3), bytes, bpb);
                            std::memcpy(&word, w, 4);
                            GpuWrite32(aligned, word, endian & 3);
                        }
                    }
                });
            }
        }

        auto fill = [&](const Surface& s, uint32_t lo, uint32_t hi)
        {
            Workers().ParallelFor(uint32_t(r.y1 - r.y0), [&](uint32_t row)
            {
                const uint32_t y = uint32_t(r.y0) + row;
                for (uint32_t x = uint32_t(r.x0); x < uint32_t(r.x1); x++)
                {
                    for (uint32_t smp = 0; smp < samples; smp++)
                    {
                        uint32_t sx, sy;
                        SamplePosition(msaa, x, y, smp, sx, sy);
                        uint8_t* p = s.At(sx, sy);
                        PutLE32(p, lo);
                        if (s.bytes == 8)
                            PutLE32(p + 4, hi);
                    }
                }
            });
        };
        if (colorClear && !isDepth)
        {
            if (surface.bytes == 8)
                fill(surface, g_regs[reg::RB_COLOR_CLEAR_LO], g_regs[reg::RB_COLOR_CLEAR]);
            else
                fill(surface, g_regs[reg::RB_COLOR_CLEAR], 0);
        }
        if (depthClear)
        {
            Surface depth;
            depth.Init(g_regs[reg::RB_DEPTH_INFO] & 0xFFF, pitch, msaa, false);
            fill(depth, g_regs[reg::RB_DEPTH_CLEAR], 0);
        }
    }

    // ---- Presentation ----------------------------------------------------------------------

    void Swap(uint32_t frontBuffer, uint32_t width, uint32_t height, const std::function<void(Frame&&)>& present)
    {
        if (!present)
            return;
        uint32_t fetch[6];
        std::memcpy(fetch, g_regs + reg::SHADER_CONSTANT_FETCH_00_0, sizeof(fetch));
        TextureInfo t;
        if (!ParseTextureFetch(fetch, t))
        {
            // No usable fetch constant: assume a tiled 8_8_8_8 buffer.
            fetch[0] = 2u | (1u << 31) | (((width + 31) / 32) << 22);
            fetch[1] = 6u | (kEndian8in32 << 6);
            fetch[2] = ((width ? width - 1 : 0) & 0x1FFF) | (((height ? height - 1 : 0) & 0x1FFF) << 13);
            fetch[3] = fetch[4] = 0;
            fetch[5] = 1u << 9;
            ParseTextureFetch(fetch, t);
        }
        if (frontBuffer)
            t.base = PhysToGuest(frontBuffer);
        if (width == 0 || height == 0 || width > 8192 || height > 8192)
        {
            width = t.width;
            height = t.height;
        }
        width = std::min(width, t.pitchBlocks * t.blockW);
        t.width = width;
        t.height = height;
        for (int i = 0; i < 4; i++)
            t.sign[i] = 0;
        t.integer = false;

        // ACME_SWAP_RB=1: show red and blue exchanged, for a front buffer
        // stored in the opposite channel order (docs/CHECKLIST.md 2.8).
        static const bool swapRB = [] { const char* v = std::getenv("ACME_SWAP_RB"); return v && v[0] == '1'; }();
        Frame frame;
        frame.width = width;
        frame.height = height;
        frame.pixels.resize(size_t(width) * height);
        Workers().ParallelFor(height, [&](uint32_t y)
        {
            uint32_t* row = frame.pixels.data() + size_t(y) * width;
            for (uint32_t x = 0; x < width; x++)
            {
                float c[4];
                LoadTexel(t, x, y, 0, c);
                if (swapRB)
                    std::swap(c[0], c[2]);
                row[x] = PackUnorm(c[0], 8) | (PackUnorm(c[1], 8) << 8) | (PackUnorm(c[2], 8) << 16) | 0xFF000000u;
            }
        });
        present(std::move(frame));
    }
}
