// find_helpers: locate the Xbox 360 CRT register save/restore helpers that
// XenonRecomp needs (config/575207D2.toml, "REQUIRED" block).
//
// Usage: find_helpers <default.xex>
//
// The XEX is loaded with XenonUtils (the same loader XenonRecomp uses, so it
// handles compression/encryption identically). Every code section is then
// scanned for the first instruction of each helper. A candidate only counts
// if the WHOLE helper body matches, so stray `std r14,-0x98(r1)` in ordinary
// prologues are rejected.
//
// Output: one `key = 0xADDRESS` line per helper on stdout, ready to paste
// into the TOML. Diagnostics go to stderr. Exit code 0 only if all eight
// helpers resolved to exactly one address.

#include <image.h>
#include <file.h>

#include <cinttypes>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace
{
    uint32_t ReadBE32(const uint8_t* p)
    {
        return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
    }

    constexpr uint32_t kBlr  = 0x4E800020;
    constexpr uint32_t kMtlrR12 = 0x7D8803A6;

    // D/DS-form: opcode | rS/frS << 21 | rA << 16 | (disp & 0xFFFF)
    constexpr uint32_t DForm(uint32_t opcode, uint32_t rs, uint32_t ra, int32_t disp)
    {
        return opcode | (rs << 21) | (ra << 16) | (uint32_t(disp) & 0xFFFF);
    }

    // li rD, imm  ==  addi rD, 0, imm
    constexpr uint32_t Li(uint32_t rd, int32_t imm) { return DForm(0x38000000, rd, 0, imm); }

    // X-form vector load/store: opcode 31 | vS << 21 | rA << 16 | rB << 11 | xo << 1
    constexpr uint32_t VxForm(uint32_t xo, uint32_t vs, uint32_t ra, uint32_t rb)
    {
        return 0x7C000000 | (vs << 21) | (ra << 16) | (rb << 11) | (xo << 1);
    }

    struct Helper
    {
        const char* key;
        const char* symbol;
        uint32_t firstWord;
        size_t size; // bytes, as XenonRecomp's Analyse() computes for the _14/_64 entry
        std::function<bool(const uint8_t*)> verify;
    };

    std::vector<Helper> MakeHelpers()
    {
        std::vector<Helper> h;

        // __savegprlr_14: std r14..r31, -0x98+8i(r1); stw r12,-0x8(r1); blr
        h.push_back({ "savegprlr_14_address", "__savegprlr_14", DForm(0xF8000000, 14, 1, -0x98), 18 * 4 + 8,
            [](const uint8_t* p)
            {
                for (uint32_t i = 0; i < 18; i++)
                    if (ReadBE32(p + i * 4) != DForm(0xF8000000, 14 + i, 1, -0x98 + 8 * int32_t(i))) return false;
                return ReadBE32(p + 72) == DForm(0x90000000, 12, 1, -0x8) && ReadBE32(p + 76) == kBlr;
            } });

        // __restgprlr_14: ld r14..r31, -0x98+8i(r1); lwz r12,-0x8(r1); mtlr r12; blr
        h.push_back({ "restgprlr_14_address", "__restgprlr_14", DForm(0xE8000000, 14, 1, -0x98), 18 * 4 + 12,
            [](const uint8_t* p)
            {
                for (uint32_t i = 0; i < 18; i++)
                    if (ReadBE32(p + i * 4) != DForm(0xE8000000, 14 + i, 1, -0x98 + 8 * int32_t(i))) return false;
                return ReadBE32(p + 72) == DForm(0x80000000, 12, 1, -0x8) &&
                       ReadBE32(p + 76) == kMtlrR12 && ReadBE32(p + 80) == kBlr;
            } });

        // __savefpr_14: stfd f14..f31, -0x90+8i(r12); blr
        h.push_back({ "savefpr_14_address", "__savefpr_14", DForm(0xD8000000, 14, 12, -0x90), 18 * 4 + 4,
            [](const uint8_t* p)
            {
                for (uint32_t i = 0; i < 18; i++)
                    if (ReadBE32(p + i * 4) != DForm(0xD8000000, 14 + i, 12, -0x90 + 8 * int32_t(i))) return false;
                return ReadBE32(p + 72) == kBlr;
            } });

        // __restfpr_14: lfd f14..f31, -0x90+8i(r12); blr
        h.push_back({ "restfpr_14_address", "__restfpr_14", DForm(0xC8000000, 14, 12, -0x90), 18 * 4 + 4,
            [](const uint8_t* p)
            {
                for (uint32_t i = 0; i < 18; i++)
                    if (ReadBE32(p + i * 4) != DForm(0xC8000000, 14 + i, 12, -0x90 + 8 * int32_t(i))) return false;
                return ReadBE32(p + 72) == kBlr;
            } });

        // __savevmx_14: { li r11,-0x120+0x10i ; stvx v(14+i),r11,r12 } x18 ; blr
        h.push_back({ "savevmx_14_address", "__savevmx_14", Li(11, -0x120), 18 * 8 + 4,
            [](const uint8_t* p)
            {
                for (uint32_t i = 0; i < 18; i++)
                {
                    if (ReadBE32(p + i * 8) != Li(11, -0x120 + 0x10 * int32_t(i))) return false;
                    if (ReadBE32(p + i * 8 + 4) != VxForm(231, 14 + i, 11, 12)) return false;
                }
                return ReadBE32(p + 144) == kBlr;
            } });

        // __restvmx_14: { li r11,-0x120+0x10i ; lvx v(14+i),r11,r12 } x18 ; blr
        h.push_back({ "restvmx_14_address", "__restvmx_14", Li(11, -0x120), 18 * 8 + 4,
            [](const uint8_t* p)
            {
                for (uint32_t i = 0; i < 18; i++)
                {
                    if (ReadBE32(p + i * 8) != Li(11, -0x120 + 0x10 * int32_t(i))) return false;
                    if (ReadBE32(p + i * 8 + 4) != VxForm(103, 14 + i, 11, 12)) return false;
                }
                return ReadBE32(p + 144) == kBlr;
            } });

        // __savevmx_64 / __restvmx_64: { li r11,-0x400+0x10i ; stvx128/lvx128 v(64+i),r11,r12 } x64 ; blr
        // VMX128 register numbers are split across several instruction
        // fields, so only the first store/load is compared exactly. The
        // rest must be opcode-4 (VMX128) instructions.
        auto vmx64 = [](uint32_t firstVmx)
        {
            return [firstVmx](const uint8_t* p)
            {
                if (ReadBE32(p + 4) != firstVmx) return false;
                for (uint32_t i = 0; i < 64; i++)
                {
                    if (ReadBE32(p + i * 8) != Li(11, -0x400 + 0x10 * int32_t(i))) return false;
                    if ((ReadBE32(p + i * 8 + 4) >> 26) != 4) return false;
                }
                return ReadBE32(p + 512) == kBlr;
            };
        };
        h.push_back({ "savevmx_64_address", "__savevmx_64", Li(11, -0x400), 64 * 8 + 4, vmx64(0x100B61CB) });
        h.push_back({ "restvmx_64_address", "__restvmx_64", Li(11, -0x400), 64 * 8 + 4, vmx64(0x100B60CB) });

        return h;
    }
}

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        std::fprintf(stderr, "Usage: find_helpers <default.xex>\n");
        return 2;
    }

    const auto file = LoadFile(argv[1]);
    if (file.empty())
    {
        std::fprintf(stderr, "error: cannot read %s\n", argv[1]);
        return 2;
    }

    Image image = Image::ParseImage(file.data(), file.size());
    if (image.data == nullptr || image.size == 0)
    {
        std::fprintf(stderr, "error: XenonUtils could not parse %s. Is it a decrypted, retail XEX2?\n", argv[1]);
        return 2;
    }

    std::fprintf(stderr, "image base 0x%zX  size 0x%X  entry 0x%zX\n", image.base, image.size, image.entry_point);
    for (const auto& s : image.sections)
        std::fprintf(stderr, "  section %-8s 0x%08zX..0x%08zX %s\n", s.name.c_str(), s.base, s.base + s.size,
            (s.flags & SectionFlags_Code) ? "CODE" : "");

    int resolved = 0;
    auto helpers = MakeHelpers();
    for (const auto& helper : helpers)
    {
        std::vector<size_t> hits;
        for (const auto& s : image.sections)
        {
            if (!(s.flags & SectionFlags_Code))
                continue;

            for (size_t off = 0; off + helper.size <= s.size; off += 4)
            {
                const uint8_t* p = s.data + off;
                if (ReadBE32(p) == helper.firstWord && helper.verify(p))
                    hits.push_back(s.base + off);
            }
        }

        if (hits.size() == 1)
        {
            std::printf("%s = 0x%08zX\n", helper.key, hits[0]);
            resolved++;
        }
        else if (hits.empty())
        {
            std::fprintf(stderr, "warning: %s (%s) not found. Search for its first bytes manually (docs/CHECKLIST.md 1.3).\n",
                helper.symbol, helper.key);
            std::printf("# %s = NOT FOUND\n", helper.key);
        }
        else
        {
            std::fprintf(stderr, "warning: %s has %zu full matches; pick the one the callers branch into:\n",
                helper.symbol, hits.size());
            for (size_t a : hits)
                std::fprintf(stderr, "    0x%08zX\n", a);
            std::printf("# %s = AMBIGUOUS (%zu candidates, first 0x%08zX)\n", helper.key, hits.size(), hits[0]);
        }
    }

    std::fprintf(stderr, "%d/%zu helpers resolved.\n", resolved, helpers.size());
    return resolved == int(helpers.size()) ? 0 : 1;
}
