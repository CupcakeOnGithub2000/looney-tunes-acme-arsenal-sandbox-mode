#pragma once
// Texture fetch constants, tiled addressing, texel formats and sampling.
#include <cstdint>

namespace acme::gpu
{
    struct TextureInfo
    {
        bool valid = false;
        uint32_t format = 0, endian = 0;
        uint32_t dimension = 1;        // 0 = 1D, 1 = 2D (or stacked), 2 = 3D, 3 = cube
        uint32_t base = 0;             // guest address of the base level
        uint32_t width = 1, height = 1, depth = 1;
        bool tiled = false, stacked = false;
        uint32_t blockW = 1, blockH = 1, bytesPerBlock = 4;
        uint32_t pitchBlocks = 0;      // row pitch, in blocks
        uint32_t rowsBlocks = 0;       // rows per slice, in blocks
        uint32_t sliceBytes = 0;
        uint32_t offsetX = 0, offsetY = 0; // packed-mip position of the base level, in blocks
        uint8_t sign[4] = {};          // 0 unsigned, 1 signed, 2 unsigned biased (2x-1), 3 gamma
        uint8_t clamp[3] = {};         // ClampMode per axis
        uint8_t swizzle[4] = { 0, 1, 2, 3 }; // 0-3 = x..w, 4 = 0, 5 = 1
        bool integer = false;          // num_format: integer instead of normalised
        float expScale = 1.0f;         // 2^exp_adjust
        uint8_t magFilter = 0, minFilter = 0; // 0 point, 1 linear
        uint8_t borderColor = 0;
    };

    // fetch = the six dwords of a texture fetch constant (register order).
    bool ParseTextureFetch(const uint32_t fetch[6], TextureInfo& out);

    // Block index of (x, y) in a tiled surface whose row pitch is
    // `pitchBlocks` blocks of `bytesPerBlock` bytes (XGAddress2DTiledOffset).
    uint32_t TiledOffset2D(uint32_t x, uint32_t y, uint32_t pitchBlocks, uint32_t bytesPerBlock);

    void FormatBlockInfo(uint32_t format, uint32_t& blockW, uint32_t& blockH, uint32_t& bytesPerBlock);

    // Components x, y, z, w of texel (x, y) of `slice`: sign-converted, before
    // the fetch constant's swizzle. Coordinates must be in range.
    void LoadTexel(const TextureInfo& t, uint32_t x, uint32_t y, uint32_t slice, float out[4]);

    struct SampleOptions
    {
        bool linear = false;
        bool unnormalized = false;
        float offset[3] = {};  // texels
        uint32_t dimension = 1;
    };
    // A filtered, addressed, swizzled and exponent-adjusted sample.
    void SampleTexture(const TextureInfo& t, const float coord[3], const SampleOptions& options, float out[4]);

    // Encodes x, y, z, w into one texel of `format` as little-endian bytes
    // (before the endian swap). Returns false for formats resolves cannot write.
    bool EncodeTexel(uint32_t format, const float value[4], uint8_t* out);
}
