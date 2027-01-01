#include "runtime/loader.h"
#include "runtime/guest.h"
#include "runtime/memory.h"

#include <file.h>
#include <image.h>
#include <xex.h>

#include <cstring>
#include <string>
#include <unordered_map>

namespace acme
{
    LoadedImage g_image;

    namespace
    {
        // Export tables shipped with XenonUtils (taken from Xenia).
        constexpr bool kFunction = false;
        constexpr bool kVariable = true;
        struct ExportInfo
        {
            uint32_t ordinal;
            const char* name;
            bool variable;
        };
#define XE_EXPORT(MODULE, ORDINAL, NAME, TYPE) { ORDINAL, #NAME, TYPE }
        const ExportInfo kKernelExports[] = {
#include "xboxkrnl_table.inc"
        };
        const ExportInfo kXamExports[] = {
#include "xam_table.inc"
        };
#undef XE_EXPORT

        const ExportInfo* FindExport(const std::string& library, uint32_t ordinal)
        {
            auto search = [ordinal](const auto& table) -> const ExportInfo*
            {
                for (const auto& e : table)
                    if (e.ordinal == ordinal)
                        return &e;
                return nullptr;
            };
            if (library == "xboxkrnl.exe") return search(kKernelExports);
            if (library == "xam.xex") return search(kXamExports);
            return nullptr;
        }

        // XenonUtils overwrites every function thunk with: nop; nop; nop; blr
        constexpr uint8_t kPatchedThunk[16] = {
            0x60, 0x00, 0x00, 0x00, 0x60, 0x00, 0x00, 0x00,
            0x60, 0x00, 0x00, 0x00, 0x4E, 0x80, 0x00, 0x20 };

        uint32_t ReadBE32(const void* p)
        {
            uint32_t v;
            std::memcpy(&v, p, 4);
            return __builtin_bswap32(v);
        }

        // Function imports are called through the thunk that XenonRecomp maps
        // to __imp__<Name>. Variable imports ("type 0" records) are skipped by
        // XenonUtils and left holding their ordinal. A game that dereferences
        // one (XboxHardwareInfo->NumberOfProcessors, KeTimeStampBundle.TickCount,
        // ...) reads garbage and crashes long before any file I/O happens.
        // Point each one at real storage here.
        void ResolveImports(const uint8_t* xex)
        {
            const auto* header = static_cast<const Xex2ImportHeader*>(getOptHeaderPtr(xex, XEX_HEADER_IMPORT_LIBRARIES));
            if (header == nullptr)
                return;

            std::vector<std::string> strings;
            const char* strTable = reinterpret_cast<const char*>(header + 1);
            size_t offset = 0;
            for (uint32_t i = 0; i < header->numImports; i++)
            {
                strings.emplace_back(strTable + offset);
                offset += ((strings.back().size() + 1) + 3) & ~size_t(3);
            }

            auto* library = reinterpret_cast<const Xex2ImportLibrary*>(
                reinterpret_cast<const uint8_t*>(header) + sizeof(Xex2ImportHeader) + header->sizeOfStringTable);

            int variables = 0, linked = 0, unknown = 0;
            for (uint32_t li = 0; li < strings.size(); li++)
            {
                const uint16_t nameIndex = library->name;
                const std::string& libName = nameIndex < strings.size() ? strings[nameIndex] : strings[li];
                const auto* descriptors = reinterpret_cast<const Xex2ImportDescriptor*>(library + 1);
                const uint32_t count = library->numberOfImports;

                for (uint32_t im = 0; im < count; im++)
                {
                    const uint32_t slot = descriptors[im].firstThunk;
                    uint8_t* host = ToHost(slot);
                    if (std::memcmp(host, kPatchedThunk, sizeof(kPatchedThunk)) == 0)
                        continue; // function thunk, already handled by __imp__<Name>

                    // XenonUtils byte-swapped this record in place: it is host-endian now.
                    uint32_t record;
                    std::memcpy(&record, host, 4);
                    const uint32_t ordinal = record & 0xFFFF;
                    const ExportInfo* info = FindExport(libName, ordinal);

                    if (info != nullptr && info->variable)
                    {
                        const uint32_t storage = CreateImportVariable(libName.c_str(), info->name);
                        Write32(slot, storage);
                        variables++;
                    }
                    else if (im + 1 < count &&
                        std::memcmp(ToHost(descriptors[im + 1].firstThunk), kPatchedThunk, sizeof(kPatchedThunk)) == 0)
                    {
                        // Import-address-table entry of a function: point it at the thunk so
                        // calls through the IAT reach __imp__<Name> via the function table.
                        Write32(slot, descriptors[im + 1].firstThunk);
                        linked++;
                    }
                    else
                    {
                        Log("import %s ordinal 0x%X (%s) at 0x%08X is unresolved", libName.c_str(), ordinal,
                            info ? info->name : "?", slot);
                        unknown++;
                    }
                }

                library = reinterpret_cast<const Xex2ImportLibrary*>(
                    reinterpret_cast<const uint8_t*>(library + 1) + count * sizeof(Xex2ImportDescriptor));
            }
            Log("imports: %d variables resolved, %d IAT entries linked, %d unresolved", variables, linked, unknown);
        }

        void FillFunctionTable()
        {
            PPCFunc** table = reinterpret_cast<PPCFunc**>(g_base + PPC_IMAGE_BASE + PPC_IMAGE_SIZE);
            const size_t entries = PPC_CODE_SIZE / 4; // one 8-byte pointer per 4-byte instruction
            for (size_t i = 0; i < entries; i++)
                table[i] = &UnresolvedIndirectCall;

            size_t mapped = 0, outOfRange = 0;
            for (const PPCFuncMapping* m = PPCFuncMappings; m->host != nullptr; ++m)
            {
                if (m->guest < PPC_CODE_BASE || m->guest >= PPC_CODE_BASE + PPC_CODE_SIZE)
                {
                    outOfRange++;
                    continue;
                }
                PPC_LOOKUP_FUNC(g_base, m->guest) = m->host;
                mapped++;
            }
            Log("function table: %zu functions mapped (%zu outside the code range skipped)", mapped, outOfRange);
        }

        void CreateModule(const uint8_t* xex)
        {
            // Copy the XEX headers into guest memory for RtlImageXexHeaderField.
            const uint32_t headerSize = ReadBE32(xex + 8);
            g_image.xexHeaderGuest = AllocKernel(headerSize, 0x1000);
            std::memcpy(ToHost(g_image.xexHeaderGuest), xex, headerSize);

            // Minimal X_LDR_DATA_TABLE_ENTRY (field offsets from Xenia).
            const uint32_t ldr = AllocKernel(0x100);
            Write32(ldr + 0x00, ldr); Write32(ldr + 0x04, ldr); // empty list links
            Write32(ldr + 0x18, g_image.base);                  // DllBase
            Write32(ldr + 0x1C, g_image.base);                  // ImageBase
            Write32(ldr + 0x20, g_image.size);                  // SizeOfImage
            Write32(ldr + 0x3C, g_image.entry);                 // EntryPoint
            Write32(ldr + 0x58, g_image.xexHeaderGuest);        // XexHeaderBase
            g_image.moduleHandle = ldr;
        }
    }

    void LoadXex(const std::filesystem::path& path)
    {
        g_image.file = LoadFile(path);
        if (g_image.file.empty())
            Fatal("cannot read %s (run from the project root, or pass --xex)", path.string().c_str());

        const uint8_t* xex = g_image.file.data();
        if (g_image.file.size() < 0x18 || std::memcmp(xex, "XEX2", 4) != 0)
            Fatal("%s is not an XEX2 file", path.string().c_str());

        // XenonUtils trusts the headers; check them first so a truncated or
        // damaged dump is reported instead of crashing the loader.
        {
            const size_t fileSize = g_image.file.size();
            const uint32_t headerSize = ReadBE32(xex + 0x08);
            const uint32_t securityOffset = ReadBE32(xex + 0x10);
            const uint32_t headerCount = ReadBE32(xex + 0x14);
            auto damaged = [&](const char* why)
            {
                Fatal("%s is damaged or incomplete (%s). Re-dump the disc and reinstall it with acme_install.",
                    path.string().c_str(), why);
            };
            if (headerSize > fileSize || 0x18 + uint64_t(headerCount) * 8 > headerSize)
                damaged("header table out of range");
            if (uint64_t(securityOffset) + 0x184 > headerSize)
                damaged("security info out of range");
            if (uint64_t(securityOffset) + 0x184 + uint64_t(ReadBE32(xex + securityOffset + 0x180)) * 0x18 > headerSize)
                damaged("page descriptors out of range");
            if (ReadBE32(xex + securityOffset + 4) == 0)
                damaged("image size is zero");
            bool hasFileFormat = false;
            for (uint32_t i = 0; i < headerCount; i++)
            {
                const uint32_t key = ReadBE32(xex + 0x18 + i * 8);
                const uint32_t value = ReadBE32(xex + 0x18 + i * 8 + 4);
                if ((key & 0xFF) > 1 && value >= headerSize)
                    damaged("optional header out of range");
                hasFileFormat |= key == 0x000003FF; // XEX_HEADER_FILE_FORMAT_INFO
            }
            if (!hasFileFormat)
                damaged("no file format header");
        }

        Image image = Image::ParseImage(xex, g_image.file.size());
        if (image.data == nullptr)
            Fatal("XenonUtils failed to load %s", path.string().c_str());

        if (image.base != PPC_IMAGE_BASE || image.size != PPC_IMAGE_SIZE)
        {
            Fatal("%s does not match the recompiled code (image 0x%zX+0x%X, ppc_config.h says 0x%llX+0x%llX). "
                  "Was ppc/ generated from a different or title-updated XEX?",
                path.string().c_str(), image.base, image.size,
                (unsigned long long)PPC_IMAGE_BASE, (unsigned long long)PPC_IMAGE_SIZE);
        }

        g_image.base = uint32_t(image.base);
        g_image.size = image.size;
        g_image.entry = uint32_t(image.entry_point);
        std::memcpy(ToHost(g_image.base), image.data.get(), image.size);

        if (const auto* exec = static_cast<const uint8_t*>(getOptHeaderPtr(xex, XEX_HEADER_EXECUTION_INFO)))
            g_image.titleId = ReadBE32(exec + 0x0C);
        if (const auto* stack = getOptHeaderPtr(xex, XEX_HEADER_DEFAULT_STACK_SIZE))
            g_image.defaultStackSize = std::max<uint32_t>(ReadBE32(stack), 0x40000);
        if (const auto* tls = static_cast<const uint8_t*>(getOptHeaderPtr(xex, XEX_HEADER_TLS_INFO)))
        {
            Log("XEX declares static TLS: %u slots, data 0x%08X, size 0x%X. If __declspec(thread) "
                "variables misbehave, see docs/CHECKLIST.md 2.6.",
                ReadBE32(tls), ReadBE32(tls + 4), ReadBE32(tls + 8));
        }

        Log("loaded %s: base 0x%08X size 0x%X entry 0x%08X title %08X", path.string().c_str(),
            g_image.base, g_image.size, g_image.entry, g_image.titleId);
        if (g_image.titleId != 0 && g_image.titleId != uint32_t(ACME_TITLE_ID))
            Log("WARNING: title ID %08X is not Acme Arsenal (%08X)", g_image.titleId, uint32_t(ACME_TITLE_ID));

        CreateModule(xex);
        ResolveImports(xex);
        FillFunctionTable();
    }
}
