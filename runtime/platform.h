#pragma once
// The operating-system layer: everything that differs between Windows and
// Linux lives behind these functions (platform.cpp). No generated code and
// no guest headers are needed here, so the installer and tests use it too.
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace acme::platform
{
    // ---- Memory -----------------------------------------------------------------
    // Reserves `size` bytes of zeroed, read/write address space. Pages only use
    // RAM once touched. Returns nullptr on failure.
    void* ReserveMemory(size_t size);
    // Makes a range inaccessible (guest null-pointer guard).
    void ProtectNoAccess(void* address, size_t size);

    // ---- Files ------------------------------------------------------------------
#ifdef _WIN32
    using FileHandle = void*; // HANDLE
#else
    using FileHandle = int;   // file descriptor
#endif
    extern const FileHandle kInvalidFile;

    struct OpenMode
    {
        bool write = false;
        bool create = false;   // create if missing
        bool truncate = false; // empty it on open
    };
    FileHandle OpenFile(const std::filesystem::path& path, const OpenMode& mode);
    void CloseFile(FileHandle file);
    // Positional I/O. Return the bytes transferred, or -1 on error. They do not
    // move a file pointer, so threads can share a handle.
    int64_t ReadAt(FileHandle file, void* buffer, size_t size, uint64_t offset);
    int64_t WriteAt(FileHandle file, const void* buffer, size_t size, uint64_t offset);
    int64_t FileSize(FileHandle file); // -1 on error
    bool Truncate(FileHandle file, uint64_t size);
    bool Flush(FileHandle file);
    std::string LastErrorMessage();

    // ---- Threads ----------------------------------------------------------------
    struct Thread
    {
        void* handle = nullptr;
    };
    // Starts fn(arg) on a new thread with `stackSize` bytes of stack.
    bool StartThread(Thread& thread, size_t stackSize, void (*fn)(void*), void* arg);
    void JoinThread(Thread& thread);

    // ---- Process ----------------------------------------------------------------
    void SetEnv(const char* name, const char* value);
    uint32_t ProcessId();
    // Directory holding the running executable.
    std::filesystem::path ExecutableDirectory();

    // One line from standard input, without the line ending; false at end of
    // input. Reads the OS handle directly, not through std::cin or stdio, so a
    // thread blocked here holds no C runtime lock (exit() on Windows would
    // otherwise wait for it forever). Use only this to read stdin.
    bool ReadStdinLine(std::string& line);

    // ---- Crash reporting --------------------------------------------------------
    // `describe` is called with the faulting address (0 if unknown) and a short
    // reason, then a backtrace is printed. Installs process-wide handlers.
    using FaultDescriber = void (*)(uintptr_t faultAddress, const char* reason);
    void InstallCrashHandler(FaultDescriber describe);
    // Call at the start of every host thread so stack overflows are reported.
    void PrepareThreadForCrashes();
    void PrintBacktrace();
}
