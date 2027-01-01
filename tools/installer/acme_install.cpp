// acme_install: installs YOUR copy of Looney Tunes: Acme Arsenal (Xbox 360)
// into game/ so the recompiler and the runtime can use it.
//
//   acme_install <disc.iso | extracted-disc-folder> [--dest game] [--force] [--verify-only]
//
// Accepts:
//   * a full Xbox 360 disc image (XGD1/XGD2/XGD3, e.g. a Redump .iso)
//   * a game-partition-only image (XISO)
//   * a folder holding an already-extracted disc (default.xex at its root)
//
// Before copying anything it checks that default.xex is an XEX2 whose
// execution header carries title ID 575207D2. Any other game is refused.
// Nothing is downloaded and no game data ships with this project.
#include <xex.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace
{
    constexpr uint32_t kTitleId = 0x575207D2;
    constexpr uint64_t kSector = 2048;
    constexpr char kMagic[] = "MICROSOFT*XBOX*MEDIA";

    uint16_t Le16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
    uint32_t Le32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }
    uint32_t Be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]); }

    std::string Lower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        return s;
    }

    [[noreturn]] void Die(const std::string& message)
    {
        std::fprintf(stderr, "error: %s\n", message.c_str());
        std::exit(1);
    }

    // ---- Game identity ----------------------------------------------------------
    struct XexInfo
    {
        uint32_t titleId = 0, mediaId = 0, version = 0;
        uint8_t discNumber = 0, discCount = 0;
    };

    XexInfo CheckXex(const std::vector<uint8_t>& xex)
    {
        if (xex.size() < 0x18 || std::memcmp(xex.data(), "XEX2", 4) != 0)
            Die("default.xex is not an Xbox 360 executable (no XEX2 header)");
        const uint32_t headerSize = Be32(xex.data() + 8);
        if (headerSize > xex.size())
            Die("default.xex is truncated");
        if (0x18 + uint64_t(Be32(xex.data() + 0x14)) * 8 > headerSize)
            Die("default.xex has a corrupt header table");
        const uint32_t securityOffset = Be32(xex.data() + 0x10);
        if (uint64_t(securityOffset) + 0x184 > headerSize)
            Die("default.xex is damaged or incomplete (security info out of range); re-dump the disc");
        if (getOptHeaderPtr(xex.data(), XEX_HEADER_FILE_FORMAT_INFO) == nullptr)
            Die("default.xex is damaged or incomplete (no file format header); re-dump the disc");
        const auto* exec = static_cast<const uint8_t*>(getOptHeaderPtr(xex.data(), XEX_HEADER_EXECUTION_INFO));
        if (exec == nullptr || exec + 0x18 > xex.data() + xex.size())
            Die("default.xex has no execution-info header");
        XexInfo info;
        info.mediaId = Be32(exec + 0x0);
        info.version = Be32(exec + 0x4);
        info.titleId = Be32(exec + 0xC);
        info.discNumber = exec[0x12];
        info.discCount = exec[0x13];
        if (info.titleId != kTitleId)
        {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "this is not Looney Tunes: Acme Arsenal (title ID %08X, expected %08X)",
                info.titleId, kTitleId);
            Die(buf);
        }
        return info;
    }

    void PrintInfo(const XexInfo& info)
    {
        std::printf("found Looney Tunes: Acme Arsenal\n  title ID  %08X\n  media ID  %08X\n  version   %u.%u.%u.%u\n  disc      %u of %u\n",
            info.titleId, info.mediaId, info.version >> 28, (info.version >> 24) & 0xF, (info.version >> 8) & 0xFFFF,
            info.version & 0xFF, info.discNumber, info.discCount);
    }

    void WriteMarker(const fs::path& dest, const XexInfo& info, const std::string& source)
    {
        std::ofstream out(dest / ".acme_install.toml");
        char buf[64];
        out << "# written by acme_install\n";
        std::snprintf(buf, sizeof(buf), "%08X", info.titleId);   out << "title_id = \"" << buf << "\"\n";
        std::snprintf(buf, sizeof(buf), "%08X", info.mediaId);   out << "media_id = \"" << buf << "\"\n";
        std::snprintf(buf, sizeof(buf), "%08X", info.version);   out << "version = \"" << buf << "\"\n";
        out << "source = \"" << fs::path(source).filename().string() << "\"\n";
    }

    // ---- XDVDFS (Xbox disc file system) ----------------------------------------
    struct Disc
    {
        int fd = -1;
        uint64_t partition = 0; // byte offset of the game partition
        uint32_t rootSector = 0, rootSize = 0;
    };

    bool ReadAt(int fd, uint64_t offset, void* dst, size_t size)
    {
        uint8_t* p = static_cast<uint8_t*>(dst);
        while (size > 0)
        {
            const ssize_t n = pread(fd, p, size, off_t(offset));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            p += n; offset += uint64_t(n); size -= size_t(n);
        }
        return true;
    }

    bool OpenImage(const fs::path& path, Disc& image)
    {
        image.fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (image.fd < 0)
            Die("cannot open " + path.string() + ": " + std::strerror(errno));

        // Game-partition offsets: XISO (0), XGD2, XGD3, XGD1.
        for (uint64_t partition : { 0x0ull, 0xFD90000ull, 0x2080000ull, 0x18300000ull })
        {
            uint8_t vd[0x20];
            if (!ReadAt(image.fd, partition + 32 * kSector, vd, sizeof(vd)))
                continue;
            if (std::memcmp(vd, kMagic, 20) != 0)
                continue;
            image.partition = partition;
            image.rootSector = Le32(vd + 0x14);
            image.rootSize = Le32(vd + 0x18);
            return true;
        }
        return false;
    }

    struct Entry
    {
        std::string name;
        uint32_t sector = 0, size = 0;
        bool directory = false;
    };

    // Directory tables are binary trees of variable-length entries; unused
    // space is 0xFF padding. Offsets are in 4-byte units from the table start.
    std::vector<Entry> ReadDirectory(const Disc& image, uint32_t sector, uint32_t size)
    {
        std::vector<Entry> entries;
        if (size == 0)
            return entries;
        std::vector<uint8_t> table(size);
        if (!ReadAt(image.fd, image.partition + uint64_t(sector) * kSector, table.data(), size))
            Die("disc image is truncated (directory table out of range)");

        std::set<uint32_t> visited;
        std::function<void(uint32_t)> visit = [&](uint32_t offset)
        {
            if (offset + 14 > size || !visited.insert(offset).second)
                return;
            const uint8_t* e = table.data() + offset;
            const uint16_t left = Le16(e), right = Le16(e + 2);
            if (left == 0xFFFF && right == 0xFFFF)
                return; // padding
            const uint8_t nameLength = e[13];
            if (offset + 14 + nameLength > size)
                return;
            Entry entry;
            entry.sector = Le32(e + 4);
            entry.size = Le32(e + 8);
            entry.directory = (e[12] & 0x10) != 0;
            entry.name.assign(reinterpret_cast<const char*>(e + 14), nameLength);
            if (entry.name.find('/') != std::string::npos || entry.name == "." || entry.name == ".." || entry.name.empty())
                Die("disc image has an invalid file name; refusing to extract");
            entries.push_back(entry);
            if (left != 0) visit(uint32_t(left) * 4);
            if (right != 0) visit(uint32_t(right) * 4);
        };
        visit(0);
        return entries;
    }

    const Entry* FindEntry(const std::vector<Entry>& entries, const std::string& name)
    {
        for (const auto& e : entries)
            if (Lower(e.name) == Lower(name))
                return &e;
        return nullptr;
    }

    std::vector<uint8_t> ReadFile(const Disc& image, const Entry& e)
    {
        std::vector<uint8_t> data(e.size);
        if (!ReadAt(image.fd, image.partition + uint64_t(e.sector) * kSector, data.data(), e.size))
            Die("disc image is truncated (" + e.name + " out of range)");
        return data;
    }

    struct Progress
    {
        uint64_t total = 0, done = 0;
        int lastPercent = -1;
        void Add(uint64_t n)
        {
            done += n;
            const int pct = total ? int(done * 100 / total) : 100;
            if (pct != lastPercent)
            {
                std::printf("\r  extracting... %3d%%", pct);
                std::fflush(stdout);
                lastPercent = pct;
            }
        }
    };

    uint64_t TotalSize(const Disc& image, const std::vector<Entry>& entries, int depth = 0)
    {
        if (depth > 64) Die("disc directory tree is too deep");
        uint64_t total = 0;
        for (const auto& e : entries)
            total += e.directory ? TotalSize(image, ReadDirectory(image, e.sector, e.size), depth + 1) : e.size;
        return total;
    }

    void Extract(const Disc& image, const std::vector<Entry>& entries, const fs::path& dest, Progress& progress, int depth = 0)
    {
        fs::create_directories(dest);
        std::vector<uint8_t> buffer(4 << 20);
        for (const auto& e : entries)
        {
            const fs::path target = dest / e.name;
            if (e.directory)
            {
                Extract(image, ReadDirectory(image, e.sector, e.size), target, progress, depth + 1);
                continue;
            }
            std::ofstream out(target, std::ios::binary | std::ios::trunc);
            if (!out)
                Die("cannot write " + target.string());
            uint64_t offset = image.partition + uint64_t(e.sector) * kSector;
            uint64_t remaining = e.size;
            while (remaining > 0)
            {
                const size_t chunk = size_t(std::min<uint64_t>(remaining, buffer.size()));
                if (!ReadAt(image.fd, offset, buffer.data(), chunk))
                    Die("disc image is truncated (" + e.name + ")");
                out.write(reinterpret_cast<const char*>(buffer.data()), std::streamsize(chunk));
                offset += chunk;
                remaining -= chunk;
                progress.Add(chunk);
            }
            if (!out)
                Die("write failed for " + target.string() + " (disk full?)");
        }
    }

    std::vector<uint8_t> LoadWholeFile(const fs::path& p)
    {
        std::ifstream in(p, std::ios::binary);
        return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), {});
    }

    fs::path FindCaseInsensitive(const fs::path& dir, const std::string& name)
    {
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(dir, ec))
            if (Lower(e.path().filename().string()) == Lower(name))
                return e.path();
        return {};
    }

    void Usage()
    {
        std::printf("Usage: acme_install <disc.iso | extracted-disc-folder> [--dest game] [--force] [--verify-only]\n"
                    "Installs your own copy of Looney Tunes: Acme Arsenal (Xbox 360, title ID 575207D2).\n");
    }
}

int main(int argc, char** argv)
{
    std::string source;
    fs::path dest = "game";
    bool force = false, verifyOnly = false;
    for (int i = 1; i < argc; i++)
    {
        const std::string a = argv[i];
        if (a == "--dest" && i + 1 < argc) dest = argv[++i];
        else if (a == "--force") force = true;
        else if (a == "--verify-only") verifyOnly = true;
        else if (a == "-h" || a == "--help") { Usage(); return 0; }
        else if (source.empty()) source = a;
        else { Usage(); return 2; }
    }
    if (source.empty()) { Usage(); return 2; }
    if (!fs::exists(source))
        Die(source + " does not exist");

    auto checkDest = [&]
    {
        if (!force && fs::exists(dest / "default.xex"))
            Die(dest.string() + "/default.xex already exists; pass --force to replace the installed game");
    };

    if (fs::is_directory(source))
    {
        const fs::path xexPath = FindCaseInsensitive(source, "default.xex");
        if (xexPath.empty())
            Die(source + " has no default.xex at its root; point at the root of the extracted disc");
        const XexInfo info = CheckXex(LoadWholeFile(xexPath));
        PrintInfo(info);
        if (verifyOnly)
            return 0;

        std::error_code ec;
        if (fs::equivalent(source, dest, ec))
        {
            WriteMarker(dest, info, source);
            std::printf("already in place at %s\n", dest.c_str());
            return 0;
        }
        checkDest();
        fs::create_directories(dest);
        std::printf("  copying %s -> %s\n", source.c_str(), dest.c_str());
        fs::copy(source, dest, fs::copy_options::recursive | fs::copy_options::overwrite_existing);
        WriteMarker(dest, info, source);
        std::printf("installed to %s\n", dest.c_str());
        return 0;
    }

    Disc image;
    if (!OpenImage(source, image))
        Die(source + " is not an Xbox 360 disc image (no XDVDFS volume found). Use an unmodified .iso dump, or an extracted folder");

    const auto root = ReadDirectory(image, image.rootSector, image.rootSize);
    const Entry* xex = FindEntry(root, "default.xex");
    if (xex == nullptr || xex->directory)
        Die("no default.xex at the root of the disc image");
    const XexInfo info = CheckXex(ReadFile(image, *xex));
    std::printf("disc image: game partition at 0x%" PRIX64 "\n", image.partition);
    PrintInfo(info);
    if (verifyOnly)
        return 0;

    checkDest();
    Progress progress;
    progress.total = TotalSize(image, root);
    std::printf("  %" PRIu64 " MiB to extract into %s\n", progress.total >> 20, dest.c_str());
    Extract(image, root, dest, progress);
    std::printf("\n");
    WriteMarker(dest, info, source);
    std::printf("installed to %s\n", dest.c_str());
    close(image.fd);
    return 0;
}
