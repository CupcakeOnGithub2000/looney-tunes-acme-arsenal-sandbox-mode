// File system imports: NtCreateFile/NtOpenFile/NtReadFile/NtWriteFile, queries,
// directory enumeration, symbolic links and I/O completion ports.
//
// Disc-read behaviour (see docs/CHECKLIST.md section 3):
//   * Every request completes synchronously on the calling thread.
//   * The I/O status block is written BEFORE the event is signalled, the APC is
//     queued, or a completion packet is posted, in that order, as the real
//     kernel does. Code that polls IoStatusBlock.Status (OVERLAPPED.Internal)
//     therefore never sees a stale STATUS_PENDING.
//   * The event handle passed to NtReadFile is reset when the request starts.
//   * ACME_ASYNC_PENDING=1 makes requests that carry an event/APC return
//     STATUS_PENDING (already completed) instead of STATUS_SUCCESS. Use it for
//     code that only waits when it sees PENDING, or only checks the IOSB.
//   * ByteOffset == NULL or FILE_USE_FILE_POINTER_POSITION uses the handle's
//     current position, which is then advanced.
//   * Guest paths are case-insensitive; the host file system is not. Every
//     path is resolved component by component against the real directory
//     listing.
#include "runtime/guest.h"
#include "runtime/kernel/objects.h"
#include "runtime/memory.h"
#include "runtime/platform.h"
#include "runtime/thread.h"

#include <algorithm>
#include <cctype>
#include <deque>
#include <chrono>
#include <filesystem>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace acme
{
    namespace
    {
        // ---- Constants ------------------------------------------------------
        constexpr uint32_t FILE_SUPERSEDE = 0, FILE_OPEN = 1, FILE_CREATE = 2, FILE_OPEN_IF = 3,
                           FILE_OVERWRITE = 4, FILE_OVERWRITE_IF = 5;
        constexpr uint32_t FILE_DIRECTORY_FILE = 0x1, FILE_NON_DIRECTORY_FILE = 0x40,
                           FILE_DELETE_ON_CLOSE = 0x1000;
        constexpr uint32_t INFO_SUPERSEDED = 0, INFO_OPENED = 1, INFO_CREATED = 2, INFO_OVERWRITTEN = 3;
        constexpr uint32_t WRITE_ACCESS_MASK = 0x40000000 /*GENERIC_WRITE*/ | 0x10000000 /*GENERIC_ALL*/ |
                                               0x2 /*FILE_WRITE_DATA*/ | 0x4 /*FILE_APPEND_DATA*/;
        constexpr uint32_t ATTR_READONLY = 0x01, ATTR_DIRECTORY = 0x10, ATTR_NORMAL = 0x80;
        constexpr int64_t  USE_FILE_POINTER_POSITION = -2; // { Low = 0xFFFFFFFE, High = -1 }
        constexpr int64_t  WRITE_TO_END_OF_FILE = -1;      // { Low = 0xFFFFFFFF, High = -1 }

        bool ReportPending()
        {
            static const bool v = [] { const char* e = std::getenv("ACME_ASYNC_PENDING"); return e && e[0] == '1'; }();
            return v;
        }

        std::string Lower(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            return s;
        }

        // ---- Mounts ---------------------------------------------------------
        struct Mount
        {
            fs::path host;
            bool writable;
            bool disc;
        };

        std::mutex g_vfsMutex;
        std::vector<std::pair<std::string, Mount>> g_mounts;      // lower-case guest prefix -> mount
        std::unordered_map<std::string, std::string> g_symlinks;  // lower-case link -> lower-case target
        std::unordered_map<std::string, fs::path> g_resolveCache; // lower-case host path -> real path
        fs::path g_gameRoot = "game";
        fs::path g_userRoot = "userdata";

        void InitMountsLocked()
        {
            if (!g_mounts.empty())
                return;

            if (const char* e = std::getenv("ACME_GAME_DIR"))
                g_gameRoot = e;
            if (const char* e = std::getenv("ACME_USER_DIR"))
                g_userRoot = e;

            const Mount disc{ g_gameRoot, false, true };
            const Mount hdd{ g_userRoot / "hdd", true, false };
            const Mount cache{ g_userRoot / "cache", true, false };
            const Mount update{ g_userRoot / "update", false, false };

            // Longest prefixes first.
            g_mounts = {
                { "\\device\\harddisk0\\partition1", hdd },
                { "\\device\\harddisk0\\cache0", cache },
                { "\\device\\cdrom0", disc },
                { "game:", disc }, { "d:", disc }, { "dvd:", disc }, { "media:", disc },
                { "hdd:", hdd }, { "e:", hdd },
                { "cache:", cache }, { "z:", cache },
                { "update:", update },
            };
            for (const auto& [_, m] : g_mounts)
                if (m.writable)
                    fs::create_directories(m.host);
        }

        struct Resolved
        {
            fs::path host;
            bool exists = false;
            bool isDirectory = false;
            bool parentExists = false;
            Mount mount{};
            bool ok = false; // false: unknown device
        };

        // Match one path component case-insensitively inside `dir`.
        bool FindComponent(const fs::path& dir, const std::string& name, fs::path& out)
        {
            std::error_code ec;
            fs::path exact = dir / name;
            if (fs::exists(exact, ec))
            {
                out = exact;
                return true;
            }
            const std::string wanted = Lower(name);
            for (const auto& entry : fs::directory_iterator(dir, ec))
            {
                if (Lower(entry.path().filename().string()) == wanted)
                {
                    out = entry.path();
                    return true;
                }
            }
            return false;
        }

        fs::path ResolveCaseInsensitive(const fs::path& root, const std::vector<std::string>& parts, bool& found)
        {
            std::string key = Lower(root.string());
            for (const auto& p : parts)
                key += "/" + Lower(p);

            if (auto it = g_resolveCache.find(key); it != g_resolveCache.end())
            {
                std::error_code ec;
                if (fs::exists(it->second, ec))
                {
                    found = true;
                    return it->second;
                }
                g_resolveCache.erase(it);
            }

            fs::path current = root;
            found = true;
            for (size_t i = 0; i < parts.size(); i++)
            {
                fs::path next;
                if (found && FindComponent(current, parts[i], next))
                {
                    current = next;
                }
                else
                {
                    found = false;
                    current /= parts[i];
                }
            }
            if (found)
                g_resolveCache[key] = current;
            return current;
        }

        std::vector<std::string> SplitGuestPath(const std::string& rest)
        {
            std::vector<std::string> parts;
            std::string cur;
            for (char c : rest)
            {
                if (c == '\\' || c == '/')
                {
                    if (!cur.empty()) parts.push_back(cur);
                    cur.clear();
                }
                else
                {
                    cur += c;
                }
            }
            if (!cur.empty())
                parts.push_back(cur);

            // Collapse "." and ".." without ever leaving the mount root.
            std::vector<std::string> out;
            for (auto& p : parts)
            {
                if (p == ".") continue;
                if (p == "..") { if (!out.empty()) out.pop_back(); continue; }
                out.push_back(p);
            }
            return out;
        }

        Resolved ResolveGuestPath(std::string path, const fs::path* relativeTo, const Mount* relativeMount)
        {
            std::lock_guard lock(g_vfsMutex);
            InitMountsLocked();

            Resolved r;
            std::replace(path.begin(), path.end(), '/', '\\');
            std::string lower = Lower(path);

            if (lower.rfind("\\??\\", 0) == 0)
            {
                path.erase(0, 4);
                lower.erase(0, 4);
            }

            // Apply ObCreateSymbolicLink aliases (e.g. "\??\game:" -> "\Device\Cdrom0").
            for (const auto& [link, target] : g_symlinks)
            {
                if (lower.rfind(link, 0) == 0)
                {
                    path = target + path.substr(link.size());
                    lower = Lower(path);
                    break;
                }
            }

            fs::path root;
            std::string rest;
            if (relativeTo != nullptr)
            {
                root = *relativeTo;
                rest = path;
                r.mount = *relativeMount;
            }
            else
            {
                bool matched = false;
                for (const auto& [prefix, mount] : g_mounts)
                {
                    if (lower.rfind(prefix, 0) == 0 &&
                        (lower.size() == prefix.size() || lower[prefix.size()] == '\\' || prefix.back() == ':'))
                    {
                        root = mount.host;
                        rest = path.substr(prefix.size());
                        r.mount = mount;
                        matched = true;
                        break;
                    }
                }

                if (!matched)
                {
                    // Unknown "name:" drive (XamContentCreate save/content roots, etc.):
                    // map it to userdata/drives/<name>, writable.
                    const size_t colon = lower.find(':');
                    if (colon == std::string::npos || colon == 0 || lower.find('\\') < colon)
                        return r;
                    const std::string drive = lower.substr(0, colon);
                    Mount m{ g_userRoot / "drives" / drive, true, false };
                    fs::create_directories(m.host);
                    g_mounts.push_back({ drive + ":", m });
                    root = m.host;
                    rest = path.substr(colon + 1);
                    r.mount = m;
                }
            }

            const auto parts = SplitGuestPath(rest);
            bool found = false;
            r.host = ResolveCaseInsensitive(root, parts, found);
            r.ok = true;

            std::error_code ec;
            r.exists = found && fs::exists(r.host, ec);
            r.isDirectory = r.exists && fs::is_directory(r.host, ec);
            if (!r.exists && !parts.empty())
            {
                bool parentFound = false;
                std::vector<std::string> parent(parts.begin(), parts.end() - 1);
                fs::path p = ResolveCaseInsensitive(root, parent, parentFound);
                if (parentFound)
                    r.host = p / parts.back(); // create next to the real (case-corrected) parent
                r.parentExists = parentFound;
            }
            else
            {
                r.parentExists = true;
            }
            return r;
        }

        // ---- File objects -----------------------------------------------------
        struct FileObject final : KernelObject
        {
            std::mutex mutex;
            platform::FileHandle fd = platform::kInvalidFile;
            fs::path hostPath;
            std::string guestPath;
            Mount mount{};
            bool isDirectory = false;
            bool writable = false;
            bool deleteOnClose = false;
            uint64_t position = 0;

            std::vector<fs::directory_entry> entries;
            size_t entryIndex = 0;
            bool listed = false;

            uint32_t completionPort = 0; // NtSetInformationFile(FileCompletionInformation)
            uint32_t completionKey = 0;

            ~FileObject() override
            {
                platform::CloseFile(fd);
                if (deleteOnClose)
                {
                    std::error_code ec;
                    fs::remove(hostPath, ec);
                }
            }
            bool IsSignaled() const override { return true; }
            const char* TypeName() const override { return "File"; }
        };

        struct CompletionPacket
        {
            uint32_t key, context, status, information;
        };

        struct IoCompletionObject final : KernelObject
        {
            std::deque<CompletionPacket> packets; // protected by g_dispatchMutex
            bool IsSignaled() const override { return !packets.empty(); }
            const char* TypeName() const override { return "IoCompletion"; }
        };

        void PostCompletion(uint32_t portHandle, const CompletionPacket& packet)
        {
            auto port = LookupHandleAs<IoCompletionObject>(portHandle);
            if (!port)
                return;
            {
                std::lock_guard lock(g_dispatchMutex);
                port->packets.push_back(packet);
            }
            g_dispatchCv.notify_all();
        }

        // 100-ns intervals since 1601-01-01, as Windows and the Xbox kernel count time.
        uint64_t ToFiletime(fs::file_time_type t)
        {
#ifdef _MSC_VER
            // Microsoft's file_clock already counts 100-ns ticks since 1601 (it is FILETIME).
            return uint64_t(std::chrono::duration_cast<std::chrono::duration<int64_t, std::ratio<1, 10000000>>>(
                t.time_since_epoch()).count());
#else
            const auto sys = std::chrono::file_clock::to_sys(t);
            const auto ticks = std::chrono::duration_cast<std::chrono::nanoseconds>(sys.time_since_epoch()).count() / 100;
            return uint64_t(int64_t(ticks) + 116444736000000000ll);
#endif
        }

        struct HostStat
        {
            uint64_t size = 0, allocation = 0, ctime = 0, atime = 0, mtime = 0;
            uint32_t attributes = ATTR_NORMAL;
            uint64_t inode = 0;
            bool ok = false;
        };

        HostStat StatPath(const fs::path& p, bool disc)
        {
            HostStat s;
            std::error_code ec;
            const fs::file_status status = fs::status(p, ec);
            if (ec || !fs::exists(status))
                return s;
            const bool dir = fs::is_directory(status);
            s.ok = true;
            s.size = dir ? 0 : uint64_t(fs::file_size(p, ec));
            if (ec) s.size = 0;
            s.allocation = (s.size + 0x7FF) & ~0x7FFull; // 2 KiB disc sectors
            const auto written = fs::last_write_time(p, ec);
            s.mtime = ec ? 0 : ToFiletime(written);
            s.ctime = s.atime = s.mtime; // creation/access times are not portable; the game only compares these
            s.attributes = dir ? ATTR_DIRECTORY : ATTR_NORMAL;
            if (disc && !dir)
                s.attributes = ATTR_READONLY;
            // FileInternalInformation wants a stable per-file id: hash the lower-cased path.
            std::string key = p.generic_string();
            std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            s.inode = std::hash<std::string>{}(key);
            return s;
        }

        // FILE_NETWORK_OPEN_INFORMATION (0x38 bytes)
        void WriteNetworkOpenInfo(uint32_t out, const HostStat& s)
        {
            Write64(out + 0x00, s.ctime);
            Write64(out + 0x08, s.atime);
            Write64(out + 0x10, s.mtime);
            Write64(out + 0x18, s.mtime);
            Write64(out + 0x20, s.allocation);
            Write64(out + 0x28, s.size);
            Write32(out + 0x30, s.attributes);
            Write32(out + 0x34, 0);
        }

        void WriteIosb(uint32_t iosb, uint32_t st, uint32_t information)
        {
            if (iosb != 0)
            {
                Write32(iosb + 0, st);
                Write32(iosb + 4, information);
            }
        }

        // Shared by NtCreateFile and NtOpenFile.
        uint32_t OpenFileCommon(uint32_t handleOut, uint32_t access, uint32_t objectAttributes, uint32_t iosb,
            uint32_t disposition, uint32_t options)
        {
            const uint32_t rootHandle = Read32(objectAttributes + 0);
            const std::string guestPath = ReadAnsiString(Read32(objectAttributes + 4));

            std::shared_ptr<FileObject> root;
            if (rootHandle != 0)
            {
                root = LookupHandleAs<FileObject>(rootHandle);
                if (!root)
                    return status::INVALID_HANDLE;
            }

            const Resolved r = root ? ResolveGuestPath(guestPath, &root->hostPath, &root->mount)
                                    : ResolveGuestPath(guestPath, nullptr, nullptr);
            auto fail = [&](uint32_t st)
            {
                Log("NtCreateFile(\"%s\", disp=%u, opts=0x%X) -> %s : 0x%08X",
                    guestPath.c_str(), disposition, options, r.host.string().c_str(), st);
                WriteIosb(iosb, st, 0);
                return st;
            };

            if (!r.ok)
                return fail(status::OBJECT_PATH_NOT_FOUND);

            const bool wantDir = (options & FILE_DIRECTORY_FILE) != 0;
            const bool wantWrite = (access & WRITE_ACCESS_MASK) != 0;
            uint32_t information = INFO_OPENED;
            bool create = false, truncate = false;

            switch (disposition)
            {
            case FILE_OPEN:
                if (!r.exists) return fail(r.parentExists ? status::OBJECT_NAME_NOT_FOUND : status::OBJECT_PATH_NOT_FOUND);
                break;
            case FILE_CREATE:
                if (r.exists) return fail(status::OBJECT_NAME_COLLISION);
                create = true; information = INFO_CREATED;
                break;
            case FILE_OPEN_IF:
                if (!r.exists) { create = true; information = INFO_CREATED; }
                break;
            case FILE_OVERWRITE:
                if (!r.exists) return fail(status::OBJECT_NAME_NOT_FOUND);
                truncate = true; information = INFO_OVERWRITTEN;
                break;
            case FILE_SUPERSEDE:
            case FILE_OVERWRITE_IF:
                if (r.exists) { truncate = true; information = disposition == FILE_SUPERSEDE ? INFO_SUPERSEDED : INFO_OVERWRITTEN; }
                else { create = true; information = INFO_CREATED; }
                break;
            default:
                return fail(status::INVALID_PARAMETER);
            }

            if ((create || truncate) && !r.mount.writable)
                return fail(status::ACCESS_DENIED);
            if (create && !r.parentExists)
                return fail(status::OBJECT_PATH_NOT_FOUND);

            auto file = std::make_shared<FileObject>();
            file->hostPath = r.host;
            file->guestPath = guestPath;
            file->mount = r.mount;
            file->deleteOnClose = (options & FILE_DELETE_ON_CLOSE) != 0 && r.mount.writable;

            const bool isDir = r.exists ? r.isDirectory : wantDir;
            if (r.exists && wantDir && !r.isDirectory)
                return fail(status::NOT_A_DIRECTORY);
            if (r.exists && (options & FILE_NON_DIRECTORY_FILE) && r.isDirectory)
                return fail(status::FILE_IS_A_DIRECTORY);

            if (isDir)
            {
                std::error_code ec;
                if (create && !fs::create_directory(r.host, ec))
                    return fail(status::ACCESS_DENIED);
                file->isDirectory = true;
            }
            else
            {
                platform::OpenMode mode;
                if (wantWrite && r.mount.writable)
                {
                    mode.write = true;
                    file->writable = true;
                }
                else if (wantWrite)
                {
                    Log("note: \"%s\" opened for write on a read-only mount; opening read-only", guestPath.c_str());
                }
                mode.create = create;
                mode.truncate = truncate;

                file->fd = platform::OpenFile(r.host, mode);
                if (file->fd == platform::kInvalidFile)
                {
                    std::error_code ec;
                    return fail(fs::exists(r.host, ec) ? status::ACCESS_DENIED : status::OBJECT_NAME_NOT_FOUND);
                }
            }

            const uint32_t handle = CreateHandle(file);
            Write32(handleOut, handle);
            WriteIosb(iosb, status::SUCCESS, information);
            if (LogFileIo())
                Log("open \"%s\" -> %s = handle 0x%08X", guestPath.c_str(), r.host.string().c_str(), handle);
            return status::SUCCESS;
        }

        // Completion for read/write: IOSB first, then event, APC, completion port.
        uint32_t CompleteIo(FileObject& file, uint32_t st, uint32_t transferred, uint32_t iosb,
            const std::shared_ptr<EventObject>& event, uint32_t apcRoutine, uint32_t apcContext)
        {
            WriteIosb(iosb, st, transferred);
            if (event)
                SignalEvent(*event);
            if (apcRoutine != 0)
            {
                if (GuestThread* self = CurrentGuestThread())
                    QueueApc(*self, Apc{ apcRoutine, apcContext, iosb, 0 });
            }
            else if (file.completionPort != 0 && apcContext != 0)
            {
                PostCompletion(file.completionPort, { file.completionKey, apcContext, st, transferred });
            }

            const bool async = event || apcRoutine != 0 || file.completionPort != 0;
            if (async && ReportPending() && (st == status::SUCCESS || st == status::END_OF_FILE))
                return status::PENDING;
            return st;
        }

        uint64_t ResolveOffset(FileObject& file, uint32_t byteOffsetPtr, bool forWrite)
        {
            if (byteOffsetPtr == 0)
                return file.position;
            const int64_t v = int64_t(Read64(byteOffsetPtr));
            if (v == USE_FILE_POINTER_POSITION)
                return file.position;
            if (forWrite && v == WRITE_TO_END_OF_FILE)
            {
                const int64_t size = platform::FileSize(file.fd);
                return size < 0 ? 0 : uint64_t(size);
            }
            return uint64_t(v);
        }

        bool WildcardMatch(const char* pattern, const char* name)
        {
            // '*' and '?' only, case-insensitive. "*.*" matches everything.
            if (*pattern == '\0') return *name == '\0';
            if (*pattern == '*')
                return WildcardMatch(pattern + 1, name) || (*name && WildcardMatch(pattern, name + 1));
            if (*name == '\0') return false;
            if (*pattern == '?' || std::tolower((unsigned char)*pattern) == std::tolower((unsigned char)*name))
                return WildcardMatch(pattern + 1, name + 1);
            return false;
        }
    }

}

using namespace acme;

// NtCreateFile(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
//              PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
//              ULONG CreateDisposition, ULONG CreateOptions /* stack */)
PPC_FUNC(__imp__NtCreateFile)
{
    const uint32_t options = StackArg32(ctx, 8);
    ctx.r3.u64 = OpenFileCommon(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r10.u32, options);
}

// NtOpenFile(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, ULONG ShareAccess, ULONG OpenOptions)
PPC_FUNC(__imp__NtOpenFile)
{
    ctx.r3.u64 = OpenFileCommon(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, FILE_OPEN, ctx.r8.u32);
}

// NtReadFile(HANDLE, HANDLE Event, PIO_APC_ROUTINE, PVOID ApcContext, PIO_STATUS_BLOCK,
//            PVOID Buffer, ULONG Length, PLARGE_INTEGER ByteOffset)
PPC_FUNC(__imp__NtReadFile)
{
    const uint32_t handle = ctx.r3.u32, eventHandle = ctx.r4.u32, apcRoutine = ctx.r5.u32,
                   apcContext = ctx.r6.u32, iosb = ctx.r7.u32, buffer = ctx.r8.u32,
                   length = ctx.r9.u32, byteOffsetPtr = ctx.r10.u32;

    auto file = LookupHandleAs<FileObject>(handle);
    if (!file || file->isDirectory)
    {
        Log("NtReadFile on invalid handle 0x%08X", handle);
        ctx.r3.u64 = status::INVALID_HANDLE;
        return;
    }

    std::shared_ptr<EventObject> event;
    if (eventHandle != 0)
    {
        event = LookupHandleAs<EventObject>(eventHandle);
        if (event)
            ResetEvent(*event); // the kernel clears the event when the request is queued
    }

    uint32_t st = status::SUCCESS;
    uint32_t transferred = 0;
    uint64_t offset;
    {
        std::lock_guard lock(file->mutex);
        offset = ResolveOffset(*file, byteOffsetPtr, false);
        uint8_t* dst = ToHost(buffer);
        while (transferred < length)
        {
            const int64_t n = platform::ReadAt(file->fd, dst + transferred, length - transferred, offset + transferred);
            if (n < 0)
            {
                st = status::UNSUCCESSFUL;
                break;
            }
            if (n == 0)
                break;
            transferred += uint32_t(n);
        }
        if (st == status::SUCCESS && transferred == 0 && length != 0)
            st = status::END_OF_FILE;
        file->position = offset + transferred;
    }

    if (LogFileIo() || st != status::SUCCESS)
    {
        Log("NtReadFile(\"%s\", off=0x%llX, len=0x%X, ev=%08X, apc=%08X) -> 0x%08X, 0x%X bytes",
            file->guestPath.c_str(), (unsigned long long)offset, length, eventHandle, apcRoutine, st, transferred);
    }

    ctx.r3.u64 = CompleteIo(*file, st, transferred, iosb, event, apcRoutine, apcContext);
}

// NtWriteFile: same parameters as NtReadFile.
PPC_FUNC(__imp__NtWriteFile)
{
    const uint32_t handle = ctx.r3.u32, eventHandle = ctx.r4.u32, apcRoutine = ctx.r5.u32,
                   apcContext = ctx.r6.u32, iosb = ctx.r7.u32, buffer = ctx.r8.u32,
                   length = ctx.r9.u32, byteOffsetPtr = ctx.r10.u32;

    auto file = LookupHandleAs<FileObject>(handle);
    if (!file || file->isDirectory)
    {
        ctx.r3.u64 = status::INVALID_HANDLE;
        return;
    }
    std::shared_ptr<EventObject> event = eventHandle ? LookupHandleAs<EventObject>(eventHandle) : nullptr;
    if (event)
        ResetEvent(*event);

    uint32_t st = status::SUCCESS;
    uint32_t transferred = 0;
    if (!file->writable)
    {
        st = status::ACCESS_DENIED;
    }
    else
    {
        std::lock_guard lock(file->mutex);
        const uint64_t offset = ResolveOffset(*file, byteOffsetPtr, true);
        const uint8_t* src = ToHost(buffer);
        while (transferred < length)
        {
            const int64_t n = platform::WriteAt(file->fd, src + transferred, length - transferred, offset + transferred);
            if (n <= 0)
            {
                st = status::UNSUCCESSFUL;
                break;
            }
            transferred += uint32_t(n);
        }
        file->position = offset + transferred;
    }

    if (LogFileIo() || st != status::SUCCESS)
        Log("NtWriteFile(\"%s\", len=0x%X) -> 0x%08X", file->guestPath.c_str(), length, st);

    ctx.r3.u64 = CompleteIo(*file, st, transferred, iosb, event, apcRoutine, apcContext);
}

// NtQueryInformationFile(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG Length, FILE_INFORMATION_CLASS)
PPC_FUNC(__imp__NtQueryInformationFile)
{
    const uint32_t iosb = ctx.r4.u32, out = ctx.r5.u32, length = ctx.r6.u32, cls = ctx.r7.u32;
    auto file = LookupHandleAs<FileObject>(ctx.r3.u32);
    if (!file)
    {
        ctx.r3.u64 = status::INVALID_HANDLE;
        return;
    }

    const HostStat s = StatPath(file->hostPath, file->mount.disc);
    auto need = [&](uint32_t size)
    {
        if (length < size)
        {
            WriteIosb(iosb, status::INFO_LENGTH_MISMATCH, 0);
            ctx.r3.u64 = status::INFO_LENGTH_MISMATCH;
            return false;
        }
        return true;
    };

    uint32_t written = 0;
    switch (cls)
    {
    case 4: // FileBasicInformation
        if (!need(0x28)) return;
        Write64(out + 0x00, s.ctime); Write64(out + 0x08, s.atime);
        Write64(out + 0x10, s.mtime); Write64(out + 0x18, s.mtime);
        Write32(out + 0x20, s.attributes); Write32(out + 0x24, 0);
        written = 0x28;
        break;
    case 5: // FileStandardInformation
        if (!need(0x18)) return;
        Write64(out + 0x00, s.allocation); Write64(out + 0x08, s.size);
        Write32(out + 0x10, 1); Write8(out + 0x14, 0); Write8(out + 0x15, file->isDirectory ? 1 : 0);
        Write16(out + 0x16, 0);
        written = 0x18;
        break;
    case 6: // FileInternalInformation
        if (!need(8)) return;
        Write64(out, s.inode);
        written = 8;
        break;
    case 14: // FilePositionInformation
        if (!need(8)) return;
        { std::lock_guard lock(file->mutex); Write64(out, file->position); }
        written = 8;
        break;
    case 17: // FileAlignmentInformation
        if (!need(4)) return;
        Write32(out, 0);
        written = 4;
        break;
    case 20: // FileEndOfFileInformation
        if (!need(8)) return;
        Write64(out, s.size);
        written = 8;
        break;
    case 34: // FileNetworkOpenInformation
        if (!need(0x38)) return;
        WriteNetworkOpenInfo(out, s);
        written = 0x38;
        break;
    default:
        Log("NtQueryInformationFile: class %u not implemented (\"%s\")", cls, file->guestPath.c_str());
        WriteIosb(iosb, status::NOT_IMPLEMENTED, 0);
        ctx.r3.u64 = status::NOT_IMPLEMENTED;
        return;
    }
    WriteIosb(iosb, status::SUCCESS, written);
    ctx.r3.u64 = status::SUCCESS;
}

// NtSetInformationFile(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG Length, FILE_INFORMATION_CLASS)
PPC_FUNC(__imp__NtSetInformationFile)
{
    const uint32_t iosb = ctx.r4.u32, in = ctx.r5.u32, cls = ctx.r7.u32;
    auto file = LookupHandleAs<FileObject>(ctx.r3.u32);
    if (!file)
    {
        ctx.r3.u64 = status::INVALID_HANDLE;
        return;
    }

    uint32_t st = status::SUCCESS;
    switch (cls)
    {
    case 4:  // FileBasicInformation: timestamps/attributes, ignored
    case 19: // FileAllocationInformation: preallocation hint, ignored
        break;
    case 13: // FileDispositionInformation { BOOLEAN DeleteFile; }
        file->deleteOnClose = Read8(in) != 0 && file->mount.writable;
        break;
    case 14: // FilePositionInformation
    {
        std::lock_guard lock(file->mutex);
        file->position = Read64(in);
        break;
    }
    case 20: // FileEndOfFileInformation
        if (!file->writable || !platform::Truncate(file->fd, Read64(in)))
            st = status::ACCESS_DENIED;
        break;
    case 30: // FileCompletionInformation { HANDLE Port; PVOID Key; }
        file->completionPort = Read32(in);
        file->completionKey = Read32(in + 4);
        break;
    default:
        Log("NtSetInformationFile: class %u not implemented (\"%s\")", cls, file->guestPath.c_str());
        st = status::NOT_IMPLEMENTED;
        break;
    }
    WriteIosb(iosb, st, 0);
    ctx.r3.u64 = st;
}

// NtQueryFullAttributesFile(POBJECT_ATTRIBUTES, PFILE_NETWORK_OPEN_INFORMATION)
PPC_FUNC(__imp__NtQueryFullAttributesFile)
{
    const uint32_t objectAttributes = ctx.r3.u32, out = ctx.r4.u32;
    const std::string guestPath = ReadAnsiString(Read32(objectAttributes + 4));
    std::shared_ptr<FileObject> root;
    if (uint32_t rh = Read32(objectAttributes); rh != 0)
        root = LookupHandleAs<FileObject>(rh);

    const Resolved r = root ? ResolveGuestPath(guestPath, &root->hostPath, &root->mount)
                            : ResolveGuestPath(guestPath, nullptr, nullptr);
    if (!r.ok || !r.exists)
    {
        if (LogFileIo())
            Log("NtQueryFullAttributesFile(\"%s\") -> not found", guestPath.c_str());
        ctx.r3.u64 = status::OBJECT_NAME_NOT_FOUND;
        return;
    }
    WriteNetworkOpenInfo(out, StatPath(r.host, r.mount.disc));
    ctx.r3.u64 = status::SUCCESS;
}

// NtQueryVolumeInformationFile(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG Length, FS_INFORMATION_CLASS)
PPC_FUNC(__imp__NtQueryVolumeInformationFile)
{
    const uint32_t iosb = ctx.r4.u32, out = ctx.r5.u32, length = ctx.r6.u32, cls = ctx.r7.u32;
    auto file = LookupHandleAs<FileObject>(ctx.r3.u32);
    if (!file)
    {
        ctx.r3.u64 = status::INVALID_HANDLE;
        return;
    }

    uint32_t st = status::SUCCESS, written = 0;
    if (cls == 3 && length >= 0x18) // FileFsSizeInformation
    {
        std::error_code ec;
        const auto space = fs::space(file->mount.host, ec);
        const uint64_t unit = 0x4000; // 16 KiB clusters
        Write64(out + 0x00, ec ? 0x100000 : space.capacity / unit);
        Write64(out + 0x08, ec ? 0x100000 : (file->mount.writable ? space.available / unit : 0));
        Write32(out + 0x10, uint32_t(unit / 0x800));
        Write32(out + 0x14, 0x800);
        written = 0x18;
    }
    else if (cls == 5 && length >= 0x10) // FileFsAttributeInformation
    {
        const char* name = file->mount.disc ? "GDFX" : "FATX";
        Write32(out + 0x0, 0);
        Write32(out + 0x4, 255);
        Write32(out + 0x8, 4);
        std::memcpy(ToHost(out + 0xC), name, 4);
        written = 0x10;
    }
    else
    {
        Log("NtQueryVolumeInformationFile: class %u (len %u) not implemented", cls, length);
        st = status::NOT_IMPLEMENTED;
    }
    WriteIosb(iosb, st, written);
    ctx.r3.u64 = st;
}

// NtQueryDirectoryFile(HANDLE, HANDLE Event, PIO_APC_ROUTINE, PVOID ApcContext, PIO_STATUS_BLOCK,
//                      PFILE_DIRECTORY_INFORMATION, ULONG Length, PANSI_STRING FileMask,
//                      BOOLEAN RestartScan /* stack */)
// Returns one entry per call; that is valid and keeps the buffer logic simple.
PPC_FUNC(__imp__NtQueryDirectoryFile)
{
    const uint32_t iosb = ctx.r7.u32, out = ctx.r8.u32, length = ctx.r9.u32, maskPtr = ctx.r10.u32;
    const bool restart = (StackArg32(ctx, 8) & 0xFF) != 0;

    auto dir = LookupHandleAs<FileObject>(ctx.r3.u32);
    if (!dir || !dir->isDirectory)
    {
        ctx.r3.u64 = status::INVALID_HANDLE;
        return;
    }

    std::string mask = maskPtr ? ReadAnsiString(maskPtr) : "*";
    if (mask.empty() || mask == "*.*")
        mask = "*";

    std::lock_guard lock(dir->mutex);
    if (!dir->listed || restart)
    {
        dir->entries.clear();
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(dir->hostPath, ec))
            dir->entries.push_back(e);
        std::sort(dir->entries.begin(), dir->entries.end(),
            [](const auto& a, const auto& b) { return Lower(a.path().filename().string()) < Lower(b.path().filename().string()); });
        dir->entryIndex = 0;
        dir->listed = true;
    }

    while (dir->entryIndex < dir->entries.size())
    {
        const auto& entry = dir->entries[dir->entryIndex];
        const std::string name = entry.path().filename().string();
        if (!WildcardMatch(mask.c_str(), name.c_str()))
        {
            dir->entryIndex++;
            continue;
        }

        const uint32_t needed = 0x40 + uint32_t(name.size());
        if (length < needed)
        {
            WriteIosb(iosb, status::BUFFER_OVERFLOW, 0);
            ctx.r3.u64 = status::BUFFER_OVERFLOW;
            return;
        }

        const HostStat s = StatPath(entry.path(), dir->mount.disc);
        Write32(out + 0x00, 0);                       // NextEntryOffset: single entry
        Write32(out + 0x04, uint32_t(dir->entryIndex));
        Write64(out + 0x08, s.ctime);
        Write64(out + 0x10, s.atime);
        Write64(out + 0x18, s.mtime);
        Write64(out + 0x20, s.mtime);
        Write64(out + 0x28, s.size);
        Write64(out + 0x30, s.allocation);
        Write32(out + 0x38, s.attributes);
        Write32(out + 0x3C, uint32_t(name.size()));
        std::memcpy(ToHost(out + 0x40), name.data(), name.size()); // ANSI, not NUL-terminated
        dir->entryIndex++;

        WriteIosb(iosb, status::SUCCESS, needed);
        ctx.r3.u64 = status::SUCCESS;
        return;
    }

    WriteIosb(iosb, status::NO_MORE_FILES, 0);
    ctx.r3.u64 = status::NO_MORE_FILES;
}

// NtFlushBuffersFile(HANDLE, PIO_STATUS_BLOCK)
PPC_FUNC(__imp__NtFlushBuffersFile)
{
    if (auto file = LookupHandleAs<FileObject>(ctx.r3.u32); file && file->fd != platform::kInvalidFile && file->writable)
        platform::Flush(file->fd);
    WriteIosb(ctx.r4.u32, status::SUCCESS, 0);
    ctx.r3.u64 = status::SUCCESS;
}

// ObCreateSymbolicLink(PANSI_STRING LinkName, PANSI_STRING DeviceName)
PPC_FUNC(__imp__ObCreateSymbolicLink)
{
    std::string link = Lower(ReadAnsiString(ctx.r3.u32));
    std::string target = Lower(ReadAnsiString(ctx.r4.u32));
    if (link.rfind("\\??\\", 0) == 0)
        link.erase(0, 4);
    Log("ObCreateSymbolicLink(\"%s\" -> \"%s\")", link.c_str(), target.c_str());
    {
        std::lock_guard lock(g_vfsMutex);
        g_symlinks[link] = target;
    }
    ctx.r3.u64 = status::SUCCESS;
}

// ObDeleteSymbolicLink(PANSI_STRING LinkName)
PPC_FUNC(__imp__ObDeleteSymbolicLink)
{
    std::string link = Lower(ReadAnsiString(ctx.r3.u32));
    if (link.rfind("\\??\\", 0) == 0)
        link.erase(0, 4);
    {
        std::lock_guard lock(g_vfsMutex);
        g_symlinks.erase(link);
    }
    ctx.r3.u64 = status::SUCCESS;
}

// ---- I/O completion ports ------------------------------------------------

// NtCreateIoCompletion(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, ULONG Count)
PPC_FUNC(__imp__NtCreateIoCompletion)
{
    Write32(ctx.r3.u32, CreateHandle(std::make_shared<IoCompletionObject>()));
    ctx.r3.u64 = status::SUCCESS;
}

// NtSetIoCompletion(HANDLE, PVOID Key, PVOID Context, NTSTATUS, ULONG_PTR Information)
PPC_FUNC(__imp__NtSetIoCompletion)
{
    PostCompletion(ctx.r3.u32, { ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32 });
    ctx.r3.u64 = status::SUCCESS;
}

// NtRemoveIoCompletion(HANDLE, PVOID* Key, PVOID* Context, PIO_STATUS_BLOCK, PLARGE_INTEGER Timeout)
PPC_FUNC(__imp__NtRemoveIoCompletion)
{
    auto port = LookupHandleAs<IoCompletionObject>(ctx.r3.u32);
    if (!port)
    {
        ctx.r3.u64 = status::INVALID_HANDLE;
        return;
    }
    const auto deadline = DeadlineFromGuestTimeout(ctx.r7.u32);

    CompletionPacket packet{};
    {
        std::unique_lock lock(g_dispatchMutex);
        auto ready = [&] { return !port->packets.empty(); };
        if (deadline)
        {
            if (!g_dispatchCv.wait_until(lock, *deadline, ready))
            {
                ctx.r3.u64 = status::TIMEOUT;
                return;
            }
        }
        else
        {
            g_dispatchCv.wait(lock, ready);
        }
        packet = port->packets.front();
        port->packets.pop_front();
    }

    if (ctx.r4.u32) Write32(ctx.r4.u32, packet.key);
    if (ctx.r5.u32) Write32(ctx.r5.u32, packet.context);
    WriteIosb(ctx.r6.u32, packet.status, packet.information);
    ctx.r3.u64 = status::SUCCESS;
}
