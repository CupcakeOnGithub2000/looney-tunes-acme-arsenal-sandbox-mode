#pragma once
#include <cstdint>
#include <filesystem>
#include <vector>

namespace acme
{
    struct LoadedImage
    {
        uint32_t base = 0;
        uint32_t size = 0;
        uint32_t entry = 0;
        uint32_t titleId = 0;
        uint32_t defaultStackSize = 0x40000;
        uint32_t xexHeaderGuest = 0;  // copy of the XEX headers in guest memory (RtlImageXexHeaderField)
        uint32_t moduleHandle = 0;    // fake LDR_DATA_TABLE_ENTRY (XexExecutableModuleHandle)
        std::vector<uint8_t> file;    // raw XEX file
    };

    extern LoadedImage g_image;

    // Loads the XEX the same way XenonRecomp did, copies it to PPC_IMAGE_BASE,
    // resolves variable imports, and fills the indirect-call function table.
    void LoadXex(const std::filesystem::path& path);

    // Implemented in kernel/misc.cpp: storage for a *variable* import
    // (XboxHardwareInfo, KeTimeStampBundle, ...). Returns its guest address.
    uint32_t CreateImportVariable(const char* library, const char* name);
}
