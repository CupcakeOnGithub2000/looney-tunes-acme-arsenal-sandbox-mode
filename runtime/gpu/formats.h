#pragma once
// Number formats the Xenos GPU uses: half floats, the 7e3 (10-bit) colour
// float, the 20e4 (24-bit) depth float, and fixed-point helpers.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>

namespace acme::gpu
{
    inline float HalfToFloat(uint16_t h)
    {
        const uint32_t sign = uint32_t(h & 0x8000) << 16;
        uint32_t exponent = (h >> 10) & 0x1F;
        uint32_t mantissa = h & 0x3FF;
        if (exponent == 0)
        {
            if (mantissa == 0)
                return std::bit_cast<float>(sign);
            // Denormal: normalise.
            exponent = 1;
            while ((mantissa & 0x400) == 0)
            {
                mantissa <<= 1;
                --exponent;
            }
            mantissa &= 0x3FF;
            return std::bit_cast<float>(sign | ((exponent + 112) << 23) | (mantissa << 13));
        }
        if (exponent == 31)
            return std::bit_cast<float>(sign | 0x7F800000u | (mantissa << 13));
        return std::bit_cast<float>(sign | ((exponent + 112) << 23) | (mantissa << 13));
    }

    inline uint16_t FloatToHalf(float f)
    {
        const uint32_t bits = std::bit_cast<uint32_t>(f);
        const uint32_t sign = (bits >> 16) & 0x8000;
        const uint32_t absBits = bits & 0x7FFFFFFF;
        if (absBits >= 0x7F800000)
            return uint16_t(sign | (absBits > 0x7F800000 ? 0x7E00 : 0x7C00));
        if (absBits >= 0x477FF000) // rounds to above 65504
            return uint16_t(sign | 0x7C00);
        if (absBits < 0x38800000) // half denormal or zero
        {
            if (absBits < 0x33000000)
                return uint16_t(sign);
            // value = mantissa24 * 2^(E-150); a half denormal is h * 2^-24.
            const uint32_t shift = 126 - (absBits >> 23); // 14..24
            const uint32_t mantissa = (absBits & 0x7FFFFF) | 0x800000;
            uint32_t half = mantissa >> shift;
            const uint32_t rest = mantissa & ((1u << shift) - 1);
            const uint32_t halfway = 1u << (shift - 1);
            if (rest > halfway || (rest == halfway && (half & 1)))
                ++half;
            return uint16_t(sign | half);
        }
        uint32_t half = ((absBits - 0x38000000) >> 13);
        const uint32_t rest = absBits & 0x1FFF;
        if (rest > 0x1000 || (rest == 0x1000 && (half & 1)))
            ++half;
        return uint16_t(sign | half);
    }

    // 20e4: 4-bit exponent (bias 15), 20-bit mantissa, no sign. Range [0, 2).
    // The depth format of D24FS8 surfaces.
    inline uint32_t FloatTo20e4(float f)
    {
        if (!(f > 0.0f))
            return 0; // also NaN
        uint32_t bits = std::bit_cast<uint32_t>(f);
        if (bits >= 0x3FFFFFF8u)
            return 0xFFFFFF;
        if (bits < 0x38800000u) // below the smallest normal: denormal
        {
            const uint32_t shift = std::min(uint32_t(113 - (bits >> 23)), 24u);
            bits = (0x800000u | (bits & 0x7FFFFF)) >> shift;
        }
        else
        {
            bits += 0xC8000000u; // exponent bias 127 -> 15
        }
        return ((bits + 3 + ((bits >> 3) & 1)) >> 3) & 0xFFFFFF;
    }

    inline float Float20e4ToFloat(uint32_t v)
    {
        v &= 0xFFFFFF;
        if (v == 0)
            return 0.0f;
        uint32_t mantissa = v & 0xFFFFF;
        uint32_t exponent = v >> 20;
        if (exponent == 0)
        {
            const uint32_t lz = uint32_t(std::countl_zero(mantissa)) - 12; // leading zeros within 20 bits
            exponent = 1 - lz;
            mantissa = (mantissa << (lz + 1)) & 0xFFFFF;
            return std::bit_cast<float>(((exponent + 112 - 1) << 23) | (mantissa << 3));
        }
        return std::bit_cast<float>(((exponent + 112) << 23) | (mantissa << 3));
    }

    // 7e3: 3-bit exponent (bias 3), 7-bit mantissa, no sign. Range [0, 31.875].
    // The colour format of 2_10_10_10_FLOAT render targets.
    inline uint32_t FloatTo7e3(float f)
    {
        if (!(f > 0.0f))
            return 0;
        if (f >= 31.875f)
            return 0x3FF;
        uint32_t bits = std::bit_cast<uint32_t>(f);
        if (bits < 0x3E800000u) // below 0.25: denormal
        {
            const uint32_t shift = std::min(uint32_t(125 - (bits >> 23)), 24u);
            bits = (0x800000u | (bits & 0x7FFFFF)) >> shift;
        }
        else
        {
            bits += 0xC2000000u; // exponent bias 127 -> 3
        }
        return ((bits + 0x7FFF + ((bits >> 16) & 1)) >> 16) & 0x3FF;
    }

    inline float Float7e3ToFloat(uint32_t v)
    {
        v &= 0x3FF;
        if (v == 0)
            return 0.0f;
        uint32_t mantissa = v & 0x7F;
        uint32_t exponent = v >> 7;
        if (exponent == 0)
        {
            const uint32_t lz = uint32_t(std::countl_zero(mantissa)) - 25; // leading zeros within 7 bits
            exponent = 1 - lz;
            mantissa = (mantissa << (lz + 1)) & 0x7F;
            return std::bit_cast<float>(((exponent + 124 - 1) << 23) | (mantissa << 16));
        }
        return std::bit_cast<float>(((exponent + 124) << 23) | (mantissa << 16));
    }

    inline float Saturate(float v) { return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f; } // NaN -> 0

    inline uint32_t PackUnorm(float v, uint32_t bits)
    {
        const float max = float((1u << bits) - 1);
        return uint32_t(Saturate(v) * max + 0.5f);
    }

    inline float UnpackUnorm(uint32_t v, uint32_t bits)
    {
        return bits >= 32 ? float(double(v) / 4294967295.0) : float(v) / float((1u << bits) - 1);
    }

    inline int32_t SignExtend(uint32_t v, uint32_t bits)
    {
        const uint32_t shift = 32 - bits;
        return int32_t(v << shift) >> shift;
    }

    inline float UnpackSnorm(uint32_t v, uint32_t bits)
    {
        return std::max(float(SignExtend(v, bits)) / float((1u << (bits - 1)) - 1), -1.0f);
    }

    inline uint32_t PackSnorm(float v, uint32_t bits)
    {
        const float max = float((1u << (bits - 1)) - 1);
        const float c = std::isnan(v) ? 0.0f : std::clamp(v, -1.0f, 1.0f);
        return uint32_t(int32_t(std::lround(c * max))) & ((1u << bits) - 1);
    }

    // Approximation of the Xbox 360 piecewise-linear gamma curve.
    inline float GammaToLinear(float v) { return std::pow(Saturate(v), 2.2f); }
    inline float LinearToGamma(float v) { return std::pow(Saturate(v), 1.0f / 2.2f); }
}
