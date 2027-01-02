#pragma once
// Xenos shader microcode: decoder and interpreter.
//
// A shader is a control-flow program (48-bit instructions packed two per
// three dwords) whose exec instructions run short sequences of 96-bit ALU
// or fetch instructions. ALU instructions pair a vector op (4 lanes) with a
// scalar op; both read their sources before either writes. Registers:
// 64 temporaries r0-r63, float constants c0-c255 per stage, bool and loop
// constants, the predicate, a0 (address), aL (loop index) and exports
// (vertex: 0-15 interpolators, 62 position, 63 point size; pixel: 0-3
// colour targets, 61 depth).
#include "runtime/gpu/texture.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace acme::gpu
{
    enum class ShaderType : uint32_t { kVertex = 0, kPixel = 1 };

    struct AluSource
    {
        uint8_t reg = 0;      // temp: bits 0-5 index, 6 aL-relative, 7 abs; constant: index 0-255
        bool temp = false;
        bool negate = false;
        bool relative = false; // constant: a0/aL relative
        uint8_t comps[4] = { 0, 1, 2, 3 };
    };

    struct AluInstr
    {
        uint8_t vectorOp = 0, scalarOp = 0;
        uint8_t vectorDest = 0, scalarDest = 0;
        bool vectorDestRel = false, scalarDestRel = false, exportData = false;
        uint8_t vectorMask = 0, scalarMask = 0;
        bool vectorClamp = false, scalarClamp = false, absConstants = false;
        bool predicated = false, predCondition = false, addressAbsolute = false;
        uint8_t vectorOperands = 0, scalarOperands = 0;
        AluSource src[3];
        uint8_t scalarA = 3, scalarB = 0; // components of src3 used by scalar ops
        // Scalar ops 42-47 (const op temp):
        uint8_t scalarTempReg = 0;
        bool scalarConstRelative = false;
    };

    struct FetchInstr
    {
        uint8_t opcode = 0;   // 0 vertex fetch, 1 texture fetch, 16+ texture queries / setters
        uint8_t srcReg = 0, dstReg = 0;
        bool srcRel = false, dstRel = false;
        uint8_t dstSwizzle[4] = { 0, 1, 2, 3 }; // 0-3 = x..w, 4 = 0, 5 = 1, 7 = keep
        bool predicated = false, predCondition = false;
        // Vertex fetch
        uint8_t slot = 0;     // vertex fetch constant 0-95
        uint8_t srcComp = 0;
        uint8_t format = 0;
        bool isSigned = false, isInteger = false, rounded = false, mini = false;
        float expScale = 1.0f;
        uint32_t stride = 0;  // dwords
        int32_t offset = 0;   // dwords
        // Texture fetch
        uint8_t texture = 0;  // texture fetch constant 0-31
        uint8_t srcComps[3] = { 0, 1, 2 };
        bool unnormalized = false;
        uint8_t magFilter = 3, minFilter = 3; // 3 = from the fetch constant
        uint8_t dimension = 1;
        float texOffset[3] = {};
    };

    enum CfOpcode : uint8_t
    {
        kCfNop = 0, kCfExec = 1, kCfExecEnd = 2, kCfCondExec = 3, kCfCondExecEnd = 4, kCfCondExecPred = 5,
        kCfCondExecPredEnd = 6, kCfLoopStart = 7, kCfLoopEnd = 8, kCfCondCall = 9, kCfReturn = 10,
        kCfCondJmp = 11, kCfAlloc = 12, kCfCondExecPredClean = 13, kCfCondExecPredCleanEnd = 14,
        kCfMarkVsFetchDone = 15,
    };

    struct ExecSlot
    {
        bool fetch;
        uint32_t index; // into Shader::alu or Shader::fetch
    };

    struct CfInstr
    {
        uint8_t opcode = kCfNop;
        uint32_t address = 0;
        uint32_t firstSlot = 0, slotCount = 0; // into Shader::slots (exec)
        uint8_t boolAddress = 0;
        bool condition = false;
        bool unconditional = false, predicated = false; // call / jump
        uint8_t loopId = 0;
        bool predicatedBreak = false;
    };

    struct Shader
    {
        ShaderType type = ShaderType::kVertex;
        std::vector<CfInstr> cf;
        std::vector<ExecSlot> slots;
        std::vector<AluInstr> alu;
        std::vector<FetchInstr> fetch;
        uint32_t registerCount = 0;   // temporaries to clear before running
        uint64_t exportMask = 0;      // exports the shader can write
        uint32_t textureMask = 0;     // texture fetch constants sampled
        bool kills = false;           // pixel shader may discard
        uint32_t interpolatorCount() const
        {
            uint32_t n = 0;
            for (uint32_t i = 0; i < 16; i++)
                if (exportMask & (1ull << i))
                    n = i + 1;
            return n;
        }
    };

    std::shared_ptr<const Shader> DecodeShader(ShaderType type, const uint32_t* words, uint32_t count);

    struct ShaderEnv
    {
        const float (*constants)[4] = nullptr;    // 256 float4 of this stage
        const uint32_t* boolConstants = nullptr;  // 8 dwords
        const uint32_t* loopConstants = nullptr;  // 32 dwords
        const uint32_t* fetchConstants = nullptr; // 192 dwords (vertex fetch)
        const TextureInfo* textures = nullptr;    // 32, parsed for this draw
    };

    struct ShaderState
    {
        float r[64][4];
        float exports[64][4];
        uint64_t exportWritten = 0;
        float ps = 0.0f;
        bool pred = false;
        bool killed = false;
        int32_t a0 = 0, aL = 0;
        int32_t vfetchIndex = 0;
        uint32_t vfetchStride = 0;
    };

    // Clears the state's temporaries (up to shader.registerCount) and flags.
    void ResetState(const Shader& shader, ShaderState& state);
    void RunShader(const Shader& shader, const ShaderEnv& env, ShaderState& state);
}
