#include "runtime/platform.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#include <process.h>
#else
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace acme::platform
{
    namespace
    {
        FaultDescriber g_describe = nullptr;

        struct ThreadStart
        {
            void (*fn)(void*);
            void* arg;
        };
    }

#ifdef _WIN32
    // =============================================================================
    //  Windows
    // =============================================================================
    const FileHandle kInvalidFile = INVALID_HANDLE_VALUE;

    void* ReserveMemory(size_t size)
    {
        // Committed up front so the generated code can touch any guest address;
        // Windows only backs a committed page with RAM once it is written.
        return VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }

    void ProtectNoAccess(void* address, size_t size)
    {
        DWORD old = 0;
        VirtualProtect(address, size, PAGE_NOACCESS, &old);
    }

    FileHandle OpenFile(const std::filesystem::path& path, const OpenMode& mode)
    {
        DWORD disposition = OPEN_EXISTING;
        if (mode.create && mode.truncate) disposition = CREATE_ALWAYS;
        else if (mode.create) disposition = OPEN_ALWAYS;
        else if (mode.truncate) disposition = TRUNCATE_EXISTING;
        const DWORD access = GENERIC_READ | (mode.write ? GENERIC_WRITE : 0);
        return CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
    }

    void CloseFile(FileHandle file)
    {
        if (file != kInvalidFile)
            CloseHandle(file);
    }

    int64_t ReadAt(FileHandle file, void* buffer, size_t size, uint64_t offset)
    {
        uint8_t* p = static_cast<uint8_t*>(buffer);
        int64_t total = 0;
        while (size > 0)
        {
            OVERLAPPED ov{};
            ov.Offset = DWORD(offset);
            ov.OffsetHigh = DWORD(offset >> 32);
            const DWORD chunk = DWORD(size > 0x40000000 ? 0x40000000 : size);
            DWORD got = 0;
            if (!ReadFile(file, p, chunk, &got, &ov))
            {
                if (GetLastError() == ERROR_HANDLE_EOF)
                    break;
                return total > 0 ? total : -1;
            }
            if (got == 0)
                break;
            p += got; offset += got; size -= got; total += got;
        }
        return total;
    }

    int64_t WriteAt(FileHandle file, const void* buffer, size_t size, uint64_t offset)
    {
        const uint8_t* p = static_cast<const uint8_t*>(buffer);
        int64_t total = 0;
        while (size > 0)
        {
            OVERLAPPED ov{};
            ov.Offset = DWORD(offset);
            ov.OffsetHigh = DWORD(offset >> 32);
            const DWORD chunk = DWORD(size > 0x40000000 ? 0x40000000 : size);
            DWORD put = 0;
            if (!WriteFile(file, p, chunk, &put, &ov) || put == 0)
                return total > 0 ? total : -1;
            p += put; offset += put; size -= put; total += put;
        }
        return total;
    }

    int64_t FileSize(FileHandle file)
    {
        LARGE_INTEGER size;
        return GetFileSizeEx(file, &size) ? int64_t(size.QuadPart) : -1;
    }

    bool Truncate(FileHandle file, uint64_t size)
    {
        FILE_END_OF_FILE_INFO info{};
        info.EndOfFile.QuadPart = LONGLONG(size);
        return SetFileInformationByHandle(file, FileEndOfFileInfo, &info, sizeof(info)) != 0;
    }

    bool Flush(FileHandle file) { return FlushFileBuffers(file) != 0; }

    std::string LastErrorMessage()
    {
        const DWORD code = GetLastError();
        char buffer[256] = {};
        FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0,
            buffer, sizeof(buffer), nullptr);
        std::string s = buffer;
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
            s.pop_back();
        return s.empty() ? "error " + std::to_string(code) : s;
    }

    namespace
    {
        unsigned __stdcall ThreadMain(void* p)
        {
            ThreadStart start = *static_cast<ThreadStart*>(p);
            delete static_cast<ThreadStart*>(p);
            start.fn(start.arg);
            return 0;
        }
    }

    bool StartThread(Thread& thread, size_t stackSize, void (*fn)(void*), void* arg)
    {
        auto* start = new ThreadStart{ fn, arg };
        const uintptr_t h = _beginthreadex(nullptr, unsigned(stackSize), ThreadMain, start,
            STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (h == 0)
        {
            delete start;
            return false;
        }
        thread.handle = reinterpret_cast<void*>(h);
        return true;
    }

    void JoinThread(Thread& thread)
    {
        if (thread.handle == nullptr)
            return;
        WaitForSingleObject(thread.handle, INFINITE);
        CloseHandle(thread.handle);
        thread.handle = nullptr;
    }

    void SetEnv(const char* name, const char* value) { _putenv_s(name, value); }
    uint32_t ProcessId() { return uint32_t(GetCurrentProcessId()); }

    bool ReadStdinLine(std::string& line)
    {
        line.clear();
        HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
        if (in == nullptr || in == INVALID_HANDLE_VALUE)
            return false;
        bool any = false;
        for (;;)
        {
            char c;
            DWORD got = 0;
            if (!ReadFile(in, &c, 1, &got, nullptr) || got == 0)
                return any;
            any = true;
            if (c == '\n')
                break;
            if (c != '\r')
                line.push_back(c);
        }
        return true;
    }

    std::filesystem::path ExecutableDirectory()
    {
        wchar_t buffer[MAX_PATH * 4];
        const DWORD n = GetModuleFileNameW(nullptr, buffer, DWORD(std::size(buffer)));
        return std::filesystem::path(std::wstring(buffer, n)).parent_path();
    }

    void PrintBacktrace()
    {
        HANDLE process = GetCurrentProcess();
        static bool symbolsReady = false;
        if (!symbolsReady)
        {
            SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
            symbolsReady = SymInitialize(process, nullptr, TRUE) != 0;
        }
        void* frames[64];
        const USHORT n = CaptureStackBackTrace(0, 64, frames, nullptr);
        alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + 256];
        auto* symbol = reinterpret_cast<SYMBOL_INFO*>(storage);
        for (USHORT i = 0; i < n; i++)
        {
            const DWORD64 address = DWORD64(reinterpret_cast<uintptr_t>(frames[i]));
            HMODULE module = nullptr;
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCSTR>(frames[i]), &module);
            char moduleName[MAX_PATH] = "?";
            if (module)
            {
                GetModuleFileNameA(module, moduleName, MAX_PATH);
                if (const char* slash = std::strrchr(moduleName, '\\'))
                    std::memmove(moduleName, slash + 1, std::strlen(slash));
            }
            std::memset(storage, 0, sizeof(storage));
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = 255;
            DWORD64 displacement = 0;
            const uintptr_t offset = module ? uintptr_t(address) - reinterpret_cast<uintptr_t>(module) : 0;
            if (symbolsReady && SymFromAddr(process, address, &displacement, symbol))
                std::fprintf(stderr, "  %s+0x%zX  %s+0x%llX\n", moduleName, size_t(offset), symbol->Name,
                    (unsigned long long)displacement);
            else
                std::fprintf(stderr, "  %s+0x%zX\n", moduleName, size_t(offset));
        }
        std::fflush(stderr);
    }

    namespace
    {
        LONG WINAPI UnhandledFilter(EXCEPTION_POINTERS* info)
        {
            const DWORD code = info->ExceptionRecord->ExceptionCode;
            uintptr_t fault = 0;
            const char* reason = "Unhandled exception";
            switch (code)
            {
            case EXCEPTION_ACCESS_VIOLATION:
                reason = "Access violation (segmentation fault)";
                fault = uintptr_t(info->ExceptionRecord->ExceptionInformation[1]);
                break;
            case EXCEPTION_IN_PAGE_ERROR: reason = "In-page error"; break;
            case EXCEPTION_STACK_OVERFLOW: reason = "Stack overflow"; break;
            case EXCEPTION_ILLEGAL_INSTRUCTION: reason = "Illegal instruction"; break;
            case EXCEPTION_BREAKPOINT: reason = "Trace/breakpoint trap"; break;
            case EXCEPTION_INT_DIVIDE_BY_ZERO: reason = "Integer divide by zero"; break;
            default: break;
            }
            std::fprintf(stderr, "\n(exception code 0x%08lX)\n", (unsigned long)code);
            if (g_describe)
                g_describe(fault, reason);
            PrintBacktrace();
            return EXCEPTION_EXECUTE_HANDLER;
        }

        void AbortHandler(int)
        {
            if (g_describe)
                g_describe(0, "Aborted");
            PrintBacktrace();
            std::_Exit(3);
        }
    }

    void InstallCrashHandler(FaultDescriber describe)
    {
        g_describe = describe;
        SetUnhandledExceptionFilter(UnhandledFilter);
        std::signal(SIGABRT, AbortHandler);
#ifdef _MSC_VER
        // No "abort() has been called" dialog box: report on the console instead.
        _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        PrepareThreadForCrashes();
    }

    void PrepareThreadForCrashes()
    {
        // Keep 64 KiB usable after a stack overflow so the report can print.
        ULONG guarantee = 64 * 1024;
        SetThreadStackGuarantee(&guarantee);
    }

#else
    // =============================================================================
    //  Linux
    // =============================================================================
    const FileHandle kInvalidFile = -1;

    void* ReserveMemory(size_t size)
    {
        // MAP_NORESERVE: Linux only commits the pages that are touched.
        void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        return p == MAP_FAILED ? nullptr : p;
    }

    void ProtectNoAccess(void* address, size_t size) { mprotect(address, size, PROT_NONE); }

    FileHandle OpenFile(const std::filesystem::path& path, const OpenMode& mode)
    {
        int flags = O_CLOEXEC | (mode.write ? O_RDWR : O_RDONLY);
        if (mode.create) flags |= O_CREAT;
        if (mode.truncate) flags |= O_TRUNC;
        return open(path.c_str(), flags, 0644);
    }

    void CloseFile(FileHandle file)
    {
        if (file >= 0)
            close(file);
    }

    int64_t ReadAt(FileHandle file, void* buffer, size_t size, uint64_t offset)
    {
        uint8_t* p = static_cast<uint8_t*>(buffer);
        int64_t total = 0;
        while (size > 0)
        {
            const ssize_t n = pread(file, p, size, off_t(offset));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return total > 0 ? total : -1;
            if (n == 0) break;
            p += n; offset += uint64_t(n); size -= size_t(n); total += n;
        }
        return total;
    }

    int64_t WriteAt(FileHandle file, const void* buffer, size_t size, uint64_t offset)
    {
        const uint8_t* p = static_cast<const uint8_t*>(buffer);
        int64_t total = 0;
        while (size > 0)
        {
            const ssize_t n = pwrite(file, p, size, off_t(offset));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return total > 0 ? total : -1;
            p += n; offset += uint64_t(n); size -= size_t(n); total += n;
        }
        return total;
    }

    int64_t FileSize(FileHandle file)
    {
        struct stat st{};
        return fstat(file, &st) == 0 ? int64_t(st.st_size) : -1;
    }

    bool Truncate(FileHandle file, uint64_t size) { return ftruncate(file, off_t(size)) == 0; }
    bool Flush(FileHandle file) { return fdatasync(file) == 0; }
    std::string LastErrorMessage() { return std::strerror(errno); }

    namespace
    {
        void* ThreadMain(void* p)
        {
            ThreadStart start = *static_cast<ThreadStart*>(p);
            delete static_cast<ThreadStart*>(p);
            start.fn(start.arg);
            return nullptr;
        }
    }

    bool StartThread(Thread& thread, size_t stackSize, void (*fn)(void*), void* arg)
    {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, stackSize);
        auto* start = new ThreadStart{ fn, arg };
        auto* handle = new pthread_t{};
        const int rc = pthread_create(handle, &attr, ThreadMain, start);
        pthread_attr_destroy(&attr);
        if (rc != 0)
        {
            delete start;
            delete handle;
            return false;
        }
        thread.handle = handle;
        return true;
    }

    void JoinThread(Thread& thread)
    {
        if (thread.handle == nullptr)
            return;
        auto* handle = static_cast<pthread_t*>(thread.handle);
        pthread_join(*handle, nullptr);
        delete handle;
        thread.handle = nullptr;
    }

    void SetEnv(const char* name, const char* value) { setenv(name, value, 1); }
    uint32_t ProcessId() { return uint32_t(getpid()); }

    bool ReadStdinLine(std::string& line)
    {
        line.clear();
        bool any = false;
        for (;;)
        {
            char c;
            const ssize_t got = read(STDIN_FILENO, &c, 1);
            if (got < 0 && errno == EINTR)
                continue;
            if (got <= 0)
                return any;
            any = true;
            if (c == '\n')
                break;
            if (c != '\r')
                line.push_back(c);
        }
        return true;
    }

    std::filesystem::path ExecutableDirectory()
    {
        std::error_code ec;
        const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
        return ec ? std::filesystem::current_path() : exe.parent_path();
    }

    void PrintBacktrace()
    {
        void* frames[64];
        const int n = backtrace(frames, 64);
        backtrace_symbols_fd(frames, n, STDERR_FILENO);
        std::fflush(stderr);
    }

    namespace
    {
        void Handler(int sig, siginfo_t* info, void*)
        {
            const uintptr_t fault = (sig == SIGSEGV || sig == SIGBUS) ? reinterpret_cast<uintptr_t>(info->si_addr) : 0;
            const char* reason = sig == SIGTRAP ? "Trace/breakpoint trap" : strsignal(sig);
            if (g_describe)
                g_describe(fault, reason);
            PrintBacktrace();
            signal(sig, SIG_DFL);
            raise(sig);
        }
    }

    void InstallCrashHandler(FaultDescriber describe)
    {
        g_describe = describe;
        PrepareThreadForCrashes();
        struct sigaction sa{};
        sa.sa_sigaction = Handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        for (int sig : { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, SIGABRT })
            sigaction(sig, &sa, nullptr);
    }

    void PrepareThreadForCrashes()
    {
        // The handler runs on its own stack so a host stack overflow (deep
        // guest recursion) is reported too. sigaltstack is per thread.
        constexpr size_t kSize = 256 * 1024;
        stack_t ss{};
        ss.ss_sp = new uint8_t[kSize];
        ss.ss_size = kSize;
        sigaltstack(&ss, nullptr);
    }
#endif
}
