#include "runtime/gpu/texture.h"
#include "runtime/gpu/formats.h"
#include "runtime/gpu/gpu_internal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace acme::gpu
{
    namespace
    {
        uint32_t Log2Ceil(uint32_t v)
        {
            uint32_t n = 0;
            while ((1u << n) < v)
                ++n;
            return n;
        }

        uint32_t AlignUp(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }

        // Raw decoded components. Either floats, or integers of a given width
        // that still need the sign / normalisation conversion.
        struct RawTexel
        {
            bool isFloat = false;
            float f[4] = { 0, 0, 0, 1 };
            uint32_t v[4] = {};
            uint8_t bits[4] = {}; // 0 = component absent
        };

        void SetInt(RawTexel& t, int i, uint32_t value, uint8_t bits)
        {
            t.v[i] = value;
            t.bits[i] = bits;
        }

        void Expand565(uint32_t c, uint32_t rgb[3])
        {
            const uint32_t r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
            rgb[0] = (r << 3) | (r >> 2);
            rgb[1] = (g << 2) | (g >> 4);
            rgb[2] = (b << 3) | (b >> 2);
        }

        // BC1 colour block: writes RGBA8.
        void DecodeColorBlock(const uint8_t* b, uint32_t sx, uint32_t sy, bool alwaysFourColors, uint32_t out[4])
        {
            const uint32_t c0 = b[0] | (b[1] << 8), c1 = b[2] | (b[3] << 8);
            const uint32_t indices = b[4] | (b[5] << 8) | (b[6] << 16) | (uint32_t(b[7]) << 24);
            const uint32_t index = (indices >> (2 * (sy * 4 + sx))) & 3;
            uint32_t p0[3], p1[3];
            Expand565(c0, p0);
            Expand565(c1, p1);
            out[3] = 255;
            for (int i = 0; i < 3; i++)
            {
                switch (index)
                {
                case 0: out[i] = p0[i]; break;
                case 1: out[i] = p1[i]; break;
                case 2: out[i] = (c0 > c1 || alwaysFourColors) ? (2 * p0[i] + p1[i]) / 3 : (p0[i] + p1[i]) / 2; break;
                default: out[i] = (c0 > c1 || alwaysFourColors) ? (p0[i] + 2 * p1[i]) / 3 : 0; break;
                }
            }
            if (index == 3 && !(c0 > c1 || alwaysFourColors))
                out[3] = 0;
        }

        // BC4 / DXT5 alpha block: an 8-bit value.
        uint32_t DecodeAlphaBlock(const uint8_t* b, uint32_t sx, uint32_t sy)
        {
            const uint32_t a0 = b[0], a1 = b[1];
            uint64_t bits = 0;
            for (int i = 0; i < 6; i++)
                bits |= uint64_t(b[2 + i]) << (8 * i);
            const uint32_t index = uint32_t(bits >> (3 * (sy * 4 + sx))) & 7;
            if (index == 0) return a0;
            if (index == 1) return a1;
            if (a0 > a1)
                return ((8 - index) * a0 + (index - 1) * a1) / 7;
            if (index == 6) return 0;
            if (index == 7) return 255;
            return ((6 - index) * a0 + (index - 1) * a1) / 5;
        }

        uint32_t DecodeExplicitAlpha(const uint8_t* b, uint32_t sx, uint32_t sy)
        {
            const uint32_t i = sy * 4 + sx;
            return ((b[i / 2] >> (4 * (i & 1))) & 15) * 17;
        }

        RawTexel DecodeBlock(uint32_t format, const uint8_t* b, uint32_t sx, uint32_t sy)
        {
            RawTexel t;
            auto u16 = [b](int o) { return uint32_t(b[o] | (b[o + 1] << 8)); };
            auto u32 = [b](int o) { return uint32_t(b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (uint32_t(b[o + 3]) << 24)); };
            auto f32 = [b](int o) { float f; std::memcpy(&f, b + o, 4); return f; };
            switch (format)
            {
            case 2: case 8: case 9: // k_8, k_8_A, k_8_B
                SetInt(t, 0, b[0], 8);
                break;
            case 3: { const uint32_t v = u16(0); SetInt(t, 0, v & 31, 5); SetInt(t, 1, (v >> 5) & 31, 5); SetInt(t, 2, (v >> 10) & 31, 5); SetInt(t, 3, v >> 15, 1); break; }
            case 4: { const uint32_t v = u16(0); SetInt(t, 0, v & 31, 5); SetInt(t, 1, (v >> 5) & 63, 6); SetInt(t, 2, (v >> 11) & 31, 5); break; }
            case 5: { const uint32_t v = u16(0); SetInt(t, 0, v & 31, 5); SetInt(t, 1, (v >> 5) & 31, 5); SetInt(t, 2, (v >> 10) & 63, 6); break; }
            case 6: case 14: case 50: case 62: // k_8_8_8_8 and variants
                for (int i = 0; i < 4; i++)
                    SetInt(t, i, b[i], 8);
                break;
            case 7: case 54: { const uint32_t v = u32(0); SetInt(t, 0, v & 1023, 10); SetInt(t, 1, (v >> 10) & 1023, 10); SetInt(t, 2, (v >> 20) & 1023, 10); SetInt(t, 3, v >> 30, 2); break; }
            case 10: SetInt(t, 0, b[0], 8); SetInt(t, 1, b[1], 8); break;
            case 15: { const uint32_t v = u16(0); for (int i = 0; i < 4; i++) SetInt(t, i, (v >> (4 * i)) & 15, 4); break; }
            case 16: case 55: { const uint32_t v = u32(0); SetInt(t, 0, v & 2047, 11); SetInt(t, 1, (v >> 11) & 2047, 11); SetInt(t, 2, v >> 22, 10); break; }
            case 17: case 56: { const uint32_t v = u32(0); SetInt(t, 0, v & 1023, 10); SetInt(t, 1, (v >> 10) & 2047, 11); SetInt(t, 2, v >> 21, 11); break; }
            case 13: case 25: case 28: SetInt(t, 0, u16(0), 16); SetInt(t, 1, u16(2), 16); break;
            case 24: case 27: SetInt(t, 0, u16(0), 16); break;
            case 21: case 26: case 29: for (int i = 0; i < 4; i++) SetInt(t, i, u16(2 * i), 16); break;
            case 30: t.isFloat = true; t.f[0] = HalfToFloat(uint16_t(u16(0))); t.f[1] = t.f[2] = 0; break;
            case 31: t.isFloat = true; t.f[0] = HalfToFloat(uint16_t(u16(0))); t.f[1] = HalfToFloat(uint16_t(u16(2))); t.f[2] = 0; break;
            case 32: t.isFloat = true; for (int i = 0; i < 4; i++) t.f[i] = HalfToFloat(uint16_t(u16(2 * i))); break;
            case 33: SetInt(t, 0, u32(0), 32); break;
            case 34: SetInt(t, 0, u32(0), 32); SetInt(t, 1, u32(4), 32); break;
            case 35: for (int i = 0; i < 4; i++) SetInt(t, i, u32(4 * i), 32); break;
            case 36: t.isFloat = true; t.f[0] = f32(0); t.f[1] = t.f[2] = 0; break;
            case 37: t.isFloat = true; t.f[0] = f32(0); t.f[1] = f32(4); t.f[2] = 0; break;
            case 38: t.isFloat = true; for (int i = 0; i < 4; i++) t.f[i] = f32(4 * i); break;
            case 57: t.isFloat = true; for (int i = 0; i < 3; i++) t.f[i] = f32(4 * i); break;
            case 22: { const uint32_t v = u32(0); SetInt(t, 0, v >> 8, 24); SetInt(t, 1, v & 0xFF, 8); break; }
            case 23: { const uint32_t v = u32(0); t.isFloat = true; t.f[0] = Float20e4ToFloat(v >> 8); t.f[1] = float(v & 0xFF); t.f[2] = 0; break; }
            case 63: { const uint32_t v = u32(0); t.isFloat = true; t.f[0] = Float7e3ToFloat(v); t.f[1] = Float7e3ToFloat(v >> 10); t.f[2] = Float7e3ToFloat(v >> 20); t.f[3] = float(v >> 30) / 3.0f; break; }
            case 18: case 51: { uint32_t c[4]; DecodeColorBlock(b, sx, sy, false, c); for (int i = 0; i < 4; i++) SetInt(t, i, c[i], 8); break; }
            case 19: case 52: { uint32_t c[4]; DecodeColorBlock(b + 8, sx, sy, true, c); c[3] = DecodeExplicitAlpha(b, sx, sy); for (int i = 0; i < 4; i++) SetInt(t, i, c[i], 8); break; }
            case 20: case 53: { uint32_t c[4]; DecodeColorBlock(b + 8, sx, sy, true, c); c[3] = DecodeAlphaBlock(b, sx, sy); for (int i = 0; i < 4; i++) SetInt(t, i, c[i], 8); break; }
            case 49: SetInt(t, 0, DecodeAlphaBlock(b, sx, sy), 8); SetInt(t, 1, DecodeAlphaBlock(b + 8, sx, sy), 8); break;
            case 58: case 61: SetInt(t, 0, DecodeExplicitAlpha(b, sx, sy), 8); break;
            case 59: SetInt(t, 0, DecodeAlphaBlock(b, sx, sy), 8); break;
            case 60: // CTX1: two 8:8 endpoints, 2-bit indices
            {
                const uint32_t index = (u32(4) >> (2 * (sy * 4 + sx))) & 3;
                for (int i = 0; i < 2; i++)
                {
                    const uint32_t e0 = b[i], e1 = b[2 + i];
                    const uint32_t value = index == 0 ? e0 : index == 1 ? e1 : index == 2 ? (2 * e0 + e1) / 3 : (e0 + 2 * e1) / 3;
                    SetInt(t, i, value, 8);
                }
                break;
            }
            default:
                break; // YUV, 1-bit and MPEG formats: not decoded (reads as zero)
            }
            return t;
        }

        int Address(int i, int size, uint32_t mode)
        {
            if (size <= 1)
                return (mode >= 6 && (i < 0 || i >= size)) ? -1 : 0;
            switch (mode)
            {
            case 0: // repeat
                i %= size;
                return i < 0 ? i + size : i;
            case 1: // mirrored repeat
            {
                int m = i % (2 * size);
                if (m < 0)
                    m += 2 * size;
                return m >= size ? 2 * size - 1 - m : m;
            }
            case 3: case 5: // mirror once, then clamp
                if (i < 0)
                    i = -i - 1;
                return std::min(i, size - 1);
            case 6: // border
                return (i < 0 || i >= size) ? -1 : i;
            case 7: // mirror once, then border
                if (i < 0)
                    i = -i - 1;
                return i >= size ? -1 : i;
            default: // clamp to edge / half way
                return std::clamp(i, 0, size - 1);
            }
        }

        void BorderColor(const TextureInfo& t, float out[4])
        {
            const float v = t.borderColor == 1 ? 1.0f : 0.0f;
            out[0] = out[1] = out[2] = out[3] = v;
        }

        void FetchAddressed(const TextureInfo& t, int x, int y, uint32_t slice, float out[4])
        {
            const int ax = Address(x, int(t.width), t.clamp[0]);
            const int ay = Address(y, int(t.height), t.clamp[1]);
            if (ax < 0 || ay < 0)
            {
                BorderColor(t, out);
                return;
            }
            LoadTexel(t, uint32_t(ax), uint32_t(ay), slice, out);
        }

        void SampleSlice(const TextureInfo& t, float u, float v, uint32_t slice, const SampleOptions& o, float out[4])
        {
            const float tx = (o.unnormalized ? u : u * float(t.width)) + o.offset[0];
            const float ty = (o.unnormalized ? v : v * float(t.height)) + o.offset[1];
            if (!o.linear)
            {
                FetchAddressed(t, int(std::floor(tx)), int(std::floor(ty)), slice, out);
                return;
            }
            const float fx = tx - 0.5f, fy = ty - 0.5f;
            const float x0f = std::floor(fx), y0f = std::floor(fy);
            const float ax = fx - x0f, ay = fy - y0f;
            const int x0 = int(x0f), y0 = int(y0f);
            float c00[4], c10[4], c01[4], c11[4];
            FetchAddressed(t, x0, y0, slice, c00);
            FetchAddressed(t, x0 + 1, y0, slice, c10);
            FetchAddressed(t, x0, y0 + 1, slice, c01);
            FetchAddressed(t, x0 + 1, y0 + 1, slice, c11);
            for (int i = 0; i < 4; i++)
            {
                const float top = c00[i] + (c10[i] - c00[i]) * ax;
                const float bottom = c01[i] + (c11[i] - c01[i]) * ax;
                out[i] = top + (bottom - top) * ay;
            }
        }
    }

    void FormatBlockInfo(uint32_t format, uint32_t& blockW, uint32_t& blockH, uint32_t& bytesPerBlock)
    {
        blockW = blockH = 1;
        switch (format)
        {
        case 2: case 8: case 9:
            bytesPerBlock = 1;
            break;
        case 3: case 4: case 5: case 10: case 15: case 24: case 27: case 30: case 41: case 46: case 47:
            bytesPerBlock = 2;
            break;
        case 6: case 7: case 13: case 14: case 16: case 17: case 22: case 23: case 25: case 28: case 31:
        case 33: case 36: case 39: case 40: case 42: case 50: case 54: case 55: case 56: case 62: case 63:
            bytesPerBlock = 4;
            break;
        case 11: case 12: // 4:2:2 YUV, two texels per dword
            blockW = 2;
            bytesPerBlock = 4;
            break;
        case 21: case 26: case 29: case 32: case 34: case 37:
            bytesPerBlock = 8;
            break;
        case 35: case 38:
            bytesPerBlock = 16;
            break;
        case 57:
            bytesPerBlock = 12;
            break;
        case 18: case 51: case 58: case 59: case 60: case 61:
            blockW = blockH = 4;
            bytesPerBlock = 8;
            break;
        case 19: case 20: case 49: case 52: case 53:
            blockW = blockH = 4;
            bytesPerBlock = 16;
            break;
        default:
            bytesPerBlock = 0;
            break;
        }
    }

    uint32_t TiledOffset2D(uint32_t x, uint32_t y, uint32_t pitchBlocks, uint32_t bytesPerBlock)
    {
        const uint32_t alignedWidth = (pitchBlocks + 31) & ~31u;
        const uint32_t logBpp = (bytesPerBlock >> 2) + ((bytesPerBlock >> 1) >> (bytesPerBlock >> 2));
        const uint32_t macro = ((x >> 5) + (y >> 5) * (alignedWidth >> 5)) << (logBpp + 7);
        const uint32_t micro = ((x & 7) + ((y & 6) << 2)) << logBpp;
        const uint32_t offset = macro + ((micro & ~15u) << 1) + (micro & 15) + ((y & 8) << (3 + logBpp)) + ((y & 1) << 4);
        return (((offset & ~511u) << 3) + ((offset & 448) << 2) + (offset & 63) + ((y & 16) << 7) +
                (((((y & 8) >> 2) + (x >> 3)) & 3) << 6)) >> logBpp;
    }

    bool ParseTextureFetch(const uint32_t f[6], TextureInfo& t)
    {
        t = TextureInfo{};
        for (int i = 0; i < 4; i++)
            t.sign[i] = uint8_t((f[0] >> (2 + 2 * i)) & 3);
        for (int i = 0; i < 3; i++)
            t.clamp[i] = uint8_t((f[0] >> (10 + 3 * i)) & 7);
        uint32_t pitch = ((f[0] >> 22) & 0x1FF) * 32;
        t.tiled = (f[0] >> 31) != 0;
        t.format = f[1] & 0x3F;
        t.endian = (f[1] >> 6) & 3;
        t.stacked = (f[1] >> 10) & 1;
        t.base = PhysToGuest(f[1] & 0xFFFFF000u);
        t.dimension = (f[5] >> 9) & 3;
        switch (t.dimension)
        {
        case 0:
            t.width = (f[2] & 0xFFFFFF) + 1;
            break;
        case 2:
            t.width = (f[2] & 0x7FF) + 1;
            t.height = ((f[2] >> 11) & 0x7FF) + 1;
            t.depth = ((f[2] >> 22) & 0x3FF) + 1;
            break;
        default:
            t.width = (f[2] & 0x1FFF) + 1;
            t.height = ((f[2] >> 13) & 0x1FFF) + 1;
            t.depth = t.dimension == 3 ? 6 : (t.stacked ? ((f[2] >> 26) & 0x3F) + 1 : 1);
            break;
        }
        t.integer = f[3] & 1;
        for (int i = 0; i < 4; i++)
            t.swizzle[i] = uint8_t((f[3] >> (1 + 3 * i)) & 7);
        t.expScale = std::ldexp(1.0f, SignExtend((f[3] >> 13) & 0x3F, 6));
        t.magFilter = uint8_t((f[3] >> 19) & 3);
        t.minFilter = uint8_t((f[3] >> 21) & 3);
        t.borderColor = uint8_t(f[5] & 3);
        const bool packedMips = (f[5] >> 11) & 1;

        FormatBlockInfo(t.format, t.blockW, t.blockH, t.bytesPerBlock);
        if (t.bytesPerBlock == 0)
            return false;
        if (pitch == 0)
            pitch = AlignUp(t.width, 32);
        t.pitchBlocks = AlignUp(pitch, t.blockW) / t.blockW;
        const uint32_t heightBlocks = AlignUp(t.height, t.blockH) / t.blockH;
        if (t.tiled)
        {
            t.pitchBlocks = AlignUp(t.pitchBlocks, 32);
            t.rowsBlocks = AlignUp(heightBlocks, 32);
        }
        else
        {
            t.rowsBlocks = heightBlocks;
        }
        t.sliceBytes = AlignUp(t.pitchBlocks * t.rowsBlocks * t.bytesPerBlock, 4096);

        // Small textures with packed mips keep the base level inside the mip tail.
        if (packedMips && t.dimension != 0)
        {
            const uint32_t lw = Log2Ceil(t.width), lh = Log2Ceil(t.height);
            if (std::max(lw, lh) <= 4)
            {
                if (lw > lh)
                    t.offsetY = 16 / t.blockH;
                else
                    t.offsetX = 16 / t.blockW;
            }
        }
        t.valid = true;
        return true;
    }

    void LoadTexel(const TextureInfo& t, uint32_t x, uint32_t y, uint32_t slice, float out[4])
    {
        const uint32_t bx = x / t.blockW + t.offsetX, by = y / t.blockH + t.offsetY;
        const uint32_t block = t.tiled ? TiledOffset2D(bx, by, t.pitchBlocks, t.bytesPerBlock) : by * t.pitchBlocks + bx;
        const uint32_t address = t.base + slice * t.sliceBytes + block * t.bytesPerBlock;

        uint8_t bytes[16];
        if (t.bytesPerBlock >= 4)
        {
            for (uint32_t i = 0; i < t.bytesPerBlock; i += 4)
            {
                const uint32_t v = GpuRead32(address + i, t.endian);
                std::memcpy(bytes + i, &v, 4);
            }
        }
        else
        {
            const uint32_t v = GpuRead32(address & ~3u, t.endian);
            uint8_t word[4];
            std::memcpy(word, &v, 4);
            std::memcpy(bytes, word + (address & 3), t.bytesPerBlock);
        }

        // Fast path: 8_8_8_8 unsigned normalised, the most common texture format.
        if (t.format == 6 && !t.integer && (t.sign[0] | t.sign[1] | t.sign[2] | t.sign[3]) == 0)
        {
            static const auto kUnorm8 = []
            {
                std::array<float, 256> table{};
                for (int i = 0; i < 256; i++)
                    table[i] = float(i) / 255.0f;
                return table;
            }();
            for (int i = 0; i < 4; i++)
                out[i] = kUnorm8[bytes[i]];
            return;
        }

        const RawTexel raw = DecodeBlock(t.format, bytes, x % t.blockW, y % t.blockH);
        for (int i = 0; i < 4; i++)
        {
            if (raw.isFloat)
            {
                out[i] = raw.f[i];
                continue;
            }
            const uint32_t bits = raw.bits[i];
            if (bits == 0)
            {
                out[i] = i == 3 ? 1.0f : 0.0f;
                continue;
            }
            const uint32_t value = raw.v[i];
            switch (t.sign[i])
            {
            case 1:
                out[i] = t.integer ? float(SignExtend(value, bits)) : UnpackSnorm(value, bits);
                break;
            case 2:
                out[i] = t.integer ? float(value) : UnpackUnorm(value, bits) * 2.0f - 1.0f;
                break;
            case 3:
                out[i] = GammaToLinear(UnpackUnorm(value, bits));
                break;
            default:
                out[i] = t.integer ? float(value) : (bits == 32 ? float(double(value) / 4294967295.0) : UnpackUnorm(value, bits));
                break;
            }
        }
    }

    void SampleTexture(const TextureInfo& t, const float coord[3], const SampleOptions& o, float out[4])
    {
        if (!t.valid)
        {
            out[0] = out[1] = out[2] = out[3] = 0.0f;
            return;
        }
        float texel[4];
        if (t.dimension == 3 || o.dimension == 3)
        {
            // Cube: x, y are face coordinates in [1, 2] (after the shader's cube + mad), z the face.
            const uint32_t face = uint32_t(std::clamp(int(std::lround(coord[2])), 0, 5));
            SampleOptions face2d = o;
            face2d.unnormalized = false;
            SampleSlice(t, coord[0] - 1.0f, coord[1] - 1.0f, std::min(face, t.depth - 1), face2d, texel);
        }
        else if (t.dimension == 2 || t.stacked)
        {
            const float z = o.unnormalized ? coord[2] : coord[2] * float(t.depth);
            const int slice = Address(int(std::floor(z + o.offset[2])), int(t.depth), t.clamp[2]);
            SampleSlice(t, coord[0], coord[1], uint32_t(std::max(slice, 0)), o, texel);
        }
        else if (t.dimension == 0)
        {
            SampleSlice(t, coord[0], 0.0f, 0, o, texel);
        }
        else
        {
            SampleSlice(t, coord[0], coord[1], 0, o, texel);
        }

        for (int i = 0; i < 4; i++)
        {
            const uint32_t s = t.swizzle[i];
            const float v = s < 4 ? texel[s] : (s == 5 ? 1.0f : 0.0f);
            out[i] = v * t.expScale;
        }
    }

    bool EncodeTexel(uint32_t format, const float c[4], uint8_t* out)
    {
        auto put16 = [out](int o, uint32_t v) { out[o] = uint8_t(v); out[o + 1] = uint8_t(v >> 8); };
        auto put32 = [out](int o, uint32_t v) { for (int i = 0; i < 4; i++) out[o + i] = uint8_t(v >> (8 * i)); };
        switch (format)
        {
        case 2: case 8: case 9:
            out[0] = uint8_t(PackUnorm(c[0], 8));
            return true;
        case 3: put16(0, PackUnorm(c[0], 5) | (PackUnorm(c[1], 5) << 5) | (PackUnorm(c[2], 5) << 10) | (PackUnorm(c[3], 1) << 15)); return true;
        case 4: put16(0, PackUnorm(c[0], 5) | (PackUnorm(c[1], 6) << 5) | (PackUnorm(c[2], 5) << 11)); return true;
        case 10: out[0] = uint8_t(PackUnorm(c[0], 8)); out[1] = uint8_t(PackUnorm(c[1], 8)); return true;
        case 15: put16(0, PackUnorm(c[0], 4) | (PackUnorm(c[1], 4) << 4) | (PackUnorm(c[2], 4) << 8) | (PackUnorm(c[3], 4) << 12)); return true;
        case 6: case 14: case 50:
            for (int i = 0; i < 4; i++)
                out[i] = uint8_t(PackUnorm(c[i], 8));
            return true;
        case 62:
            for (int i = 0; i < 3; i++)
                out[i] = uint8_t(PackUnorm(LinearToGamma(c[i]), 8));
            out[3] = uint8_t(PackUnorm(c[3], 8));
            return true;
        case 7: case 54: put32(0, PackUnorm(c[0], 10) | (PackUnorm(c[1], 10) << 10) | (PackUnorm(c[2], 10) << 20) | (PackUnorm(c[3], 2) << 30)); return true;
        case 16: put32(0, PackUnorm(c[0], 11) | (PackUnorm(c[1], 11) << 11) | (PackUnorm(c[2], 10) << 22)); return true;
        case 17: put32(0, PackUnorm(c[0], 10) | (PackUnorm(c[1], 11) << 10) | (PackUnorm(c[2], 11) << 21)); return true;
        case 63: put32(0, FloatTo7e3(c[0]) | (FloatTo7e3(c[1]) << 10) | (FloatTo7e3(c[2]) << 20) | (PackUnorm(c[3], 2) << 30)); return true;
        case 24: case 27: put16(0, PackUnorm(c[0], 16)); return true;
        case 13: case 25: case 28: put16(0, PackUnorm(c[0], 16)); put16(2, PackUnorm(c[1], 16)); return true;
        case 21: case 26: case 29: for (int i = 0; i < 4; i++) put16(2 * i, PackUnorm(c[i], 16)); return true;
        case 30: put16(0, FloatToHalf(c[0])); return true;
        case 31: put16(0, FloatToHalf(c[0])); put16(2, FloatToHalf(c[1])); return true;
        case 32: for (int i = 0; i < 4; i++) put16(2 * i, FloatToHalf(c[i])); return true;
        case 33: put32(0, uint32_t(double(Saturate(c[0])) * 4294967295.0)); return true;
        case 36: put32(0, AsBits(c[0])); return true;
        case 37: put32(0, AsBits(c[0])); put32(4, AsBits(c[1])); return true;
        case 38: for (int i = 0; i < 4; i++) put32(4 * i, AsBits(c[i])); return true;
        case 22: put32(0, (PackUnorm(c[0], 24) << 8) | (uint32_t(std::clamp(c[1], 0.0f, 255.0f)) & 0xFF)); return true;
        case 23: put32(0, (FloatTo20e4(c[0]) << 8) | (uint32_t(std::clamp(c[1], 0.0f, 255.0f)) & 0xFF)); return true;
        default:
            return false;
        }
    }
}
