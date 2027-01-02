#include "runtime/gpu/shader.h"
#include "runtime/gpu/formats.h"
#include "runtime/gpu/gpu_internal.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>

namespace acme::gpu
{
    namespace
    {
        // Vector op operand counts, by opcode.
        constexpr uint8_t kVectorOperands[32] = {
            2, 2, 2, 2, 2, 2, 2, 2,  // add mul max min seq sgt sge sne
            1, 1, 1, 3, 3, 3, 3, 2,  // frc trunc floor mad cndeq cndge cndgt dp4
            2, 3, 2, 1, 2, 2, 2, 2,  // dp3 dp2add cube max4 setp_eq/ne/gt/ge_push
            2, 2, 2, 2, 2, 2, 0, 0,  // kill_eq/gt/ge/ne dst maxa
        };
        // Scalar op operand counts (ops 42-47 are special: constant op temp).
        constexpr uint8_t kScalarOperands[64] = {
            2, 1, 2, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1,  // adds..floors, exp logc
            1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1,  // log rcpc rcpf rcp rsqc rsqf rsq maxas maxasf subs subs_prev setp_*
            1, 0, 1, 1, 1, 1, 1, 1, 1, 0, 2, 2, 2, 2, 2, 2,  // setp_pop setp_clr setp_rstr kills_* sqrt ? mulsc addsc subsc
            1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  // sin cos retain_prev
        };

        struct CfWord
        {
            uint32_t lo;  // 32 bits
            uint32_t hi;  // 16 bits
        };

        CfWord ReadCf(const uint32_t* words, uint32_t index)
        {
            const uint32_t* w = words + (index / 2) * 3;
            if ((index & 1) == 0)
                return { w[0], w[1] & 0xFFFF };
            return { (w[1] >> 16) | (w[2] << 16), w[2] >> 16 };
        }

        AluInstr DecodeAlu(const uint32_t* w)
        {
            AluInstr a;
            a.vectorDest = uint8_t(w[0] & 0x3F);
            a.vectorDestRel = (w[0] >> 6) & 1;
            a.absConstants = (w[0] >> 7) & 1;
            a.scalarDest = uint8_t((w[0] >> 8) & 0x3F);
            a.scalarDestRel = (w[0] >> 14) & 1;
            a.exportData = (w[0] >> 15) & 1;
            a.vectorMask = uint8_t((w[0] >> 16) & 0xF);
            a.scalarMask = uint8_t((w[0] >> 20) & 0xF);
            a.vectorClamp = (w[0] >> 24) & 1;
            a.scalarClamp = (w[0] >> 25) & 1;
            a.scalarOp = uint8_t((w[0] >> 26) & 0x3F);

            const uint32_t swizzles[3] = { (w[1] >> 16) & 0xFF, (w[1] >> 8) & 0xFF, w[1] & 0xFF };
            const bool negates[3] = { ((w[1] >> 26) & 1) != 0, ((w[1] >> 25) & 1) != 0, ((w[1] >> 24) & 1) != 0 };
            a.predCondition = (w[1] >> 27) & 1;
            a.predicated = (w[1] >> 28) & 1;
            a.addressAbsolute = (w[1] >> 29) & 1;
            const bool constRel[2] = { ((w[1] >> 31) & 1) != 0, ((w[1] >> 30) & 1) != 0 };

            const uint32_t regs[3] = { (w[2] >> 16) & 0xFF, (w[2] >> 8) & 0xFF, w[2] & 0xFF };
            const bool sels[3] = { ((w[2] >> 31) & 1) != 0, ((w[2] >> 30) & 1) != 0, ((w[2] >> 29) & 1) != 0 };
            a.vectorOp = uint8_t((w[2] >> 24) & 0x1F);

            uint32_t constantsSoFar = 0;
            for (int i = 0; i < 3; i++)
            {
                AluSource& s = a.src[i];
                s.reg = uint8_t(regs[i]);
                s.temp = sels[i];
                s.negate = negates[i];
                for (uint32_t c = 0; c < 4; c++)
                    s.comps[c] = uint8_t(((swizzles[i] >> (2 * c)) + c) & 3);
                if (!s.temp)
                {
                    s.relative = constRel[std::min(constantsSoFar, 1u)];
                    if (i < 2)
                        ++constantsSoFar;
                }
            }
            a.scalarA = uint8_t(((swizzles[2] >> 6) + 3) & 3);
            a.scalarB = uint8_t(swizzles[2] & 3);
            a.vectorOperands = kVectorOperands[a.vectorOp];
            a.scalarOperands = kScalarOperands[a.scalarOp];
            a.scalarTempReg = uint8_t((a.scalarOp & 1) | (uint32_t(sels[2]) << 1) | (swizzles[2] & 0x3C));
            a.scalarConstRelative = constRel[0];
            return a;
        }

        FetchInstr DecodeFetch(const uint32_t* w)
        {
            FetchInstr f;
            f.opcode = uint8_t(w[0] & 0x1F);
            f.srcReg = uint8_t((w[0] >> 5) & 0x3F);
            f.srcRel = (w[0] >> 11) & 1;
            f.dstReg = uint8_t((w[0] >> 12) & 0x3F);
            f.dstRel = (w[0] >> 18) & 1;
            for (int i = 0; i < 4; i++)
                f.dstSwizzle[i] = uint8_t((w[1] >> (3 * i)) & 7);
            f.predicated = (w[1] >> 31) & 1;
            f.predCondition = (w[2] >> 31) & 1;
            if (f.opcode == 0)
            {
                f.slot = uint8_t(((w[0] >> 20) & 0x1F) * 3 + ((w[0] >> 25) & 3));
                f.srcComp = uint8_t((w[0] >> 30) & 3);
                f.isSigned = (w[1] >> 12) & 1;
                f.isInteger = (w[1] >> 13) & 1;
                f.rounded = (w[1] >> 15) & 1;
                f.format = uint8_t((w[1] >> 16) & 0x3F);
                f.expScale = std::ldexp(1.0f, SignExtend((w[1] >> 24) & 0x3F, 6));
                f.mini = (w[1] >> 30) & 1;
                f.stride = w[2] & 0xFF;
                f.offset = SignExtend((w[2] >> 8) & 0x7FFFFF, 23);
            }
            else
            {
                f.texture = uint8_t((w[0] >> 20) & 0x1F);
                f.unnormalized = (w[0] >> 25) & 1;
                for (int i = 0; i < 3; i++)
                    f.srcComps[i] = uint8_t((w[0] >> (26 + 2 * i)) & 3);
                f.magFilter = uint8_t((w[1] >> 12) & 3);
                f.minFilter = uint8_t((w[1] >> 14) & 3);
                f.dimension = uint8_t((w[2] >> 14) & 3);
                f.texOffset[0] = float(SignExtend((w[2] >> 16) & 0x1F, 5)) * 0.5f;
                f.texOffset[1] = float(SignExtend((w[2] >> 21) & 0x1F, 5)) * 0.5f;
                f.texOffset[2] = float(SignExtend((w[2] >> 26) & 0x1F, 5)) * 0.5f;
            }
            return f;
        }

        inline float Mul(float a, float b) { return (a == 0.0f || b == 0.0f) ? 0.0f : a * b; } // 0 * anything = 0
        inline float Max(float a, float b) { return a >= b ? a : b; }
        inline float Min(float a, float b) { return a < b ? a : b; }
        inline int32_t ToA0(float v) { return std::clamp(int32_t(std::floor(v + 0.5f)), -256, 255); }
        inline float ClampFlt(float v) { return std::clamp(v, -FLT_MAX, FLT_MAX); }

        inline uint32_t TempIndex(const ShaderState& st, uint8_t reg)
        {
            uint32_t index = reg & 0x3F;
            if (reg & 0x40)
                index = uint32_t(int32_t(index) + st.aL) & 63;
            return index;
        }

        inline const float* ConstPtr(const AluInstr& op, const ShaderEnv& env, const ShaderState& st, uint32_t index, bool relative)
        {
            int32_t i = int32_t(index);
            if (relative)
                i += op.addressAbsolute ? st.a0 : st.aL;
            return env.constants[uint32_t(i) & 0xFF];
        }

        void ReadSource(const AluInstr& op, const AluSource& s, const ShaderEnv& env, const ShaderState& st, float out[4])
        {
            const float* base;
            bool abs;
            if (s.temp)
            {
                base = st.r[TempIndex(st, s.reg)];
                abs = (s.reg & 0x80) != 0;
            }
            else
            {
                base = ConstPtr(op, env, st, s.reg, s.relative);
                abs = op.absConstants;
            }
            for (int i = 0; i < 4; i++)
            {
                float v = base[s.comps[i]];
                if (abs)
                    v = std::fabs(v);
                out[i] = s.negate ? -v : v;
            }
        }

        // The two scalar operands (components a and b of src3).
        void ReadScalarSources(const AluInstr& op, const ShaderEnv& env, const ShaderState& st, float& a, float& b)
        {
            const AluSource& s = op.src[2];
            if (op.scalarOp >= 42 && op.scalarOp <= 47)
            {
                // Constant (src3 index, component a) op temp (encoded register, component b).
                const float* c = ConstPtr(op, env, st, s.reg, op.scalarConstRelative);
                a = c[op.scalarA];
                if (op.absConstants)
                    a = std::fabs(a);
                b = st.r[op.scalarTempReg & 63][op.scalarB];
                if (s.negate)
                {
                    a = -a;
                    b = -b;
                }
                return;
            }
            const float* base;
            bool abs;
            if (s.temp)
            {
                base = st.r[TempIndex(st, s.reg)];
                abs = (s.reg & 0x80) != 0;
            }
            else
            {
                base = ConstPtr(op, env, st, s.reg, s.relative);
                abs = op.absConstants;
            }
            a = base[op.scalarA];
            b = base[op.scalarB];
            if (abs)
            {
                a = std::fabs(a);
                b = std::fabs(b);
            }
            if (s.negate)
            {
                a = -a;
                b = -b;
            }
        }

        void ExecAlu(const AluInstr& op, const ShaderEnv& env, ShaderState& st)
        {
            float v[3][4] = {};
            for (uint32_t i = 0; i < op.vectorOperands; i++)
                ReadSource(op, op.src[i], env, st, v[i]);
            float sa = 0.0f, sb = 0.0f;
            if (op.scalarOperands > 0)
                ReadScalarSources(op, env, st, sa, sb);

            // ---- Vector op ----
            float vr[4] = {};
            bool newPred = st.pred, predChanged = false;
            int32_t newA0 = st.a0;
            const float* a = v[0];
            const float* b = v[1];
            const float* c = v[2];
            switch (op.vectorOp)
            {
            case 0: for (int i = 0; i < 4; i++) vr[i] = a[i] + b[i]; break;
            case 1: for (int i = 0; i < 4; i++) vr[i] = Mul(a[i], b[i]); break;
            case 2: for (int i = 0; i < 4; i++) vr[i] = Max(a[i], b[i]); break;
            case 3: for (int i = 0; i < 4; i++) vr[i] = Min(a[i], b[i]); break;
            case 4: for (int i = 0; i < 4; i++) vr[i] = a[i] == b[i] ? 1.0f : 0.0f; break;
            case 5: for (int i = 0; i < 4; i++) vr[i] = a[i] > b[i] ? 1.0f : 0.0f; break;
            case 6: for (int i = 0; i < 4; i++) vr[i] = a[i] >= b[i] ? 1.0f : 0.0f; break;
            case 7: for (int i = 0; i < 4; i++) vr[i] = a[i] != b[i] ? 1.0f : 0.0f; break;
            case 8: for (int i = 0; i < 4; i++) vr[i] = a[i] - std::floor(a[i]); break;
            case 9: for (int i = 0; i < 4; i++) vr[i] = std::trunc(a[i]); break;
            case 10: for (int i = 0; i < 4; i++) vr[i] = std::floor(a[i]); break;
            case 11: for (int i = 0; i < 4; i++) vr[i] = Mul(a[i], b[i]) + c[i]; break;
            case 12: for (int i = 0; i < 4; i++) vr[i] = a[i] == 0.0f ? b[i] : c[i]; break;
            case 13: for (int i = 0; i < 4; i++) vr[i] = a[i] >= 0.0f ? b[i] : c[i]; break;
            case 14: for (int i = 0; i < 4; i++) vr[i] = a[i] > 0.0f ? b[i] : c[i]; break;
            case 15: { const float d = Mul(a[0], b[0]) + Mul(a[1], b[1]) + Mul(a[2], b[2]) + Mul(a[3], b[3]); vr[0] = vr[1] = vr[2] = vr[3] = d; break; }
            case 16: { const float d = Mul(a[0], b[0]) + Mul(a[1], b[1]) + Mul(a[2], b[2]); vr[0] = vr[1] = vr[2] = vr[3] = d; break; }
            case 17: { const float d = Mul(a[0], b[0]) + Mul(a[1], b[1]) + c[0]; vr[0] = vr[1] = vr[2] = vr[3] = d; break; }
            case 18: // cube: src1 = in.zzxy, src2 = in.yxzz -> (tc, sc, 2*|ma|, face)
            {
                const float x = a[2], y = a[3], z = a[0];
                const float ax = std::fabs(x), ay = std::fabs(y), az = std::fabs(z);
                float sc, tc, ma, face;
                if (az >= ax && az >= ay) { ma = az; face = z < 0 ? 5.0f : 4.0f; sc = z < 0 ? -x : x; tc = -y; }
                else if (ay >= ax) { ma = ay; face = y < 0 ? 3.0f : 2.0f; sc = x; tc = y < 0 ? -z : z; }
                else { ma = ax; face = x < 0 ? 1.0f : 0.0f; sc = x < 0 ? z : -z; tc = -y; }
                vr[0] = tc; vr[1] = sc; vr[2] = 2.0f * ma; vr[3] = face;
                break;
            }
            case 19: { const float m = Max(Max(a[0], a[1]), Max(a[2], a[3])); vr[0] = vr[1] = vr[2] = vr[3] = m; break; }
            case 20: case 21: case 22: case 23: // setp_*_push
            {
                auto test = [&](float x, float y)
                {
                    switch (op.vectorOp)
                    {
                    case 20: return x == 0.0f && y == 0.0f;
                    case 21: return x == 0.0f && y != 0.0f;
                    case 22: return x == 0.0f && y > 0.0f;
                    default: return x == 0.0f && y >= 0.0f;
                    }
                };
                newPred = test(a[3], b[3]);
                predChanged = true;
                const float r = test(a[0], b[0]) ? 0.0f : a[0] + 1.0f;
                vr[0] = vr[1] = vr[2] = vr[3] = r;
                break;
            }
            case 24: case 25: case 26: case 27: // kill_*
            {
                bool kill = false;
                for (int i = 0; i < 4; i++)
                {
                    switch (op.vectorOp)
                    {
                    case 24: kill |= a[i] == b[i]; break;
                    case 25: kill |= a[i] > b[i]; break;
                    case 26: kill |= a[i] >= b[i]; break;
                    default: kill |= a[i] != b[i]; break;
                    }
                }
                if (kill)
                    st.killed = true;
                vr[0] = vr[1] = vr[2] = vr[3] = kill ? 1.0f : 0.0f;
                break;
            }
            case 28: vr[0] = 1.0f; vr[1] = Mul(a[1], b[1]); vr[2] = a[2]; vr[3] = b[3]; break;
            case 29: newA0 = ToA0(a[3]); for (int i = 0; i < 4; i++) vr[i] = Max(a[i], b[i]); break;
            default: break;
            }

            // ---- Scalar op ----
            float sr = 0.0f;
            const float ps = st.ps;
            switch (op.scalarOp)
            {
            case 0: sr = sa + sb; break;
            case 1: sr = sa + ps; break;
            case 2: sr = Mul(sa, sb); break;
            case 3: sr = Mul(sa, ps); break;
            case 4: sr = (ps == -FLT_MAX || !std::isfinite(ps) || !std::isfinite(sb) || sb <= 0.0f) ? -FLT_MAX : Mul(sa, ps); break;
            case 5: sr = Max(sa, sb); break;
            case 6: sr = Min(sa, sb); break;
            case 7: sr = sa == 0.0f ? 1.0f : 0.0f; break;
            case 8: sr = sa > 0.0f ? 1.0f : 0.0f; break;
            case 9: sr = sa >= 0.0f ? 1.0f : 0.0f; break;
            case 10: sr = sa != 0.0f ? 1.0f : 0.0f; break;
            case 11: sr = sa - std::floor(sa); break;
            case 12: sr = std::trunc(sa); break;
            case 13: sr = std::floor(sa); break;
            case 14: sr = std::exp2(sa); break;
            case 15: sr = sa == 1.0f ? 0.0f : ClampFlt(std::log2(sa)); break;
            case 16: sr = sa == 1.0f ? 0.0f : std::log2(sa); break;
            case 17: sr = sa == 1.0f ? 1.0f : ClampFlt(1.0f / sa); break;
            case 18: { sr = sa == 1.0f ? 1.0f : 1.0f / sa; if (std::isinf(sr)) sr = std::copysign(0.0f, sr); break; }
            case 19: sr = sa == 1.0f ? 1.0f : 1.0f / sa; break;
            case 20: sr = sa == 1.0f ? 1.0f : ClampFlt(1.0f / std::sqrt(sa)); break;
            case 21: { sr = sa == 1.0f ? 1.0f : 1.0f / std::sqrt(sa); if (std::isinf(sr)) sr = std::copysign(0.0f, sr); break; }
            case 22: sr = sa == 1.0f ? 1.0f : 1.0f / std::sqrt(sa); break;
            case 23: newA0 = ToA0(sa); sr = Max(sa, sb); break;
            case 24: newA0 = std::clamp(int32_t(std::floor(sa)), -256, 255); sr = Max(sa, sb); break;
            case 25: sr = sa - sb; break;
            case 26: sr = sa - ps; break;
            case 27: newPred = sa == 0.0f; predChanged = true; sr = newPred ? 0.0f : 1.0f; break;
            case 28: newPred = sa != 0.0f; predChanged = true; sr = newPred ? 0.0f : 1.0f; break;
            case 29: newPred = sa > 0.0f; predChanged = true; sr = newPred ? 0.0f : 1.0f; break;
            case 30: newPred = sa >= 0.0f; predChanged = true; sr = newPred ? 0.0f : 1.0f; break;
            case 31: newPred = sa == 1.0f; predChanged = true; sr = sa == 0.0f ? 1.0f : sa; if (newPred) sr = 0.0f; break;
            case 32: newPred = sa - 1.0f <= 0.0f; predChanged = true; sr = newPred ? 0.0f : sa - 1.0f; break;
            case 33: newPred = false; predChanged = true; sr = FLT_MAX; break;
            case 34: newPred = sa == 0.0f; predChanged = true; sr = sa; break;
            case 35: case 36: case 37: case 38: case 39:
            {
                bool kill;
                switch (op.scalarOp)
                {
                case 35: kill = sa == 0.0f; break;
                case 36: kill = sa > 0.0f; break;
                case 37: kill = sa >= 0.0f; break;
                case 38: kill = sa != 0.0f; break;
                default: kill = sa == 1.0f; break;
                }
                if (kill)
                    st.killed = true;
                sr = kill ? 1.0f : 0.0f;
                break;
            }
            case 40: sr = std::sqrt(sa); break;
            case 42: case 43: sr = Mul(sa, sb); break;
            case 44: case 45: sr = sa + sb; break;
            case 46: case 47: sr = sa - sb; break;
            case 48: sr = std::sin(sa); break;
            case 49: sr = std::cos(sa); break;
            case 50: sr = ps; break;
            default: sr = ps; break;
            }

            if (op.vectorClamp)
                for (float& x : vr)
                    x = Saturate(x);
            if (op.scalarClamp)
                sr = Saturate(sr);

            // ---- Write-back ----
            if (op.exportData)
            {
                float* e = st.exports[op.vectorDest & 63];
                const uint32_t both = op.vectorMask & op.scalarMask;
                const uint32_t vectorOnly = op.vectorMask & ~op.scalarMask;
                const uint32_t scalarOnly = op.scalarMask & ~op.vectorMask;
                const uint32_t zeros = op.scalarDestRel ? (0xFu & ~(op.vectorMask | op.scalarMask)) : 0;
                for (int i = 0; i < 4; i++)
                {
                    if (vectorOnly & (1u << i)) e[i] = vr[i];
                    else if (scalarOnly & (1u << i)) e[i] = sr;
                    else if (both & (1u << i)) e[i] = 1.0f;
                    else if (zeros & (1u << i)) e[i] = 0.0f;
                }
                if (op.vectorMask | op.scalarMask | zeros)
                    st.exportWritten |= 1ull << (op.vectorDest & 63);
            }
            else
            {
                if (op.vectorMask)
                {
                    const uint32_t d = op.vectorDestRel ? uint32_t(op.vectorDest + st.aL) & 63 : op.vectorDest;
                    for (int i = 0; i < 4; i++)
                        if (op.vectorMask & (1u << i))
                            st.r[d][i] = vr[i];
                }
                if (op.scalarMask)
                {
                    const uint32_t d = op.scalarDestRel ? uint32_t(op.scalarDest + st.aL) & 63 : op.scalarDest;
                    for (int i = 0; i < 4; i++)
                        if (op.scalarMask & (1u << i))
                            st.r[d][i] = sr;
                }
            }
            st.ps = sr;
            if (predChanged)
                st.pred = newPred;
            st.a0 = newA0;
        }

        uint32_t VertexFormatDwords(uint32_t format)
        {
            switch (format)
            {
            case 26: case 32: case 34: case 37: return 2;
            case 57: return 3;
            case 35: case 38: return 4;
            default: return 1;
            }
        }

        void ExecVertexFetch(const FetchInstr& f, const ShaderEnv& env, ShaderState& st, float out[4])
        {
            if (!f.mini)
            {
                const float iv = st.r[f.srcRel ? uint32_t(f.srcReg + st.aL) & 63 : f.srcReg][f.srcComp];
                st.vfetchIndex = int32_t(f.rounded ? std::floor(iv + 0.5f) : std::floor(iv));
                st.vfetchStride = f.stride;
            }
            const uint32_t* fc = env.fetchConstants + f.slot * 2;
            const uint32_t base = PhysToGuest(fc[0] & ~3u);
            const uint32_t endian = fc[1] & 3;
            const uint32_t address = base + uint32_t((st.vfetchIndex * int32_t(st.vfetchStride) + f.offset) * 4);

            uint32_t d[4] = {};
            const uint32_t n = VertexFormatDwords(f.format);
            for (uint32_t i = 0; i < n; i++)
                d[i] = GpuRead32(address + i * 4, endian);

            out[0] = out[1] = out[2] = 0.0f;
            out[3] = 1.0f;
            auto norm = [&](uint32_t raw, uint32_t bits) -> float
            {
                if (f.isSigned)
                    return f.isInteger ? float(SignExtend(raw, bits)) : UnpackSnorm(raw, bits);
                return f.isInteger ? float(raw) : UnpackUnorm(raw, bits);
            };
            bool isFloat = false;
            switch (f.format)
            {
            case 6: for (int i = 0; i < 4; i++) out[i] = norm((d[0] >> (8 * i)) & 0xFF, 8); break;
            case 7: out[0] = norm(d[0] & 1023, 10); out[1] = norm((d[0] >> 10) & 1023, 10); out[2] = norm((d[0] >> 20) & 1023, 10); out[3] = norm(d[0] >> 30, 2); break;
            case 16: out[0] = norm(d[0] & 2047, 11); out[1] = norm((d[0] >> 11) & 2047, 11); out[2] = norm(d[0] >> 22, 10); break;
            case 17: out[0] = norm(d[0] & 1023, 10); out[1] = norm((d[0] >> 10) & 2047, 11); out[2] = norm(d[0] >> 21, 11); break;
            // 16-bit pairs: the first component is the high half of the (swapped) dword,
            // which is where a big-endian short at the lower address ends up.
            case 25: out[0] = norm(d[0] >> 16, 16); out[1] = norm(d[0] & 0xFFFF, 16); break;
            case 26: out[0] = norm(d[0] >> 16, 16); out[1] = norm(d[0] & 0xFFFF, 16); out[2] = norm(d[1] >> 16, 16); out[3] = norm(d[1] & 0xFFFF, 16); break;
            case 31: isFloat = true; out[0] = HalfToFloat(uint16_t(d[0] >> 16)); out[1] = HalfToFloat(uint16_t(d[0])); break;
            case 32: isFloat = true; out[0] = HalfToFloat(uint16_t(d[0] >> 16)); out[1] = HalfToFloat(uint16_t(d[0]));
                     out[2] = HalfToFloat(uint16_t(d[1] >> 16)); out[3] = HalfToFloat(uint16_t(d[1])); break;
            case 33: out[0] = norm(d[0], 32); break;
            case 34: out[0] = norm(d[0], 32); out[1] = norm(d[1], 32); break;
            case 35: for (int i = 0; i < 4; i++) out[i] = norm(d[i], 32); break;
            case 36: isFloat = true; out[0] = AsFloat(d[0]); break;
            case 37: isFloat = true; out[0] = AsFloat(d[0]); out[1] = AsFloat(d[1]); break;
            case 38: isFloat = true; for (int i = 0; i < 4; i++) out[i] = AsFloat(d[i]); break;
            case 57: isFloat = true; for (int i = 0; i < 3; i++) out[i] = AsFloat(d[i]); break;
            default: break;
            }
            if (!isFloat && f.expScale != 1.0f)
                for (int i = 0; i < 4; i++)
                    out[i] *= f.expScale;
        }

        void ExecFetch(const FetchInstr& f, const ShaderEnv& env, ShaderState& st)
        {
            float result[4] = { 0, 0, 0, 0 };
            if (f.opcode == 0)
            {
                ExecVertexFetch(f, env, st, result);
            }
            else if (f.opcode == 1)
            {
                const float* src = st.r[f.srcRel ? uint32_t(f.srcReg + st.aL) & 63 : f.srcReg];
                const float coord[3] = { src[f.srcComps[0]], src[f.srcComps[1]], src[f.srcComps[2]] };
                const TextureInfo& t = env.textures[f.texture];
                SampleOptions o;
                const uint8_t mag = f.magFilter == 3 ? t.magFilter : f.magFilter;
                o.linear = mag == 1;
                o.unnormalized = f.unnormalized;
                o.dimension = f.dimension;
                std::memcpy(o.offset, f.texOffset, sizeof(o.offset));
                SampleTexture(t, coord, o, result);
            }
            else if (f.opcode >= 24)
            {
                return; // setTextureLod / gradients: no level-of-detail is modelled
            }
            // Queries (weights, LOD, gradients, border fraction) read as zero.

            float* dst = st.r[f.dstRel ? uint32_t(f.dstReg + st.aL) & 63 : f.dstReg];
            for (int i = 0; i < 4; i++)
            {
                const uint32_t s = f.dstSwizzle[i];
                if (s == 7)
                    continue;
                dst[i] = s < 4 ? result[s] : (s == 5 ? 1.0f : 0.0f);
            }
        }

        void RunExec(const Shader& s, const CfInstr& cf, const ShaderEnv& env, ShaderState& st)
        {
            for (uint32_t i = 0; i < cf.slotCount; i++)
            {
                const ExecSlot& slot = s.slots[cf.firstSlot + i];
                if (slot.fetch)
                {
                    const FetchInstr& f = s.fetch[slot.index];
                    if (f.predicated && st.pred != f.predCondition)
                        continue;
                    ExecFetch(f, env, st);
                }
                else
                {
                    const AluInstr& a = s.alu[slot.index];
                    if (a.predicated && st.pred != a.predCondition)
                        continue;
                    ExecAlu(a, env, st);
                }
            }
        }

        bool BoolConstant(const ShaderEnv& env, uint32_t index)
        {
            return (env.boolConstants[(index >> 5) & 7] >> (index & 31)) & 1;
        }
    }

    std::shared_ptr<const Shader> DecodeShader(ShaderType type, const uint32_t* words, uint32_t count)
    {
        auto s = std::make_shared<Shader>();
        s->type = type;
        const uint32_t slotsTotal = count / 3;
        uint32_t maxRegister = 0;
        auto useReg = [&](uint32_t reg, bool relative)
        {
            maxRegister = relative ? 64 : std::max(maxRegister, (reg & 63) + 1);
        };

        uint32_t cfLimit = slotsTotal * 2; // CF instructions end where the first exec's code begins
        for (uint32_t i = 0; i < cfLimit; i++)
        {
            const CfWord w = ReadCf(words, i);
            CfInstr cf;
            cf.opcode = uint8_t((w.hi >> 12) & 0xF);
            switch (cf.opcode)
            {
            case kCfExec: case kCfExecEnd: case kCfCondExec: case kCfCondExecEnd: case kCfCondExecPred:
            case kCfCondExecPredEnd: case kCfCondExecPredClean: case kCfCondExecPredCleanEnd:
            {
                cf.address = w.lo & 0xFFF;
                const uint32_t n = (w.lo >> 12) & 7;
                const uint32_t sequence = (w.lo >> 16) & 0xFFF;
                cf.boolAddress = uint8_t((w.hi >> 2) & 0xFF);
                cf.condition = (w.hi >> 10) & 1;
                cfLimit = std::min(cfLimit, cf.address * 2);
                cf.firstSlot = uint32_t(s->slots.size());
                for (uint32_t k = 0; k < n; k++)
                {
                    const uint32_t slot = cf.address + k;
                    if (slot >= slotsTotal)
                        break;
                    const bool isFetch = (sequence >> (2 * k)) & 1;
                    const uint32_t* iw = words + slot * 3;
                    if (isFetch)
                    {
                        FetchInstr f = DecodeFetch(iw);
                        useReg(f.srcReg, f.srcRel);
                        useReg(f.dstReg, f.dstRel);
                        if (f.opcode == 1)
                            s->textureMask |= 1u << f.texture;
                        s->slots.push_back({ true, uint32_t(s->fetch.size()) });
                        s->fetch.push_back(f);
                    }
                    else
                    {
                        AluInstr a = DecodeAlu(iw);
                        for (uint32_t o = 0; o < a.vectorOperands; o++)
                            if (a.src[o].temp)
                                useReg(a.src[o].reg, (a.src[o].reg & 0x40) != 0);
                        if (a.scalarOperands && a.src[2].temp)
                            useReg(a.src[2].reg, (a.src[2].reg & 0x40) != 0);
                        if (a.scalarOp >= 42 && a.scalarOp <= 47)
                            useReg(a.scalarTempReg, false);
                        if (a.exportData)
                        {
                            s->exportMask |= 1ull << (a.vectorDest & 63);
                        }
                        else
                        {
                            if (a.vectorMask)
                                useReg(a.vectorDest, a.vectorDestRel);
                            if (a.scalarMask)
                                useReg(a.scalarDest, a.scalarDestRel);
                        }
                        if ((a.vectorOp >= 24 && a.vectorOp <= 27) || (a.scalarOp >= 35 && a.scalarOp <= 39))
                            s->kills = true;
                        s->slots.push_back({ false, uint32_t(s->alu.size()) });
                        s->alu.push_back(a);
                    }
                }
                cf.slotCount = uint32_t(s->slots.size()) - cf.firstSlot;
                break;
            }
            case kCfLoopStart:
                cf.address = w.lo & 0x1FFF;
                cf.loopId = uint8_t((w.lo >> 16) & 0x1F);
                break;
            case kCfLoopEnd:
                cf.address = w.lo & 0x1FFF;
                cf.loopId = uint8_t((w.lo >> 16) & 0x1F);
                cf.predicatedBreak = (w.lo >> 21) & 1;
                cf.condition = (w.hi >> 10) & 1;
                break;
            case kCfCondCall:
            case kCfCondJmp:
                cf.address = w.lo & 0x1FFF;
                cf.unconditional = (w.lo >> 13) & 1;
                cf.predicated = (w.lo >> 14) & 1;
                cf.boolAddress = uint8_t((w.hi >> 2) & 0xFF);
                cf.condition = (w.hi >> 10) & 1;
                break;
            default:
                break;
            }
            s->cf.push_back(cf);
        }
        s->registerCount = std::max(maxRegister, type == ShaderType::kVertex ? 1u : 16u);
        return s;
    }

    void ResetState(const Shader& shader, ShaderState& st)
    {
        std::memset(st.r, 0, sizeof(float) * 4 * shader.registerCount);
        st.exportWritten = 0;
        st.ps = 0.0f;
        st.pred = false;
        st.killed = false;
        st.a0 = st.aL = 0;
        st.vfetchIndex = 0;
        st.vfetchStride = 0;
    }

    void RunShader(const Shader& s, const ShaderEnv& env, ShaderState& st)
    {
        struct Loop { int32_t savedAL; uint32_t remaining; int32_t step; };
        Loop loops[4];
        uint32_t loopDepth = 0;
        uint32_t calls[4];
        uint32_t callDepth = 0;

        uint32_t pc = 0;
        for (uint32_t steps = 0; pc < s.cf.size() && steps < 65536; steps++)
        {
            const CfInstr& cf = s.cf[pc];
            switch (cf.opcode)
            {
            case kCfExec:
            case kCfExecEnd:
                RunExec(s, cf, env, st);
                if (cf.opcode == kCfExecEnd)
                    return;
                ++pc;
                break;
            case kCfCondExec:
            case kCfCondExecEnd:
            case kCfCondExecPredClean:
            case kCfCondExecPredCleanEnd:
                if (BoolConstant(env, cf.boolAddress) == cf.condition)
                    RunExec(s, cf, env, st);
                if (cf.opcode == kCfCondExecEnd || cf.opcode == kCfCondExecPredCleanEnd)
                    return;
                ++pc;
                break;
            case kCfCondExecPred:
            case kCfCondExecPredEnd:
                if (st.pred == cf.condition)
                    RunExec(s, cf, env, st);
                if (cf.opcode == kCfCondExecPredEnd)
                    return;
                ++pc;
                break;
            case kCfLoopStart:
            {
                const uint32_t lc = env.loopConstants[cf.loopId & 31];
                const uint32_t iterations = lc & 0xFF;
                if (iterations == 0 || loopDepth >= 4)
                {
                    pc = cf.address;
                    break;
                }
                loops[loopDepth++] = { st.aL, iterations, int32_t(int8_t((lc >> 16) & 0xFF)) };
                st.aL = int32_t((lc >> 8) & 0xFF);
                ++pc;
                break;
            }
            case kCfLoopEnd:
            {
                if (loopDepth == 0)
                {
                    ++pc;
                    break;
                }
                Loop& l = loops[loopDepth - 1];
                const bool brk = cf.predicatedBreak && st.pred == cf.condition;
                --l.remaining;
                st.aL += l.step;
                if (!brk && l.remaining > 0)
                {
                    pc = cf.address;
                }
                else
                {
                    st.aL = l.savedAL;
                    --loopDepth;
                    ++pc;
                }
                break;
            }
            case kCfCondCall:
            {
                const bool taken = cf.unconditional || (cf.predicated ? st.pred == cf.condition
                                                                      : BoolConstant(env, cf.boolAddress) == cf.condition);
                if (taken && callDepth < 4)
                {
                    calls[callDepth++] = pc + 1;
                    pc = cf.address;
                }
                else
                {
                    ++pc;
                }
                break;
            }
            case kCfReturn:
                if (callDepth == 0)
                    return;
                pc = calls[--callDepth];
                break;
            case kCfCondJmp:
            {
                const bool taken = cf.unconditional || (cf.predicated ? st.pred == cf.condition
                                                                      : BoolConstant(env, cf.boolAddress) == cf.condition);
                pc = taken ? cf.address : pc + 1;
                break;
            }
            default: // nop, alloc, mark_vs_fetch_done
                ++pc;
                break;
            }
        }
    }
}
