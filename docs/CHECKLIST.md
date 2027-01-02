# Acme Arsenal (575207D2): helper addresses and early-boot debugging

All paths are relative to the project root. "Codegen" means `./build.sh` steps 4–5 (XenonAnalyse + XenonRecomp). Re-run it after **every** TOML change: hooks, function boundaries and helper addresses only take effect in newly generated C++.

---

## 1. Register save/restore helpers (required before the first codegen)

### 1.1 Automatic (try this first)
```sh
./build.sh --tools-only
./build.sh --find-helpers            # prints 8 lines, or NOT FOUND / AMBIGUOUS
./build.sh --find-helpers --autofill # writes them into config/575207D2.toml (only keys still 0x0)
```
`find_helpers` loads the XEX with the same XenonUtils loader XenonRecomp uses and checks each helper's **entire** body (all 18 or 64 store/load instructions plus the trailing `blr`), so a hit is reliable. If all 8 resolve, skip to section 2.

### 1.2 Ghidra setup
- [ ] Install an XEX loader extension (for example XEXLoaderWV) matching your Ghidra version, and restart Ghidra.
- [ ] Import `game/default.xex`. The loader decompresses it and maps it at `0x82000000`. Let auto-analysis finish.
- [ ] Script Manager → *Manage Script Directories* → add `tools/ghidra/`. Run **FindXenonHelpers**. It labels `__savegprlr_14` and the others, creates functions there, and prints TOML lines in the console.

### 1.3 Manual search (if a helper is NOT FOUND or AMBIGUOUS)
*Search → Memory*, hex mode, big-endian. Search only in `.text`.

| TOML key | Pattern | Verify at the hit |
|---|---|---|
| `savegprlr_14_address` | `F9 C1 FF 68` | next: `std r15,-0x90(r1)` … `std r31,-0x10(r1)`, `stw r12,-0x8(r1)`, `blr` |
| `restgprlr_14_address` | `E9 C1 FF 68` | `ld r15..r31`, `lwz r12,-0x8(r1)`, `mtlr r12`, `blr` |
| `savefpr_14_address` | `D9 CC FF 70` | `stfd f15,-0x88(r12)` … `stfd f31,-0x8(r12)`, `blr` |
| `restfpr_14_address` | `C9 CC FF 70` | `lfd f15..f31`, `blr` |
| `savevmx_14_address` | `39 60 FE E0 7D CB 61 CE` | 18 × (`li r11,X` ; `stvx vN,r11,r12`), X += 0x10, then `blr` |
| `restvmx_14_address` | `39 60 FE E0 7D CB 60 CE` | same with `lvx` |
| `savevmx_64_address` | `39 60 FC 00 10 0B 61 CB` | 64 × (`li` ; `stvx128`), then `blr` |
| `restvmx_64_address` | `39 60 FC 00 10 0B 60 CB` | same with `lvx128` |

Sanity checks:
- [ ] The address is the **first** instruction (`_14` / `_64` entry), 4-byte aligned, inside `.text`.
- [ ] *References → Show References To* the address ± a few instructions: hundreds of callers `bl` into the middle of the run (`__savegprlr_14 + 4*(N-14)`). A real helper has many xrefs; a lookalike inside a function has none.
- [ ] `savegprlr_14 + 0x50 == restgprlr_14` is typical (they are adjacent in the CRT).
- [ ] If a pattern truly does not exist, first make sure you are scanning the XEX that codegen uses (the patched one if you configured a TU). The XDK CRT normally links all eight. Do not leave a key at zero: XenonRecomp only prints an error, and every call into that helper is then recompiled as an ordinary function, which is silently wrong.

### 1.4 Optional: `setjmp` / `longjmp`
- [ ] Find the `RtlUnwind` import thunk (Symbol Tree → Imports, or `__imp__RtlUnwind` in `ppc/ppc_recomp_shared.h` after a first codegen). `longjmp` is usually its only or main caller. `setjmp` is usually right after it and stores r1, r2, r13–r31 and LR into the buffer in r3.
- [ ] Only fill them in if the game calls them (crashes inside code that restores r1 from a buffer are the symptom). Uncomment **both** keys.

### 1.5 Exception-handler data (`invalid_instructions`)
- [ ] Find `__CxxFrameHandler` (and `__C_specific_handler` if present). Each EH-using function is followed by 8 bytes `{ handler address, scope table }` in `.text`. XenonRecomp decodes them as instructions and splits functions wrongly.
- [ ] For each handler address `H`, add `{ data = H, size = 8 }` to `invalid_instructions`.
- [ ] Symptom that you need this: XenonRecomp log lines about unknown instructions at addresses right after a `blr`, or functions that start in the middle of data.

---

## 2. Codegen and first boot

### 2.1 Build
```sh
./build.sh            # analyse, codegen, compile
./bin/AcmeArsenalRecomp 2>&1 | tee boot.log
```
On Windows: `.\build.ps1`, then `.\bin\AcmeArsenalRecomp.exe 2>&1 | Tee-Object boot.log`.
Build and debug on Linux or Windows; the generated code and the runtime are the same.
- [ ] Read `build/xenonrecomp.log`. Each "unimplemented instruction" becomes a `__builtin_debugtrap()` at that address. Note them; you will hit them as SIGTRAP.
- [ ] `game/` must contain the **whole extracted disc** (`default.xex` at its root), not only the XEX. It is mounted as `game:\`, `d:\` and `\Device\Cdrom0\`.

### 2.2 Reading the boot log: what is normal
- `unimplemented import X(...) -> returning 0`: logged once per import. Harmless until one of them is the last line before a crash. Then implement it with `PPC_FUNC(__imp__X)` in `runtime/kernel/*.cpp`. The weak stub in `build/generated/import_stubs.cpp` is dropped automatically.
- `variable import ... zero-filled`: a data export the runtime does not know. If the game reads a field from it, initialise it in `CreateImportVariable` (`runtime/kernel/misc.cpp`).
- `thread name: "..."`: the game naming its threads (exception 0x406D1388, handled).

### 2.3 Crash triage
| Message | Cause | Fix |
|---|---|---|
| `UNRESOLVED INDIRECT CALL -> 0x8XXXXXXX` | a `bctr`/`bctrl` target XenonRecomp did not treat as a function: a missed jump table, or a function reached only through a pointer | Target is a function start → add it to `functions = [...]`. Target is mid-function after `mtctr` → the jump table pattern was missed; add a `[[switch]]` entry by hand in `575207D2_switch_tables.toml` (`base` = address of the `bctr`, `r` = index register, `labels`), and fix the owning function's size in `functions` |
| SIGSEGV, guest address `< 0x10000` | a NULL guest pointer, usually an import stub that returned 0 where the game expected an object | the last `unimplemented import` lines above the crash; implement that import |
| boot stalls after `gpu: ring buffer at ...` | D3D waits on a fence or register the GPU never wrote | `ACME_LOG_GPU=1`: the last `WAIT_REG_MEM ... never matched` line names the register or address; see 2.8 |
| SIGSEGV, fault address past guest memory | `PPC_LOOKUP_FUNC` on a garbage or low address | the caller's vtable or function pointer is uninitialised: usually an earlier failed import/allocation |
| SIGTRAP | untranslated instruction (see `build/xenonrecomp.log`) or `ACME_TRAP_UNIMPLEMENTED=1` | implement it in XenonRecomp, or replace the function with a `PPC_FUNC` override |
| `C++ exception thrown (0xE06D7363)` | the game threw; XenonRecomp cannot unwind | find the throw site from the backtrace; usually an error path triggered by a bad import result |
| `KeBugCheck` / `RtlRaiseException` | the game's own fatal-error handler | look at the caller: an assertion on data an import returned |
| hang, no CPU use | a wait that is never signalled | `gdb -p`, `thread apply all bt`: find `NtWaitForSingleObjectEx`/`KeWaitForSingleObject`, then what should have signalled it (an unimplemented Xam/Xaudio/Vd callback registration is typical) |

Backtraces show `sub_XXXXXXXX` names, the guest address of each function, because the executable is linked with exported symbols. Jump to that address in Ghidra.

### 2.4 Debugging with gdb
```sh
gdb --args ./bin/AcmeArsenalRecomp
(gdb) handle SIGSEGV nostop noprint   # only if a later phase uses fault-based tricks
(gdb) break acme::Fatal
(gdb) break __imp__NtCreateFile
(gdb) run
(gdb) p/x ctx.r3.u32       # inside a PPC_FUNC: guest registers
(gdb) x/4wx acme::g_base + 0x82001234   # guest memory is big-endian
```

On Windows, open `bin\AcmeArsenalRecomp.exe` in Visual Studio (File → Open → Project/Solution,
or `devenv /debugexe bin\AcmeArsenalRecomp.exe`) or WinDbg. The clang-cl build writes a PDB next
to the executable. Break on `acme::Fatal`. Guest traps appear as breakpoint exceptions
(0x80000003), and guest faults as access violations (0xC0000005). Without a debugger, the
crash handler prints the same fault description and a symbolised backtrace as on Linux.
`x/4wx` becomes a Memory window at `acme::g_base + 0x82001234`; remember guest memory is big-endian.

### 2.5 Iteration loop
1. Crash → find the guest function in the backtrace → open it in Ghidra.
2. Decide: import to implement / boundary or jump table to fix / function to replace.
3. Boundaries, jump tables and hooks need **codegen** (`./build.sh`). Imports and `PPC_FUNC` overrides only need `./build.sh --skip-codegen`.

### 2.6 Static TLS (`__declspec(thread)`)
If the loader logs "XEX declares static TLS", the game's per-thread globals live behind the TLS pointer at `PCR+0` (r13). The runtime gives every thread a zeroed 0x100-byte TLS area. If per-thread globals read garbage or overflow it, allocate `data size` bytes per thread in `AllocateThread` (`runtime/thread.cpp`) and copy the template from the XEX TLS raw-data address into it.

### 2.7 Physical memory aliases
The console maps 0xA0000000, 0xC0000000 and 0xE0000000 onto the same RAM. The runtime has one physical heap at 0xA0000000. If the game converts `MmGetPhysicalAddress(p) | 0xC0000000` or `| 0xE0000000` and accesses it, map those windows onto the same pages (mmap the same memfd at each base) in `runtime/memory.cpp`.

### 2.8 What this starter does not do (the next milestones)
- **Graphics** (docs/GRAPHICS.md): the `Vd*` imports and a software Xenos GPU run the game's D3D command buffers. First-boot checks, in order:
  1. The log shows `gpu: ring buffer at 0x...` (VdInitializeRingBuffer) and `VdSetGraphicsInterruptCallback(...)`. If not, the game has not reached graphics init yet.
  2. `--gpu-stats` shows draws and resolves climbing. Zero draws with the boot stuck: run with `ACME_LOG_GPU=1` and look for `WAIT_REG_MEM ... never matched` (a fence the GPU does not write) or `unhandled PM4 type-3 opcode`.
  3. Swaps counted but a black picture: check the `gpu: swap` lines' front-buffer address and the resolves before them (`gpu: resolve: ... -> 0x...`); the swap's address should be one of the resolve destinations.
  4. Garbage or shifted picture: tiling / pitch (`RB_COPY_DEST_PITCH`, fetch constant pitch) or format. Colours swapped red/blue: `ACME_SWAP_RB=1` confirms it; then fix the format or swizzle in `Swap` (`runtime/gpu/raster.cpp`).
  5. Geometry missing or exploding: vertex formats / endianness in `ExecVertexFetch` (`runtime/gpu/shader.cpp`), or `PA_CL_VTE_CNTL` handling in `ProjectVertex`. Add a failing case to `tests/gpu_test.cpp` before fixing it.
  For speed, the route beyond this is a hardware renderer (shader translation, as XenosRecomp does); the command processor and register handling stay.
- **Audio / XMA, saves/XContent, networking**: stubbed.
- **Input is done** (runtime/input, docs/CONTROLS.md): `XamInputGetState`, `GetCapabilities`, `SetState` (rumble) and `GetKeystroke(Ex)` are backed by SDL2 controllers and keyboard & mouse. If the game reads input some other way (check the import list in `ppc/ppc_recomp_shared.h` for other `XamInput*` calls), implement those in `runtime/kernel/xam.cpp`.
- **The window** belongs to the main thread (SDL requires it); the game runs on its own thread. The GPU hands each presented frame to `input::SubmitFrame`, and the main thread draws the latest one, aspect-fitted.

---

## 3. File I/O and the async disc-read quirks

Enable tracing: `ACME_LOG_IO=1 ./bin/AcmeArsenalRecomp`. Failed opens and reads are always logged.

### 3.1 What the runtime does (`runtime/kernel/file_io.cpp`)
- Every request completes **synchronously** on the calling thread.
- Completion order matches the real kernel: **IOSB written → event signalled → APC queued → completion packet posted**.
- The event passed to `NtReadFile` is **reset when the request starts** (a stale signal from the previous read must not satisfy the next wait).
- Returns `STATUS_SUCCESS` by default. `ACME_ASYNC_PENDING=1` returns `STATUS_PENDING` for requests that carry an event, APC or completion port (the IOSB already holds the final status).
- `ByteOffset == NULL` or `FILE_USE_FILE_POINTER_POSITION` (`0xFFFFFFFF'FFFFFFFE`) → the handle's position, which is advanced.
- Reading at or past EOF → `STATUS_END_OF_FILE` in both r3 and the IOSB, `Information = 0`. A short read → `STATUS_SUCCESS` with the real byte count.
- APCs (`NtReadFile` `ApcRoutine`) run at the thread's next **alertable** wait (`NtWaitForSingleObjectEx(..., Alertable=TRUE)`, `KeDelayExecutionThread(..., TRUE)`, i.e. `SleepEx`), which then returns `STATUS_USER_APC`, as on hardware.
- Paths are case-insensitive, resolved against real directory listings.

### 3.2 Checklist when loading stalls or fails
- [ ] **Path not found.** The log shows the guest path and the host path tried. Is the disc fully extracted into `game/`? Does the game use a device prefix not in the mount table? Add it in `InitMountsLocked()`. Unknown `name:` drives map to `userdata/drives/<name>/`.
- [ ] **Game waits forever after a read.** It probably only calls `NtWaitForSingleObjectEx` when it got `STATUS_PENDING`, and otherwise waits on *another* object its I/O thread signals. Try `ACME_ASYNC_PENDING=1`. If that fixes it, keep it.
- [ ] **Game treats the read as failed even though data arrived.** The opposite: it only accepts `STATUS_PENDING` followed by the IOSB. Same switch.
- [ ] **Completion routine never runs.** The game passed an `ApcRoutine` but never waits alertably, because on hardware its I/O thread sleeps in `SleepEx(INFINITE, TRUE)`. Check `ACME_LOG_IO` for "APC" lines. No APC lines means the waiting thread does not wait alertably here: find which wait it uses and make sure that import passes `Alertable` through (all implemented waits do).
- [ ] **Streaming thread uses an I/O completion port.** Look for `NtCreateIoCompletion` + `NtSetInformationFile(class 30)` + `NtRemoveIoCompletion`. These are implemented: the packet carries `{Key, ApcContext, Status, Information}`. If the game also uses `NtSetIoCompletion` as a wake-up signal, that works too.
- [ ] **Sector alignment.** Disc reads are often 2 KiB-aligned with `FILE_NO_INTERMEDIATE_BUFFERING`. The host has no such rule, so this only matters if the game reads `FileAlignmentInformation` / `FileFsSizeInformation.BytesPerSector` (reported as 0x800) to size buffers.
- [ ] **Archive reads return garbage.** Check the offset the game computes: `FileStandardInformation` / `FileNetworkOpenInformation` `EndOfFile` come from the host file size. A repacked or modified archive with a different size breaks offset tables.
- [ ] **Open with write access on the disc.** The file is opened read-only and a note is logged. Creating or truncating on `game:` returns `STATUS_ACCESS_DENIED`, as on a real disc.
- [ ] **Directory scans.** `NtQueryDirectoryFile` returns one entry per call (valid NT behaviour) with `NextEntryOffset = 0`. If a game assumes several entries per buffer it still works, just with more calls.
- [ ] **`XamContentCreate` / saves.** Stubbed (returns 0 without mounting). Implement it to `ObCreateSymbolicLink` the requested root name onto `userdata/content/...` when the game reaches save code.

### 3.3 Self-test
```sh
cmake --build build --target acme_selftest && ./build/acme_selftest </dev/null
```
Runs 23 checks on the file-system imports and the sandbox hooks (case-insensitive paths, event-signalled reads, EOF, file pointer, completion port, directory masks, writable storage, stage/character overrides) with no XEX needed.
