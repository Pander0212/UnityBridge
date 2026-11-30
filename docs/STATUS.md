# Status

Labels: **[R]** researched (sources or files read), **[S]** seen in the simulator, **[i]** confirmed on iPhone.
The background study lives in EverPlay's `docs/UNITY.md` (branch `claude/unity-research`).

First target: **Fellworld**, Unity **2021.3.18f1**, IL2CPP, metadata v29, D3D11-only shaders.

| Step | Goal | State |
|---|---|---|
| M0 | Analyse `GameAssembly.dll`: imports, exports, metadata | done [R] |
| M1 | Analyse Android `libunity.so` 2021.3.18f1, match the API | done [R] |
| M2 | On iPhone: FEXCore + PE loader + mini Win32, `il2cpp_init` succeeds | **reached [i] (2026-10-28):** Fellworld's real `GameAssembly.dll` runs `il2cpp_init` to success on iPhone (returns 1, corlib + domain non-null, 0 unimplemented imports) |
| M3 | Husk-style loader runs `libunity.so` with the stand-in `libil2cpp.so`; scene loads (log) | research done [R]: Husk's translation layer (GPL-2.0+) already runs Android Unity games; bridge measured |
| M4 | D3D11 shaders converted; first frame | **reached [i] (2026-10-29):** Fellworld's main menu rendered on the iPhone with the GLES3 shaders converted on the device; 60 s, ~32 fps, no crash |
| M5 | Playable on the iPhone: on-screen game view, touch, textures | **reached [i] (2026-10-29):** Fellworld played through several areas with touch, saving works, all images shown (DXT decoded at import) |

## M0: GameAssembly.dll (Fellworld) [R]

- x86-64 PE; `.text` 2.4 MB + `il2cpp` 14.7 MB code; TLS directory; 77,489 `.pdata` unwind entries.
- Imports: 206 functions from 10 DLLs (KERNEL32 158, OLEAUT32 10, ole32 6, USER32 5, WS2_32 4, ADVAPI32 3,
  IPHLPAPI 3, SHELL32 2, dbghelp 2, plus 13 from Unity's `baselib.dll`).
- Exports: 380, of which 235 `il2cpp_*`.
- Metadata v29: 49,597 methods, 45 P/Invokes (Win32 used by the .NET class library, resolved at run time),
  1,670 InternalCall names.
- Hard parts: x64 exceptions (`RtlVirtualUnwind`/`RtlUnwindEx` over `.pdata`), GC thread suspension
  (`SuspendThread`/`GetThreadContext` on translated threads), thunks in both directions.

## M1: Android libunity.so 2021.3.18f1 [R]

Source: Unity's Android module for editor 2021.3.18f1 (changeset `3129e69bc0c7`), read only.

- `libmain.so` `dlopen`s `libunity.so` and `libil2cpp.so`; `libunity` resolves the il2cpp API by name.
- 228 `il2cpp_*` names in `libunity`; **all 228 are exported** by Fellworld's `GameAssembly.dll`.
- Every `UnityEngine.*` InternalCall of the game is registered by `libunity` except 8 `UnityEngine.Windows.WebCam.*`
  (stub them). `System.*`/`Mono.*` icalls live inside `GameAssembly.dll`.
- Callback-taking API functions (need x64 → ARM64 thunks): `il2cpp_set_memory_callbacks`,
  `il2cpp_register_log_callback`, `il2cpp_set_find_plugin_callback`, `il2cpp_unity_install_unitytls_interface`,
  `il2cpp_gc_foreach_heap`, `il2cpp_gchandle_foreach_get_target`, `il2cpp_gc_set_external_allocation_tracker`,
  `il2cpp_gc_set_external_wbarrier_tracker` (`il2cpp_register_debugger_agent_transport`: leave out).
- `NEEDED`: libandroid, liblog, libz, libEGL, libm, libdl, libc. 4 KiB-aligned; the code/data shared 16 KiB page
  holds only `GNU_RELRO` data, which a Husk-style loader handles.

Open risks (device only): direct reads of il2cpp structures by `libunity` (MSVC vs Clang bitfield layout, `long`
size), struct-by-value calling conventions in thunks, the Windows platform tag in the data files, D3D11 shaders.

## M2 checklist

Building blocks chosen (2026-10-26) [R]:
- **FEXCore**: AetherPS4's `runtime/sources/fexcore-darwin` (FEX `f2b679f` + Darwin/iOS port, MIT,
  all externals in tree, `BUILD_FEXCORE_ONLY`, iOS dual-mapped JIT allocator via StikDebug's
  BreakpointJIT protocol). Fathom uses the same tree but does not publish it and states no license
  for its own code, so nothing is taken from Fathom. Madeira's FEX fork targets ARM64EC inside Wine.
- **Guest engine**: AetherPS4's `GuestEngine` (`src/core/fex/fex_guest_engine.*`, MIT): creates the
  FEXCore context, threads, `CallGuest(rip, args)`, and routes the guest's `syscall` to
  `GuestBridge::Invoke(HleCallFrame&)`. Win32 import stubs will be `mov eax, id; syscall; ret`.
  Its `RunControlledHarness()` is the device self-test. Copied under `third_party/aetherps4`
  (see `PROVENANCE.md`).
- **BreakpointJIT.framework**: written here (`jit/BreakpointJIT.S`), no entitlements.

- [x] M2a: CI builds FEXCore + `libunitybridge_engine.a` for arm64 iOS (`scripts/build-fexcore-ios.sh`,
      workflow "Probe IPA"). Green on 2026-10-26 (run 40388559916, commit `6d2e902`): 188 objects, app links,
      artifact `UnityBridgeProbe-ipa`. Only availability warnings (`os_sync_*` needs iOS 17.4; deployment
      target is 17.0, harmless on iOS 26). Note: macOS runners did not start while the repo was private.
- [x] M2b: `UnityBridgeProbe` app (`app/`) **[i] confirmed on iPhone 15 (A16), iOS 26.6.2, 2026-10-27**:
      all 8 checks of FEXCore's controlled harness pass (x86-64 integer, flags, SSE, HLE bridge via `syscall`,
      guest threads, TLS via `fs:`, unaligned access, code invalidation). JIT memory from StikDebug:
      16 KiB + 16 MiB code buffer at 0x164bf0000 (high enough for the low-address FEX bug Madeira reports).
      - First attempt crashed with SIGTRAP in `BreakGetJITMapping`: JIT had been enabled from StikDebug's own
        app list, which leaves `CS_DEBUGGED` set but detaches. Fixed: the app opens
        `stikdebug://enable-jit?bundle-id&pid&script-data` with Madeira's debugger script
        (`third_party/madeira`) and waits for `P_TRACED`; without a debugger the probe refuses to start.
      - Open: FEX logs `Failed to mprotect last page of code buffer` (its guard page; iOS refuses mprotect on
        JIT memory). Not fatal, but an overrun of the code buffer would not be caught.
      - Signing: a free Apple ID (SideStore/Sideloadly) keeps `get-task-allow`; a distribution certificate
        ("without JIT") does not.
- [ ] M2c: PE loader and mini Win32, tested on the host (x86-64 Linux, CI "Host tests"):
  - [x] `loader/pe_image`: PE32+ x86-64 loader (sections, DIR64 relocations, imports incl. delay-load and
        ordinals as `#N`, exports, TLS directory, `.pdata`), bounds-checked. Reads Fellworld's
        `GameAssembly.dll` correctly (7 sections, 380 exports, 77,489 unwind entries).
  - [x] `win32/`: one x86-64 stub per import (`mov r10, rcx; mov eax, op; syscall; ret` for FEXCore's HLE
        bridge; a jump form for host tests), dispatch, module registry, UTF-16 helpers.
  - [x] Implemented: KERNEL32 142 of 158 (heap, virtual memory, TLS/FLS, critical sections, SRW locks,
        condition variables, events/mutexes/semaphores/waits, files/directories/find/mappings, paths,
        time, system info, code pages, locale, time zone, modules, console, process), OLEAUT32 (BSTR,
        SAFEARRAY), OLE32, ADVAPI32 (random), SHELL32 (folders), WS2_32/IPHLPAPI/DBGHELP/USER32
        (answered as unavailable), Unity's `baselib.dll` (13). **190 of 206 imports** of Fellworld's
        `GameAssembly.dll` (`tools/pe_inspect`).
  - [x] `tests/testdll/ubtest.dll`: our own Windows DLL (clang + lld-link, no CRT) run natively against the
        mini Win32 with 21 checks; ASan/UBSan clean.
  - [ ] Threads: `CreateThread`, `SuspendThread`/`ResumeThread`/`GetThreadContext` (GC stop-the-world),
        `SetThreadPriority`, `QueueUserAPC`. Need the guest-call hook into FEXCore.
  - [x] x64 exceptions: `RaiseException`, `RtlUnwind(Ex)`, `RtlVirtualUnwind`, `RtlLookupFunctionEntry`,
        `RtlCaptureContext`, `RtlCaptureStackBackTrace`, `RtlPcToFileHeader`, unhandled-exception filters.
        Done host-side (M2e steps 3-4 below); guest language handlers (incl. GameAssembly's own
        `__C_specific_handler`/`__CxxFrameHandler*`) are driven through a callback, with the full C++
        catch flow to be confirmed against real `GameAssembly.dll`.
  - [ ] Path mapping: `C:\` is the host root; `C:\Users\Player` goes to the profile folder
        (`SetProfileRoot`). On iPhone: the app's Documents folder.
  - Known gaps: views of an anonymous (`INVALID_HANDLE_VALUE`) file mapping do not share memory;
        `EnumSystemLocalesW` makes no callbacks; baselib error codes unverified.
- [x] M2d: `ubtest.dll` under FEXCore on iPhone ("Run Windows DLL test", `engine/win32_device.cpp`)
      **[i] iPhone 15 (A16), iOS 26.6.2, 2026-10-27: all 23 checks pass** (commit `26b3e28`) — PE loader,
      `syscall` stubs into the mini Win32, Microsoft x64 calls (4+ arguments, stack arguments, xmm0 in/out,
      callee-saved registers), TEB via `gs:`, files in the profile folder, sync objects, locale, OLEAUT32 by
      ordinal, unimplemented imports logged and answered with 0.
      - First run: 22 of 23; the missing-import check never reached its stub. Cause: every call mapped a fresh
        trampoline page and unmapped it afterwards; a later page landed where an earlier one had been, and
        FEXCore, which caches translated blocks by guest address, ran the earlier call's target again. Fix: one
        trampoline page for all calls (`call r11; hlt`, target in r11). Lesson for M2e: guest code addresses
        must not be reused without `GuestEngine::Invalidate`.
- [x] M2d+: calls in both directions (commit `907712f`) **[i] iPhone 15, iOS 26.6.2, 2026-10-27: 25 of 25**:
      `GuestEngine::CallWin64` (vendored engine, UnityBridge addition) runs a guest function with the Microsoft
      x64 convention to its return through FEXCore's `HandleCallback` — on one reusable guest thread from the
      host (what `libunity` calling `il2cpp_*` will need), or nested on the guest thread that is inside an
      import (callbacks). `Win32::CallGuest` lets imports call back: `FlsFree` runs the slot's callback,
      `EnumSystemLocalesW` reports en-US. `ubtest.dll`: 25 checks, two new ones for callbacks (one calls an
      import from inside the callback: guest → host → guest → host). Host tests pass (also ASan/UBSan).
- [x] M2e step 1, threads (commit `adcc45e`) **[i] iPhone 15, iOS 26.6.2, 2026-10-27: 27 of 27**: `CreateThread` (incl. `CREATE_SUSPENDED`),
      `ResumeThread`, `GetExitCodeThread`, `GetThreadId`, `Set/GetThreadPriority` (accepted, not applied); a
      thread handle is waitable and signalled with its exit code. Each guest thread is a host thread with a
      FEXCore guest thread of its own (1 MiB stack, TEB with stack limits and thread id), started through
      `Win32::SetThreadRunner`. `ubtest.dll`: 27 checks; the new ones check that a thread has its own TLS
      values and last-error code. Still missing for threads: `SuspendThread`/`GetThreadContext` on a running
      thread (the garbage collector's stop-the-world), `QueueUserAPC`, FLS callbacks at thread exit.
- [x] M2e step 2, implicit TLS (`win32/tls.cpp`) **[i] iPhone 15 (A16), iOS 26.6.2, 2026-10-27:
      part of 31 of 31** (commit `a808fab`):
      each guest thread gets its own copy of the DLL's TLS directory, reached through
      `TEB.ThreadLocalStoragePointer` (`gs:[0x58]`), and the TLS callbacks run with
      `DLL_PROCESS_ATTACH`/`DLL_THREAD_ATTACH`/`DLL_THREAD_DETACH`. `Win32::RegisterTlsImage` assigns the
      module a TLS index and writes it to the directory's `AddressOfIndex`; `AllocThreadTls` copies the
      template (raw data + zero fill) per thread; `InitTeb` fills the shared x64 TEB layout. The host test
      sets `%gs` per thread with `arch_prctl` (x86-64 Linux keeps its own TLS in `%fs`, so `%gs` is free);
      the device sets `GsBase` as before and writes TEB+0x58. `ubtest.dll` builds its own TLS directory
      (no CRT, as MSVC's `tlssup.c` does: `.tls` bracketed by `_tls_start`/`_tls_end`, `.CRT$XL*` callbacks,
      `_tls_used`), and the new check proves a `__declspec(thread)` variable is a fresh per-thread copy of
      its template, a new thread does not see another thread's write, and the callback ran for each thread.
- [x] M2e step 3, x64 exceptions / SEH (`win32/ntdll_unwind.cpp`, `win32/ntdll_exception.cpp`)
      **[i] iPhone 15 (A16), iOS 26.6.2, 2026-10-27: all 31 of 31 pass** (commit `a808fab`):
      `RaiseException`, `RtlCaptureContext`,
      `RtlLookupFunctionEntry`, `RtlVirtualUnwind`, `RtlUnwindEx`, `__C_specific_handler`,
      `RtlRestoreContext` (incl. `STATUS_UNWIND_CONSOLIDATE` → consolidate callback, as MSVC's C++
      exceptions use it), `RtlPcToFileHeader`, `RtlCaptureStackBackTrace`, over the DLL's
      `.pdata`/`UNWIND_INFO` (`Win32::RegisterUnwindImage`). The unwinder, the epilogue decoder and
      `__C_specific_handler` are adapted from Wine's `dlls/ntdll` (LGPL-2.1-or-later, GPL-3.0
      compatible; `third_party/wine/PROVENANCE.md`).
      - **Model**: the dispatcher and unwinder run on the host over the guest's tables; the guest's
        funclets (`__except` filters, `__finally` handlers, consolidate callbacks) run through
        `CallGuest` and return normally. The one non-local transfer (`NtContinue`) is recorded as a
        pending resume that each SEH function returns through to the outermost HLE handler
        (`RaiseException`), which hands the target register file to the bridge: the device loads the
        FEXCore frame and lets the stub's `ret` land at the handler target; the host entry stub
        (`win32/host_entry_x64.S`, now also capturing the full register file for `RtlCaptureContext`)
        loads the registers and jumps. No `setjmp`/`longjmp` crosses a guest call, which the device's
        nested FEXCore callbacks could not survive. `CallContext` gained the full `x86[16]`/`xmmFull`
        state, `rip`, and the resume fields; `GuestEngine`'s register order is the standard x64 one.
      - `ubtest.dll`: three new checks — `__try`/`__except` catches `RaiseException` (filter inspects
        `GetExceptionCode`); an exception raised two frames down unwinds through a `__finally` into an
        outer `__except`; and the table primitives (`RtlCaptureContext` → `RtlLookupFunctionEntry` →
        `RtlVirtualUnwind` step out one frame, `RtlPcToFileHeader`, `RtlCaptureStackBackTrace`).
- [x] M2e step 4, guest language handlers (`win32/ntdll_exception.cpp`, `engine/win32_device.cpp`)
      **[i] iPhone 15 (A16), iOS 26.6.2, 2026-10-28: all 31 of 31 pass** (commit `64fc365`), now through
      the guest-handler path and the device veneer escape: GameAssembly's exception handlers are not
      ours — its statically linked CRT provides its own `__C_specific_handler` and `__CxxFrameHandler*`,
      guest code that the OS dispatcher names in the `.pdata`/`UNWIND_INFO` and that itself calls our
      (noreturn) `RtlUnwindEx`. The dispatcher now drives such a guest handler through `CallGuest`; the
      hard part is the transfer, because on the device the handler runs inside a FEXCore callback whose
      host frames must unwind before the guest can resume at the catch target.
      - **Resume realization** is split between host and device (`Win32::SetResumeRealizedByBridge`,
        `TakePendingResume`, `SetInvokeDepth`): the SEH code only records a pending resume with the
        HLE-call depth of the dispatch that owns it. On the host (guest handlers run as native calls on
        one stack) the entry stub applies it at the innermost call, discarding the handler and
        dispatcher frames in one `ret`. On the device the bridge tracks HLE-call depth: when a nested
        guest handler's `RtlUnwindEx` asks to resume, the bridge **escapes** — it overwrites that HLE
        call's return address with FEXCore's callback-return veneer, so the stub's `ret` makes the
        enclosing callback return exactly as if the handler had returned (same mechanism FEX uses for a
        normal callback return, balancing `SignalHandlerRefCounter`). The resume then propagates to the
        call the faulting code made and is applied there. One escape per guest handler that unwinds.
      - `RtlUnwindEx` during an active dispatch unwinds from the original raise context (the guest
        handler's own frame sits above our callback machinery, off the guest's `.pdata` chain), not
        from its own call site; a standalone `RtlUnwindEx` (manual unwind) still captures its own.
      - `ubtest.dll` now provides its **own** `__C_specific_handler` (like GameAssembly) instead of
        importing ours, so all three SEH checks exercise the guest-handler path and its `RtlUnwindEx`.
        The host validates everything but the device-only veneer escape (host needs none); the escape
        is the one piece that only the iPhone run exercises, and the 2026-10-28 device run confirmed it.
      - Still open: the full `__CxxFrameHandler4` C++ flow (catch-type matching, the consolidate
        callback running the catch funclet) is GameAssembly's own guest code; this step makes the
        engine able to host it, to be confirmed against real `GameAssembly.dll`.
- [x] M2f, first real IL2CPP probe (`engine/il2cpp_probe.cpp`, app button "Run il2cpp_init"):
      **[i] `il2cpp_init` succeeds on iPhone against Fellworld's real `GameAssembly.dll` (fifth run, below)**. Loads
      Fellworld's own `GameAssembly.dll` with the PE loader, binds its 206 imports to the mini Win32,
      runs the module's TLS callbacks + `DllMain(DLL_PROCESS_ATTACH)`, calls `il2cpp_set_data_dir`
      (pointing at the game's `<Game>_Data` folder through the `C:\` host-path mapping) and then
      `il2cpp_init("IL2CPP Root Domain")`, and reports the result, `il2cpp_get_corlib`/`il2cpp_domain_get`,
      and every unimplemented import hit. The FEXCore+mini-Win32 glue mirrors `win32_device.cpp`
      (duplicated, to keep the device-confirmed ubtest runner untouched). The game's files never enter
      the repo, CI or the build machine: the user copies `GameAssembly.dll` and `<Game>_Data` into
      `Files › On My iPhone › UB Probe › Game` and runs the probe, which logs line-by-line to
      `probe.log` (so even a fault mid-init shows how far it got).
      - **First device run (iPhone 15, iOS 26.6.2, 2026-10-28):** the real 24 MB `GameAssembly.dll`
        loaded, all **206 imports resolved** (0 unresolved), `DllMain` returned TRUE, and `il2cpp_init`
        ran all the way to metadata loading — TLS, SEH, the C runtime init and il2cpp's early init all
        held on the first try, and il2cpp's own logs reached us (`[libil2cpp] ERROR: …`). It failed at
        one thing only: the metadata **path**. il2cpp appends `\Metadata\global-metadata.dat` to the
        data dir, so the data dir must be `<Game>_Data\il2cpp_data` (not `<Game>_Data`); the app now
        points there. 11 imports were called but unimplemented, all non-fatal — now added:
        `FlsGetValue2` (kernelbase), `AreFileApisANSI`, `GetUserDefaultLocaleName`, `GetLocaleInfoEx`,
        `IsValidLocaleName`, `CoGetApartmentType`. The `api-ms-win-core-*` `LoadLibrary` misses are the
        UCRT probing optional API sets and falling back to the static imports; harmless.
      - **Second run (same device, path fixed):** with the metadata path corrected, `il2cpp_init`
        gets *further* and then the app dies **silently** — `probe.log` ends right after `calling
        il2cpp_init ...` and a few `api-ms-*` `LoadLibrary` lines, with no result line. A BSD crash
        catcher (SIGSEGV/BUS/ABRT/ILL/FPE, logs guest RIP via Bachata) was added and its presence
        confirmed on device (`crash catcher installed`) — yet **no `FATAL SIGNAL` ever fired**. Cause:
        under StikDebug the debugger holds the task-level Mach port and sets `QSetIgnoredExceptions:
        EXC_BAD_ACCESS;EXC_BAD_INSTRUCTION` (see `third_party/madeira/madeira-jit.js`), expecting the
        app to register its *own* thread-level Mach handler (as Wine does). The AetherPS4 FEX port
        registers none, so a hardware fault reaches no handler, never becomes a BSD signal, and the
        process vanishes with no trace.
      - **Own Mach exception handler → fault located.** A thread-level port on each guest thread
        catches `EXC_BAD_ACCESS`/`BAD_INSTRUCTION`/`ARITHMETIC` (never `BREAKPOINT`, so debugserver's
        BRK/JIT path is untouched); since the guest diagnostics are thread-local to the *faulting*
        thread, the service thread redirects it onto a trampoline that logs on its own thread. The
        **third device run reported the fault**: `EXC_BAD_ACCESS` at `0x30140004c`, host PC inside the
        JIT buffer, faulting instruction `0xD9408294` = **`LDAPUR Xt,[Xn,#8]`** (an ARM64 load-acquire)
        with `Xn=0x301400044` → target `0x...4c` is only 4-byte aligned. **Diagnosis: not an il2cpp bug
        and not a missing API** — it is the classic x86→ARM64 hazard: FEX translates an x86 *unaligned*
        atomic / acquire access (il2cpp's metadata structs are packed, so an 8-byte field sits on a
        4-byte offset) into an ARM64 load-acquire, which the CPU rejects when unaligned. x86 allows it;
        ARM64 does not.
      - **Fix (this commit): let FEX fix up the fault.** FEXCore already handles exactly this in
        `HandleGuestSignal` — on a `BUS_ADRALN` fault inside its code buffer it backpatches the JIT'd
        instruction to a non-atomic sequence (so that static site never faults again) and resumes one
        instruction on. That path needs the faulting thread's thread-local FEX state, so the trampoline
        now, *on the faulting thread*, synthesizes a `ucontext` from the fault and calls
        `HandleGuestSignal(SIGBUS, BUS_ADRALN)`; on success it `setcontext()`s straight back into the
        fixed-up guest (NEON state captured by the service thread beforehand so `setcontext` restores
        it intact). Only if FEX cannot handle a fault does the trampoline log the full report (guest
        RIP + offset, registers, exact ARM64 words, last Win32 import breadcrumb) and `_exit`. Because
        the backpatch makes each site fault just once, this is self-limiting, not a per-access trap.
        Only the il2cpp probe installs it; the device-confirmed ubtest runner (`win32_device.cpp`,
        31/31) is untouched. If this clears the alignment faults, `il2cpp_init` should get materially
        further — possibly all the way.
      - **Fourth run: FEX's fixup works, the resume did not.** The log shows
        `BACHATA_UNALIGNED_FIX … instr_before=0xd9408294 instr_after=0xf8408294`: FEX rewrote the
        `LDAPUR` into a plain `LDUR` (unaligned-safe) plus a `dmb ld` barrier, and `HandleGuestSignal`
        returned true (`code=0x101` is `EXC_ARM_DA_ALIGN`, confirming the alignment diagnosis). But the
        fatal report followed at the same PC with no second `UNALIGNED_FAIL`: `setcontext()` had
        *returned*. On Apple arm64 the ucontext functions are stubs that fail with `ENOTSUP`.
        **Fix (this commit):** after a successful fixup the trampoline touches a marker address in
        `__PAGEZERO`; the Mach service thread recognises that second fault and has the kernel load the
        fixed-up thread state plus the NEON state captured at the original fault (`thread_set_state`),
        then resumes the guest. No libc context functions, no assembly.
      - **Fifth run (2026-10-28, iPhone 15, iOS 26.6.2): `il2cpp_init` succeeded.** 31 unaligned
        atomic/acquire sites faulted once each, were backpatched by FEX (`LDAPUR`/`LDAPR`→`LDUR`,
        `STLUR`→`STUR`, 8/4/2-byte, `adj=0` re-execute or `adj=-4` for the store half-barrier) and
        resumed through the kernel. Then `il2cpp_init returned 1`, `il2cpp_get_corlib = 0x158e30000`,
        `il2cpp_domain_get = 0x157c73fc0`, **0 unimplemented imports**: the metadata, corlib and root
        domain are up, the GC initialised, all on our mini Win32 + FEXCore on the phone.
        One harmless line: `unhandled exception 0x406d1388` is MSVC's thread-naming exception
        (`RaiseException(MS_VC_EXCEPTION)`); our dispatcher found no guest handler and continued, as a
        debugger would. Follow-ups, before the real game runs:
        - check whether that raise sat inside a `__try` our SEH dispatcher missed (or whether il2cpp
          simply relies on a debugger/vectored handler to swallow it);
        - ~~the Mach fixup path is single-fault-at-a-time~~ — done, see the next entry.
      - **The app still crashed after that success** (the log ended at `RESULT: il2cpp_init succeeded`).
        Cause: the probe then tore everything down — `SetThreadRunner(nullptr)`, `engine->Shutdown()`,
        `g_engine = nullptr`, the main guest thread's stack and TEB unmapped — while the threads
        il2cpp_init had started (`CreateThread` → a detached host thread running guest code: the GC
        finalizer, …) kept running guest code, and the GC holds the main thread's stack. **Fix:**
        after `il2cpp_init` nothing is torn down any more (engine, main guest thread, loaded image,
        thread runner live for the process; the probe runs once per app launch), guest threads are
        logged as they start/end, and the probe logs a proof of life 5 s and 30 s later.
      - **Fault handling moved into a shared module, per thread** (`engine/mach_fault.{h,cpp}`, used
        by `il2cpp_probe.cpp` and now also the ubtest runner `win32_device.cpp`): each registered
        host thread has its own saved context, trampoline stack and breadcrumb (no global state shared
        between faulting threads); fixups are serialised and remembered per site, so a second thread
        faulting on an instruction another thread already patched just re-runs it; the port rights each
        exception message carries are released; a thread faulting while another writes the report
        parks, so the report is never cut short.
      - **Sixth run (2026-10-28): the app stays up after `il2cpp_init`** (user-reported; the log with the
        guest-thread count and the 5 s / 30 s proof-of-life lines is still to be attached here).
- [ ] PE loader: sections, relocations, imports, TLS callbacks, `.pdata` registration.
- [ ] Mini Win32 for the imports and P/Invokes above; `baselib.dll` implemented natively.
- [ ] ARM64 → x64 thunks for the 228 `il2cpp_*`; x64 → ARM64 for callbacks.
- [ ] iOS test app built by GitHub Actions (macOS), JIT via StikDebug/StikJIT; game files copied onto the device by
      the user.

## M2e alternative: Madeira's Wine for TLS and exceptions (2026-10-27) [R]

The two missing pieces of the mini Win32 (implicit TLS and x64 exceptions) are not written in this
project for now. Checked instead whether Madeira (willfaust/Madeira, commit `e3a88fd`, GPL-3.0-or-later,
Wine fork LGPL) could supply them:

- Madeira runs Wine 11.4 built for **ARM64EC** inside one iOS process (wineserver as a thread), with FEX's
  ARM64EC module (`xtajit64.dll`) translating only the x86-64 code and DXMT/its own D3D12 for graphics.
  Wine's ntdll brings both missing pieces, already working with FEX-translated x64 code on iPhone.
- Released: 0.1.0–0.1.3 (October 2026) as ad-hoc signed IPAs; requires iOS 26+, JIT (StikDebug or its
  built-in StikJIT). It is a finished app: it runs Windows games as they are, Unity ones included
  (its docs mention Unity's own "Failed to load il2cpp" box as a known failure screen).
- **Using Madeira's Wine inside the hybrid** (only `GameAssembly.dll` in Wine, `libunity.so` native through
  Husk's translation layer) is possible in principle but deep: every host thread that calls into
  GameAssembly (Unity's main, render, job and loading threads, and the GC) would have to be a Wine thread,
  so Husk's `pthread_create` would have to create threads through Wine, and libunity's calls would cross
  through Wine's unix-call interface. Madeira's own build needs LLVM built for iOS, llvm-mingw and its
  unpublished-at-the-time forks; its BUILDING.md (2026-09-16) says a clean checkout did not yet build.
  Rough size: larger than the mini Win32 so far.
- **Shortest way to a playing game today:** run the Windows build in Madeira itself (UnityPlayer.dll and
  GameAssembly.dll both translated, D3D11 through DXMT). Slower than the hybrid would be, but
  everything already exists. EverPlay already points Windows Unity games to Madeira.

Next step for the hybrid: test Fellworld in Madeira on the iPhone. If it runs, the hybrid's only gain is
speed; if it stops (log), that tells which part needs work.

## M3 research: running Android's libunity.so on iPhone (2026-10-27) [R]

**Husk already does this part.** Husk (Leviidev/Husk, commit `b390dfa`, **GPL-2.0-or-later**, so it can
be combined with UnityBridge's GPL-3.0-or-later) has a "translation layer" that runs Android games'
arm64 libraries natively on iOS, with no Android system: its own ELF loader (`husk-tl-ld.c`: maps,
relocates, binds imports, Android's per-library symbol scope, which matters because Unity's libraries
each carry their own C++ runtime), bionic libc shims onto Darwin (`husk-tl-bionic*.c`), a JNI and a
small Dalvik interpreter for the app's Java side, EGL/GLES through ANGLE, OpenSL ES and FMOD's Java
glue. It has an engine driver for Unity (`husk-tl-unity.c`, `husk-tl-unity-app.c`): `libmain.so`
`JNI_OnLoad`, `NativeLoader.load`, then the `UnityPlayer` natives (`nativeRender` per frame, pause,
input). Its README lists Unity games running on the translation layer, and its screenshots show Beach
Buggy Racing 2 and Subway Surfers (both Unity). These are their claims; we have not run them yet. Husk
also already shares its JIT region with a FEXCore module (its PS4 mode, `husk-jit-arena.c`,
`husk-console-abi.h`), the same combination the hybrid needs. All 109 files in
`src/translation-layer-next/` carry GPL-2.0-or-later, two headers carry no tag; nothing from ATL or
AOSP.

So M3 becomes "Husk's Unity driver plus a stand-in `libil2cpp.so`" instead of writing a loader:

| Piece | Where from | Work |
|---|---|---|
| ELF loader, bionic, JNI, Dalvik, EGL (ANGLE), audio, input | Husk translation layer | take over, keep in sync |
| `libmain.so`, `libunity.so`, `classes.dex` for the game's exact Unity version (2021.3.18f1 for Fellworld) | Unity's Android player package (`Variations/il2cpp/Release/`) | **not redistributable**: the user fetches it from Unity, the app never ships it |
| `libil2cpp.so` | ours | a virtual library: Husk's `dlopen_impl` answers `libil2cpp.so` with it, `dlsym` returns our 228 bridge functions (about 20 lines in `husk-tl-bionic.c`) |
| the APK the driver expects | ours | built on the device from the pieces above plus the game's `*_Data` as `assets/bin/Data/` (or the driver taught to take a folder) |

**The bridge in both directions** (`tools/research/icall_abi.py`, data only, Fellworld):
- libunity → GameAssembly: the 228 `il2cpp_*` functions take only integers and pointers, so one
  generic thunk (x0–x7 → rcx, rdx, r8, r9 + stack) serves all of them, running on a guest thread per
  host thread via `GuestEngine::CallWin64` (built and confirmed on iPhone in M2d+). The 8 callback-taking ones
  (M1) need the reverse thunks below.
- GameAssembly → libunity: 1,689 InternalCall methods in the metadata, **1,371 of them engine functions**
  (`System.*`/`Mono.*` ones stay inside GameAssembly). Of these: **1,186 integer/pointer only**, 16 of them
  with more than 8 arguments (stack arguments), **166 with float/double** arguments or results, 2 with
  both, 1 generic. **No value type is passed or returned by value**: Unity's `_Injected` bindings pass
  vectors and matrices by reference. 73 distinct signatures in all, 50 with floats. So the reverse
  thunk is a mini Win32 stub per registered function (`il2cpp_add_internal_call` is intercepted: the
  ARM64 pointer is swapped for a stub) whose handler moves the Microsoft x64 slots into AAPCS64
  registers by the method's signature from the metadata; the float cases are a table of 50 shapes, not
  a general marshaller.

**Data and assets** (Fellworld):
- Serialized files say `targetPlatform 19` (StandaloneWindows64); an Android player expects 13. Whether
  the player refuses other targets for its main data is open; the field can be rewritten when the files
  are copied in.
- Textures: 148 DXT5 + 1 DXT1 (about 35 megapixels, most of the texture data), the rest uncompressed.
  Under GLES on iPhone (ANGLE over Metal) S3TC is only there if the GPU reports BC support; otherwise
  Unity's player decompresses unsupported formats on the CPU (load time and memory). To measure on device.
- Shaders: D3D11 only (M4 research below), the hardest remaining piece.

Next steps, in order:
- [ ] Build Husk's translation layer inside UnityBridge's app (or UnityBridge as a Husk engine module),
      with FEXCore sharing Husk's JIT arena.
- [ ] Virtual `libil2cpp.so` with the 228 generic thunks; reverse thunks for callbacks and InternalCalls.
      - [x] **M3a, the il2cpp bridge ARM64 → x64** (`engine/il2cpp_bridge.{h,cpp}`): host test green,
        **[i] all checks pass on iPhone (2026-10-28, run below)**. `Il2cppBridge::Symbol(name)` returns a native ARM64 function
        pointer for any `il2cpp_*` export of the loaded `GameAssembly.dll` — what `dlsym("libil2cpp.so",
        name)` will hand libunity. One template-instantiated thunk per bound function (512 slots, no
        run-time code generation) forwards x0–x7 to rcx, rdx, r8, r9 + four stack slots and returns
        rax; the runner's `GuestCall` runs it on the calling host thread's own guest thread (created
        on first use, TLS attach callbacks run) or nested, when the call comes from inside an HLE
        handler. The 10 functions that take a host callback (`il2cpp_add_internal_call`, the memory,
        log, plugin, unitytls, GC-heap and debugger-transport hooks) are bound but return 0 with a
        log line unless overridden (M3c replaces 8 of them).
        Host test `il2cpp-bridge-test` (CI "Host tests", ASan/UBSan): drives native `ms_abi`
        functions through the thunks — all eight argument slots in order (four on the stack), short
        signatures, int32 results with junk above them, pointer results, stable pointers, missing
        exports, the blocked APIs, slot exhaustion, re-init.
        Device test in the il2cpp probe, after `il2cpp_init`, only through those function pointers:
        lists every assembly with its class count and the first classes of `Assembly-CSharp`, then
        runs managed code — `Environment.ProcessorCount` (managed → il2cpp icall → our
        `GetSystemInfo`, compared with the device's CPU count), `Int32.Parse("1234")` (string
        argument, boxed result), `"Fellworld on iPhone".ToUpperInvariant()` (instance call, string
        result) and `Int32.Parse("not a number")`, which must come back as `System.FormatException`:
        il2cpp throws managed exceptions as C++ exceptions, so this exercises our SEH dispatcher and
        unwinder with GameAssembly's own C++ frame handler.
        **Device run (iPhone 15, iOS 26.6.2):** through the bridge's function pointers only —
        56 assemblies, 6,039 classes (491 in `Assembly-CSharp`); `Environment.ProcessorCount = 6`
        (device: 6); `Int32.Parse("1234") = 1234`; `ToUpperInvariant` → `"FELLWORLD ON IPHONE"`;
        `Int32.Parse("not a number")` → `System.FormatException: Input string was not in a correct
        format.`, caught and returned — the first C++ exception of the real binary through our SEH,
        clean on the first try. Nine more unaligned sites were fixed up along the way. `BRIDGE: all
        checks passed`, 0 unimplemented imports, 1 il2cpp guest thread running, alive 5 s and 30 s
        later; the app stays up indefinitely after that (user-confirmed). After a fresh launch the
        ubtest runner, now with `MachFault`, still passes every check.
      - [x] **M3b, the InternalCall reverse thunks x64 → ARM64** (`engine/icall_bridge.{h,cpp}`,
        `engine/call_native_{arm64,sysv}.S`): host test green, **[i] confirmed on iPhone (2026-10-28, below)**. The game's
        x86-64 code calls engine functions that libunity provides as native ARM64 (AAPCS64);
        `IcallBridge::Make(fn, signature)` returns a guest x86 stub (through the new
        `Win32::Runtime::BindCallback`) that, called with the Microsoft x64 convention, re-lays the
        arguments for AAPCS64 and calls `fn`. Microsoft x64 gives each argument a positional slot;
        AAPCS64 fills x0–x7 and d0–d7 by two independent counters, so the thunk walks the arguments
        and, per the signature (`Int`/`Float` per arg + return), appends each to the next integer or
        floating register, then calls through a tiny trampoline (`ub_call_native`: loads the argument
        registers, returns the integer and floating results together). Up to 8 of each; the 16
        engine functions with more arguments (M1) and real stack arguments are not handled yet.
        Signatures are supplied explicitly here; M3c (below) derives them from the metadata.
        Host test `icall-bridge-test` (CI "Host tests", ASan/UBSan) drives native System V functions
        through the thunks: integer, pointer, 32-bit float and double arguments, their interleaving
        (independent register counters), integer vs floating returns, and six integer arguments (two
        off the Microsoft stack). Device self-test in the probe after `il2cpp_init`: registers native
        ARM64 stand-ins and calls their stubs through `CallWin64` with real Microsoft x64 placement
        (ints in rcx/rdx/r8/r9, floats in xmm0–3) — `AddInts`, `MixSum` (interleaved int/double,
        double return) and `ScaleFloat` (a true 32-bit float argument).
        **[i] on iPhone (2026-10-28): `ICALL: all checks passed`** — `AddInts(7,3,5)=50307`,
        `MixSum(1,2.0,3,4.0)=4321`, `ScaleFloat(2.5)=5`; both bridge directions confirmed in one run.
        Running the Windows DLL test in the same app session *after* il2cpp crashes: both runners share
        the mini Win32 (module list, TLS and unwind registries, thread runner, guest caller), and the
        ubtest runner starts a second FEX engine next to il2cpp's live one, then resets those globals
        while il2cpp's thread still runs. The product runs one game per process, so instead of
        supporting that: each runner refuses to start once the other has run in this process
        (`ub_il2cpp_probe_started`, `ub_win32_device_has_run`), and the app greys out the other button
        and says to reopen it.
      - [x] **M3c, InternalCall signatures from the metadata; the host-callback APIs intercepted**
        (`engine/il2cpp_intercept.{h,cpp}`, 2026-10-28): host test green (`il2cpp-intercept-test`,
        CI "Host tests", ASan/UBSan; also clean under clang), **[i] confirmed on iPhone (2026-10-28,
        commit `aa5b781`, run below)**.
        - `Il2cppBridge::Override(name, native)` makes `Symbol(name)` hand out a native replacement;
          `Il2cppBridge::Forwarder(name)` is an always-forwarding thunk to the real guest export (also
          for the refused host-callback names), which the replacements call.
        - **`il2cpp_add_internal_call`** is replaced: the registered name (`Ns.Class::Method`,
          `Ns.Outer/Inner::Method`, optionally with a `(Type,Type)` list, commas inside `<>`/`[]` not
          counted) is looked up through the metadata API (`il2cpp_domain_get_assemblies` → every image
          → `il2cpp_class_from_name`, nested types via `il2cpp_class_get_nested_types`, then
          `il2cpp_class_get_methods` filtered by name, the InternalCall impl flag `0x1000` and, if
          given, the parameter count). `il2cpp_method_get_flags` (static or not: `this` first),
          `_get_param`/`_get_return_type`, `il2cpp_type_get_type`/`_is_byref`,
          `il2cpp_class_is_enum`/`_enum_basetype`/`_is_valuetype` classify each type: by-ref,
          pointers, objects, strings, arrays, 32/64-bit integers → `Int`; `R4`/`R8` → `Float`;
          `bool`/`u1` → `UInt8`, `i1` → `Int8`, `char`/`u2` → `UInt16`, `i2` → `Int16`; enums by
          their underlying type; generic instances of classes → `Int`. Refused with a logged reason:
          value types by value, generic value types, generic parameters, more than 8 integer or 8
          floating arguments (AAPCS64 stack). Overloads with different ABIs are logged and the first
          is used. The result goes to `IcallBridge::Make`, and the stub to the real
          `il2cpp_add_internal_call`. Names not in the metadata (stripped) are counted, not logged.
        - Registrations before `il2cpp_init` (metadata not loaded) are kept; `il2cpp_init` and
          `il2cpp_init_utf16` are replaced too and register them once the real one returns success.
        - `IcallBridge` gained the narrow kinds `Int8/UInt8/Int16/UInt16`, sign/zero-extended in both
          directions (Microsoft x64 leaves the upper bits of a narrow argument or result undefined;
          Apple arm64 callees assume arguments extended to 32 bits), up to 16 arguments (8 + 8), and
          `FitsRegisters`, which `Make` checks.
        - **Host callbacks** (all integer/pointer, each wrapped once per function): `il2cpp_set_memory_callbacks`
          (the seven allocator functions, the wrapped table kept for the process),
          `il2cpp_register_log_callback`, `il2cpp_set_find_plugin_callback`,
          `il2cpp_gc_set_external_allocation_tracker`, `il2cpp_gc_set_external_wbarrier_tracker`,
          `il2cpp_gc_foreach_heap` and `il2cpp_gchandle_foreach_get_target` (callbacks declared with
          three integer slots, which covers both the public `(data, userData)` and Boehm's
          `(userData, start, end)` shape). **Still refused:** `il2cpp_unity_install_unitytls_interface`
          (a version-specific table of ~60 TLS functions, some with structs by value) and
          `il2cpp_register_debugger_agent_transport` (left out since M1). So 8 of the 10, plus
          `il2cpp_init*`. Open: the plugin path the find-plugin callback returns is an Android path.
        - Host test: a fake metadata API (results with junk above bool/int, as from MSVC) and native
          stand-ins; registration before/after `il2cpp_init`, int/float/bool/ushort/enum-in-nested-class,
          an instance method, a second image, overload by parameter list, the refusals and counters,
          the derivation alone, memory/log/heap-walk callbacks called back as Microsoft x64.
        - Device test in the probe after the M3b test (only through the bridge's function pointers,
          as libunity will hold them): registers native ARM64 functions as the real game's
          `UnityEngine.Mathf::ClosestPowerOfTwo`, `IsPowerOfTwo`, `GammaToLinearSpace`, `HalfToFloat`,
          `FloatToHalf`, `PerlinNoise` (each skipped if stripped from Fellworld's metadata) and the
          instance `UnityEngine.GameObject::get_activeSelf` (object from `il2cpp_object_new`, kept
          by a GC handle), runs each through `il2cpp_runtime_invoke` and checks our function was hit
          with the right values; then `il2cpp_gchandle_foreach_get_target` (must see that object)
          and `il2cpp_gc_foreach_heap` with an ARM64 callback.
        - **Device run (iPhone 15, iOS 26.6.2): `INTERCEPT: all checks passed`**, along with BRIDGE and
          ICALL in the same run. Signatures derived from Fellworld's real metadata:
          `Mathf::IsPowerOfTwo` `u8(i)` (64 → 1, 63 → 0), `GammaToLinearSpace` `f(f)` (1.5 → 4.5),
          `FloatToHalf` `u16(f)` (21 → 42), instance `GameObject::get_activeSelf` `u8(i)`, where
          our function got the managed object as `this`. Each ran managed wrapper → il2cpp icall
          lookup → our stub → AAPCS64. `ClosestPowerOfTwo`, `HalfToFloat`, `PerlinNoise` are stripped
          from this game's metadata and were skipped. `gchandle_foreach_get_target` called our
          ARM64 callback with `(target, userData)` and saw our object; `gc_foreach_heap` called it
          twice with `(section, userData, 0x40000)`, so userData is the second argument and a third
          (size) follows. The three integer slots covered that. 4 registered, 0 failed. 23 more
          unaligned sites were fixed up on the way; 0 unimplemented imports; alive 5 s later (the
          log ends there, as it was sent before the 30 s line).
        - Also: CI "Host tests" now also runs on changes under `engine/` (it did not before).
- [x] **M3d, Unity's Android engine under Husk's runtime, next to GameAssembly under FEXCore**
      **[i] reached on iPhone 15, iOS 26.6.2, 2026-10-28 (third run, commit `7ce09d3`)**
      (2026-10-28, in progress: CI "Probe IPA" green on the first try, run 40719413995, commit
      `22dd07c`: all of Husk's C/ObjC sources compiled and linked, IPA 0.86 → 1.58 MB;
      **[i] on iPhone pending**).
      - Husk's translation layer (`src/translation-layer{,-next}`, ~59k lines C/ObjC, GPL-2.0-or-later)
        is fetched at a pinned commit (`scripts/fetch-husk.sh`, Husk `4ac6552`) and compiled into the
        probe app unmodified, with Husk's own build settings (`app/project.yml`; `third_party/husk/PROVENANCE.md`).
        Not in the repository. Its loader core alone pulls in most of it (bionic's tables reach JNI,
        Dalvik, EGL, audio), so the whole C side is built; nothing from Husk's app (QEMU, ANGLE, UI).
      - Executable memory: Husk's loader asks for a StikDebug region by name
        (`husk_ios_jit_get_mapping`, which Husk's QEMU library exports); `engine/unity_host.cpp`
        provides it from the same BreakpointJIT allocator FEXCore uses, one 128 MiB region on first use.
      - **The virtual `libil2cpp.so`** (`app/Sources/unity_loader.c`): `dlopen`, `android_dlopen_ext`
        and `dlsym` of every Android library bind (Husk's `tl_ld_interpose`) to ours: `libil2cpp.so`
        by any path is our handle, `dlsym` on it is `Il2cppBridge::Symbol` (with the M3c overrides),
        a global `dlsym` of an `il2cpp_*` name too; everything else goes on to Husk's bionic.
      - The user copies `libmain.so` and `libunity.so` from Unity's Android player for the game's
        version (2021.3.18f1: `Editor/Data/PlaybackEngines/AndroidPlayer/Variations/il2cpp/Release/Libs/arm64-v8a/`)
        into `Files › On My iPhone › UB Probe › Unity`; the app writes `base.apk` there (stored zip,
        both libraries under `lib/arm64-v8a/`, data 16 KiB-aligned with Android's `0xd935` extra
        field; checked on the host with Python's `zipfile`: valid, CRCs, alignment).
      - Device step (after the il2cpp tests, same button): checks the virtual library
        (`il2cpp_domain_get` through `dlopen`/`dlsym`), then Husk's `tl_unity_start` with the APK:
        JNI and Husk's Java HLE world, `libmain.so` loaded and its `JNI_OnLoad`, then
        `NativeLoader.load` (libmain loads `libunity.so`: map, relocate, constructors, `JNI_OnLoad`).
        Logs every `libil2cpp.so` open/lookup and the unresolved imports. Stops there: the engine's
        own start (`initJni`, `nativeRender`) would run `il2cpp_init` a second time and needs EGL.
      - **First device run (2026-10-28, iPhone 15, iOS 26.6.2):** the il2cpp part all green as before,
        the APK written (25.7 MB), the virtual `libil2cpp.so` answered (`il2cpp_domain_get` through
        `dlopen`/`dlsym` = the domain). Husk's loader then refused to map anything: `the writable and
        executable views are 8161 MiB apart: too far for adrp`. The allocator places the region's
        writable alias anywhere (`VM_FLAGS_ANYWHERE`, here 8 GiB above the executable view); Husk
        retargets code at the writable view with `adrp` and needs them within ±3 GiB, and its own
        search (16 MiB steps out to 2 GiB) found nothing near: below the region the address space was
        taken, above it is the shared cache. **Fix:** `engine/unity_host.cpp` walks the address space
        (`vm_region_64`) within ±3 GiB of the executable view, logs the free gaps, and remaps the
        writable view into the nearest one that fits (128 MiB, shrinking to 48 MiB if needed); and
        the app requests Husk's region at the start of the run, before il2cpp_init fragments the
        address space, when `Unity/libunity.so` is present.
      - **Second run:** the region fix works (Husk's region taken at launch: rx `0x1137e8000`, rw 128 MiB
        above it, no move needed). Husk then **loaded, relocated and initialised `libmain.so`** (20
        relocations, 32 `adrp` and one `tpidr` patched), and libmain's `JNI_OnLoad` stopped at
        `FindClass("com/unity3d/player/NativeLoader")`: NoClassDefFoundError → FatalError → abort.
        Husk runs Unity's Java side for real in its own Dalvik interpreter and takes the classes from
        the APK's `classes.dex`, which our APK lacked. **Fix:** Unity's Android player ships a
        ready `Variations/il2cpp/Release/Classes/classes.dex` (DEX 035, 119 KB); the user copies it
        into the Unity folder with the two libraries, and the APK carries it (rewritten on every run).
      - **Third run: `UNITY: engine loaded (NativeLoader.load succeeded)`.** With `classes.dex`
        (120 classes) in the APK: libmain's `JNI_OnLoad` → `0x10006` (JNI 1.6); `NativeLoader.load`
        made libmain load **`libunity.so` (25.4 MiB): 54,766 relocations, 3,880 `tpidr` and 50,632
        `adrp` sites patched, 5,346 `x18` instructions rewritten, all 424 constructors run, its
        `JNI_OnLoad` called**; `NativeLoader.load -> 1`, **0 unresolved imports**. libmain opened
        the virtual `libil2cpp.so` itself (as on Android) and asked it for `JNI_OnLoad`, which
        GameAssembly does not export (NULL, harmless: on Android libil2cpp has none either worth
        calling here). In the same process: GameAssembly under FEXCore with il2cpp up and every
        BRIDGE/ICALL/INTERCEPT check passing. Husk's region at launch: rx `0x1174e8000`, rw 128 MiB
        above (no move needed).
      - Next (M3e): let libunity start il2cpp itself (probe without our own `il2cpp_init`), then
        `initJni`/first `nativeRender` without graphics (probe without our own `il2cpp_init`), then
        `initJni`/first `nativeRender` without graphics; the game's data as the APK's
        `assets/bin/Data`; ANGLE for EGL/GLES.
- [ ] **M3e, the engine starts il2cpp itself** (2026-10-28, built, **[i] on iPhone pending**). App
      button "Run Unity engine (libunity starts il2cpp)":
      - `ub_il2cpp_probe_set_engine_mode`: the probe loads GameAssembly, runs its TLS callbacks and
        `DllMain`, sets the data/config dirs, wires `Il2cppBridge`, `IcallBridge` and the intercept
        (`runtimeUp = false`, so InternalCalls registered before `il2cpp_init` wait and are made
        when the intercepted `il2cpp_init` succeeds), and stops: no `il2cpp_init` of ours, no tests.
        libunity's `il2cpp_set_data_dir`/`il2cpp_set_config_dir` (an Android `jar:` path GameAssembly's
        Windows file I/O cannot open) are redirected to the device's `<Game>_Data/il2cpp_data`.
      - The APK now also carries the game's `<Game>_Data` as `assets/bin/Data/` (without
        `il2cpp_data` and the Windows `Plugins`), streamed (CRC pass, then copy; any file size within
        zip32), rewritten only when the inputs (name, path, size, mtime) change. A `unity default
        resources` in the Unity folder replaces the game's Windows copy. Host-checked with Python's
        `zipfile` (nested folders, skips, a file larger than the copy buffer, the cache).
      - `pthread_create` of the Android libraries is interposed so each of Unity's threads registers
        with `MachFault` (fault reports instead of a silent exit).
      - Then Husk's `tl_unity_run`: `initJni`, `nativeInitWebRequest` and the helper classes, the
        UnityMain thread (`nativeRecreateGfxState`, `nativeResume`, `nativeRender` per frame), with
        `TL_FILE_TRACE`/`TL_DL_TRACE` on; the probe reports frames, the libil2cpp.so lookups and the
        InternalCall counts (registered / absent / not bridgeable) at 1, 5, 10 and 30 s. Expected
        stops: no EGL display (no ANGLE yet), the `StandaloneWindows64` platform tag in the data, the
        D3D11-only shaders (M4).
      - **First device run (2026-10-28):** the APK with the game's data (15 files, 77 MiB; APK
        107 MB), libmain/libunity loaded as in M3d, `initJni` done, UnityMain started,
        `nativeRecreateGfxState` and `nativeResume` returned, and the engine's own start-up ran:
        `MemoryManager: Using 'Dynamic Heap' Allocator`, `SystemInfo CPU = ARM64, Cores = 6,
        Memory = 11447mb`, `Version '2021.3.18f1 (3129e69bc0c7)' ... Scripting Backend 'il2cpp'`.
        **libunity opened the virtual libil2cpp.so and resolved 229 il2cpp_* functions** through the
        bridge (one miss: `JNI_OnLoad`). It then stopped with the dialog `Not enough storage space to
        install required resources` after `stat(.../base.apk/assets/bin/Data/Managed) -> -1`: an
        Android build carries il2cpp's data (`Metadata/`, `Resources/`) as `assets/bin/Data/Managed`
        and copies it to `files/il2cpp` before starting il2cpp; the Windows build has it in
        `<Game>_Data/il2cpp_data`, which the APK left out. Also missing (logged, not fatal):
        `assets/bin/Data/unity_app_guid`. No `il2cpp_init` yet, so 0 InternalCalls. **Fix:**
        `il2cpp_data` goes into the APK as `assets/bin/Data/Managed`, plus a generated
        `unity_app_guid`. Harmless on the way: OBB lookups (Java `ZipFile` not implemented by
        Husk), `nativeInitWebRequest` not registered, the engine's fault-signal handlers recorded
        but not installed by Husk.
      - **Second device run:** with `Managed/` in the APK the engine copied il2cpp's data to
        `files/il2cpp` (`Metadata/global-metadata.dat`, `Resources/mscorlib.dll-resources.dat`,
        `unity.ver`), then called `il2cpp_set_config_dir` and `il2cpp_set_data_dir` (both redirected
        to the device's `il2cpp_data`) and **started il2cpp itself**: GameAssembly's start-up ran as
        in M2f (the same unaligned-atomic fixups, il2cpp's first thread). Then a fatal
        `EXC_BAD_ACCESS` in native code of the app binary (`host_pc=0x102768a2c`, not a FEX guest
        thread), `fault_addr=0x328`: a function writing fields of a struct at `x0 = NULL`. The report
        had no names, so `engine/mach_fault.cpp` now adds the registers (x0-x28, fp, lr, sp), the
        PC and LR as `image!symbol+offset` (dladdr; Husk's `tl_ld_symbol_at` for the Android
        libraries) and the frame-pointer chain (read with `vm_read_overwrite`, so a broken frame
        ends the walk instead of faulting in the report).
      - **Third device run, named:** `pc = FEXCore::Context::ContextImpl::CreateThread+0x34`, on the
        host thread il2cpp started with `CreateThread` (its finalizer) right after the engine's
        `il2cpp_init` began: `new InternalThreadState` (an aligned allocation,
        `aligned_alloc(4096, 0x2000)` → the system `malloc`, FEX's own allocator is off on Darwin)
        returned NULL and FEX wrote through it. The same path never failed while only GameAssembly
        ran (M2f, M3a-c); with the Unity engine in the process the system allocator ran out:
        memory (the iOS limit) or address space. Unity also reports `Memory = 11447mb` on a 6 GB
        phone, so it may size its heaps for twice the RAM. Not guessed further: `MachFault::DumpMemory`
        (footprint, `os_proc_available_memory`, mapped address space, the 8 largest map entries
        with their VM tags) now goes into every fault report and is logged before the engine,
        after `NativeLoader.load`, before the engine's `il2cpp_init` and at 1/5/10/30 s.
      - **Fourth device run: not memory.** Footprint 276 MiB with 2795 MiB still granted, address
        space ample, at the same fault. FEXCore allocates its thread state through its own allocator,
        **rpmalloc** (`ENABLE_FEX_ALLOCATOR` is on for Darwin; `FEXAllocOperators::operator new` →
        `rpaligned_alloc`), which keeps a heap per host thread and sets it up on a thread's first
        allocation; a failed mapping would have logged `Failed to map VMA region.`, which did not
        appear, so the per-thread heap set-up returned nothing. Step taken: every new host thread
        that runs guest code (il2cpp's threads in `RunGuestThread`, the engine's threads in
        `BridgeCall`) now calls `FEXCore::Allocator::InitializeThread()` (`rpmalloc_thread_initialize`)
        and checks the heap with an allocation of the same shape (`aligned_alloc(4096, 8192)`) before
        FEX's `CreateThread`; if that still fails the thread is not started (logged) instead of FEX
        writing through NULL.
      - **Fifth device run:** `FEX thread heap ready` on both new threads and `CreateThread` got
        further, then the next rpmalloc allocation on the same thread returned NULL
        (`OpDispatchBuilder::OpDispatchBuilder+0x28` with `this = NULL`, from
        `ContextImpl::InitializeCompiler`), again with no map failure logged. rpmalloc maps one
        **256 MiB span, 256 MiB-aligned (512 MiB reserved), per thread heap and page type**; with the
        Unity engine in the process many host threads run guest code. **Fix:** FEXCore for iOS is
        now built with `ENABLE_FEX_ALLOCATOR=OFF` (`scripts/build-fexcore-ios.sh`): its internal
        allocations go to the system malloc through the Darwin branch AetherPS4's tree already has
        (`posix_memalign`, `malloc_size`); rpmalloc is no longer built. This changes every FEX run,
        so the earlier device checks (il2cpp probe: BRIDGE/ICALL/INTERCEPT; the Windows DLL test)
        are to be repeated with it.
      - **Sixth device run (both buttons): the app died silently right after loading GameAssembly**,
        before FEXCore's first JIT region, with no report (the fault catchers were only installed
        after the engine was created). The system branch of FEX's `AllocatorHooks.cpp` is written
        for glibc: Darwin's `aligned_alloc`/`posix_memalign` return NULL (EINVAL) for an alignment
        below `sizeof(void*)`, and `aligned_alloc` for a size that is not a multiple of it, and FEX
        asks for `alignof(T)` of 1, 2 or 4 (`fextl::vector<uint8_t>`, ...). **Fixes:**
        `scripts/build-fexcore-ios.sh` patches that branch at build time (idempotent, like the CMake
        hook; checked on a copy of the real file: three call sites, a second run changes nothing):
        alignment raised to at least 16 (a power of two), the size rounded up; and the il2cpp probe
        now installs the crash catcher and `MachFault` before `GuestEngine::Create`, so a fault in
        FEXCore's own start-up is reported.
      - **Seventh device run (2026-10-28): no crash on either button.** "Run il2cpp_init": BRIDGE,
        ICALL and INTERCEPT all pass again with FEX on the system malloc. **"Run Unity engine": the
        engine started il2cpp itself** (`il2cpp_init` through the virtual libil2cpp.so, 230 symbols
        looked up, 2 not exported: `JNI_OnLoad`, `end`), and **registered its InternalCalls through
        the M3c intercept: 1,341 registered with signatures from the metadata, 18 refused**
        (more than 8 arguments of one register kind, e.g. `Graphics::Internal_DrawMesh_Injected`,
        `Mesh::SetIndicesImpl`, `TextGenerator::Populate_Internal_Injected` with 23), 7,063 names
        not in Fellworld's metadata (stripped). `il2cpp_unity_install_unitytls_interface` refused
        as planned. Footprint ~250 MiB. Then, as expected, the engine refused the data:
        `globalgamemanagers` was `created for another build target ... File's Build target is: 19`
        → `Unable to initialize the Unity Engine`. **Fix:** the APK copy of every serialized file
        built for a desktop target (2, 5, 19, 24) now says 13 (Android): the field after the Unity
        version string in the metadata (header: 20 bytes before v22, 48 from v22; endianness from
        the header byte); the game's own files are untouched. Host-checked with synthetic headers
        (v22 LE, v17, v22 BE, an Android file and a JSON file left alone; zip CRCs valid). The APK
        input stamp got a format number so existing APKs are rewritten.
      - Open for the stack-argument InternalCalls (18): `ub_call_native` and `Signature` need
        AAPCS64 stack slots (as the 16 seen in M1).
      - **Eighth device run: the engine accepted the game's data.** 7 serialized files rewritten
        to build target 13; `globalgamemanagers` loaded (`Company Name: FellworldDev`, `Product
        Name: Fellworld`), il2cpp started by the engine and the 1,341 InternalCalls registered as
        before. Then `E/Unity: Unable to retrieve the default EGL display!` and the engine ended
        the process itself (no fault, no report): **the expected stop, M3e's goal reached** — the
        engine runs the game's start-up up to graphics initialisation.
- [ ] **M3f, graphics: EGL/GLES for the engine.** Husk gives the engine EGL and GLES through
      **ANGLE** (GLES over Metal), passed to `tl_unity_start` as `angle_egl`/`angle_gles` with a
      `CAMetalLayer`. Husk builds it from WebKit's ANGLE tree with its Xcode project
      (`scripts/build_angle_ios.sh` in Husk: sparse checkout of `Source/ThirdParty/ANGLE`,
      `Configurations`, `Tools/Scripts`, `Tools/ccache`, ~260 MB; `xcodebuild archive`, two passes
      for the entry-point names), no depot_tools/gn. Plan: build it the same way in CI "Probe IPA"
      (cached), embed `libANGLE-shared.dylib` in the probe app, give the run a Metal layer view,
      and see the first `nativeRender`. Then the D3D11-only shaders (M4) decide what is drawn.
      - **Built (2026-10-28), [i] on iPhone pending:** `scripts/build-angle-ios.sh` (after Husk's,
        WebKit pinned at `7e68a669`, `DEVELOPER_DIR` passed through `env -i` so the workflow's Xcode
        is used, deployment target 17.0) writes `build/angle/libANGLE-shared.dylib` (install name
        `@rpath/...`); CI "Probe IPA" caches it by the script's hash (`angle-ios-v1-...`), builds it
        only on a miss (job timeout raised to 180 min for that), embeds and signs it in the app's
        `Frameworks/`. The engine run passes it to `tl_unity_start` (`angle_egl`, found next to the
        executable with `dladdr`) with Husk's off-screen mode: no Metal view yet, the engine draws
        into a pbuffer and Husk saves frames 1-3 and then every 60th as `latest.bmp` into
        `Documents/Frames` (viewable in the Files app; they stay on the device). The run reports
        frames rendered and presented at 1/5/10/30/60 s.
      - **First device run with ANGLE:** ANGLE loaded, the EGL display was created (ANGLE over
        Metal), the engine got past the old stop. Then Unity opened a dialog "Warning: Your device
        does not match the hardware requirements of this application." and rendered 0 frames in
        60 s, no fault: it waits for the dialog's answer (Husk only logs dialogs).
      - **Next run, [i] pending:** a JNI HLE table (`g_dialog_hle` in `unity_loader.c`, registered
        before `tl_unity_start`) answers dialogs: `AlertDialog.Builder.setPositiveButton` keeps the
        listener, `show()` logs `DIALOG ...` and 500 ms later calls its `onClick(dialog, -1)` (OK).
        `TL_EGL_TRACE=1` logs EGL configs and contexts, to see which hardware check Unity fails
        (GLES version or config attributes suspected).
      - **Device run:** no crash; `DIALOG` logged and answered, but the listener is the engine's
        own `java.lang.reflect.Proxy` (from `ReflectionHelper.newProxyInstance`), so the plain
        `onClick` call went nowhere (`UNIMPLEMENTED ... Proxy.onClick`) and the engine kept
        waiting: 0 frames, `Frames` empty. The EGL trace shows the display and then nothing: no
        `eglChooseConfig` before the dialog, so the hardware check is not about EGL configs.
      - **Fix, [i] pending:** a Proxy listener is called through Husk's `tl_proxy_call`, i.e.
        Unity's native `ReflectionHelper.nativeProxyInvoke(handle, "onClick", [dialog, -1])`.
      - **Device run: past the dialog, first GLES context.** The click reached the engine (the
        dialog came a second time, OK again), then: `eglChooseConfig` (ES3 bit), off-screen
        surface 2556x1179, `eglCreateContext` (client version 2), `eglMakeCurrent` on UnityMain
        and UnityGfxDeviceWorker; `GL_RENDERER = ANGLE (Apple, ANGLE Metal Renderer: Apple A16
        GPU ...)`, `GL_VERSION = OpenGL ES 3.0 (ANGLE ...)`, the extension list. Then
        `E/Unity: The resource Internal-ErrorShader.shader could not be loaded from the resource
        file!` three times and a null-pointer read in libunity (fault address 0x38): **the APK had
        no `assets/bin/Data/unity default resources`** — a Windows build keeps it in
        `<Game>_Data/Resources/`, and Unity's Android copy was not in `Documents/Unity`.
      - **Fix, [i] pending:** the APK always gets `assets/bin/Data/unity default resources`:
        Unity's Android copy from `Documents/Unity` if there (GLES3 programs), else the game's
        Windows copy from `Resources/` (loads, but D3D11 programs only).
      - **Device run with Unity's Android copy:** no more shader errors; the engine loaded its
        built-in resources, reused its shader cache, started FMOD (`24000 Hz stereo`) and read
        `globalgamemanagers.assets`. Then FEX: `NoExec instruction in entry block` — guest code
        called `call rax` into libunity.so+0x613f1c, ARM64 code. That function fills
        `{count, max, buffer}` from the engine's unwinder: the `size_t (*)(Il2CppMethodPointer*,
        size_t)` the engine hands to **`il2cpp_override_stack_backtrace`**, an API not on the
        host-callback list, so it went to the guest unwrapped.
      - **Fix, [i] pending:** `il2cpp_override_stack_backtrace` is intercepted and not passed on
        (a host unwinder cannot walk the guest's x86 stack; il2cpp keeps its own). Also
        intercepted, with wrapped callbacks: `il2cpp_class_for_each`,
        `il2cpp_unity_liveness_allocate_struct` (both callbacks), and
        `il2cpp_unity_set_android_network_up_state_func`. All four are on the bridge's
        host-callback list. Host tests cover the refusal and the liveness wrap.
      - **Device run:** the backtrace override was refused as planned (`UB_IL2CPP_INTERCEPT ...
        not installed`) and the engine got further: it loaded the game's scene data, and now
        reports `Desired shader compiler platform 5 is not available in shader blob` for each of
        the game's shaders (5 = GLES3x; the game's shaders are D3D11 only, **as expected: M4**).
        Then `mm: mmap FAILED len=0x1fffc000 prot=0 flags=0x22 errno=12`, a 512 MiB address-space
        reservation by the engine refused with ENOMEM, and a null-pointer write in libunity right
        after (its allocator did not expect the failure). Address space mapped (without the
        kernel's reserved ranges at 0xfc0000000 and 0x1000000000): ~7 GiB before the engine
        (mostly the shared cache), ~12.5 GiB at the fault.
      - **Next, [i] pending:** the memory report now also walks the address space below the
        first kernel-reserved range: mapped/reserved/free totals, the largest free gap, how many
        gaps of 512 MiB or more are left, and the totals by VM tag. That shows whether the
        reservation failed for lack of a large enough gap (fragmentation, or a low ceiling for an
        app without the extended-virtual-addressing entitlement) and who holds the space.
      - **Device run: the address space is full.** Below the first kernel range:

        | when | mapped | of it reserved, no access | free in gaps | largest gap |
        |---|---|---|---|---|
        | before the engine | 7,146 MiB | 4 MiB | 1,071 MiB | 721 MiB |
        | after NativeLoader.load | 7,524 MiB | 259 MiB | 693 MiB | 292 MiB |
        | before il2cpp_init | 10,750 MiB | 3,006 MiB | 785 MiB | 230 MiB |
        | at the fault | 12,814 MiB | 3,984 MiB | 513 MiB | 207 MiB |

        Tag 32 (the shared cache) is 5,472 MiB throughout; tag 0 (plain mmap) grows from 1,210 to
        6,368 MiB, ~3 GiB of it reserved without access between `NativeLoader.load` and the
        engine's `il2cpp_init` (the engine's start-up). The highest mappings are near 0x3e3000000:
        the app's usable range ends around 16 GiB, not at 0xfc0000000, so ~8 GiB are left after
        the shared cache, and no gap of 512 MiB remains for the allocator's reservation.
      - **Next, [i] pending:** `TL_MM_TRACE` on (Husk logs every guest mmap; one of 64 MiB or more
        with the library function that asked), large `VirtualAlloc` reservations from the game
        side logged (`UB_WIN32 VirtualAlloc(...) N MiB`), the report reads the real end of the
        address space from `TASK_VM_INFO.max_address` and counts the space above the last mapping.
        The entitlement `com.apple.developer.kernel.extended-virtual-addressing` is requested;
        whether the signing grants it shows in that end address. `TL_EGL_TRACE` off again.
      - **Device run (signed with a free developer account in Sideloadly):** the address space
        ends at `0x458000000` (~17.4 GiB; the entitlement is not granted, as expected for a free
        account). The trace names the holder: **libunity's low-level virtual-memory allocator**
        (vtable at libunity+0x1804960, reserve at +0x36595c) reserves a 256 MiB region aligned to
        256 MiB per allocator (alignment hard-wired, `mov w8, #0x10000000`; ownership keyed by
        address >> 28) through Baselib's reserve (+0xeec74): `mmap(NULL, 0x1fffc000, PROT_NONE)`,
        then `munmap` of the edges outside the aligned window. Ten regions at start-up, more while
        running, sixteen (4 GiB) at the fault; the guest's mmaps net 4.6 GiB, the footprint is
        ~300 MiB. The seventeenth found no 512 MiB gap (880 MiB free in pieces). No large
        `VirtualAlloc` on the game side.
      - **Fix, [i] pending:** `mmap`/`mmap64`/`munmap` of the Android libraries are interposed in
        front of Husk's (`unity_loader.c`): a reservation of the form `2R - page` (R a power of
        two >= 64 MiB, anonymous, PROT_NONE, no address) gets the aligned window directly from
        `vm_map` with an alignment mask, so Baselib finds it aligned and skips the front unmap; the
        tail it then unmaps was never mapped and is ignored. Needs an aligned 256 MiB slot instead
        of a 512 MiB gap and leaves no trimmed holes. The report counts these reservations. If
        Unity wants more regions than ~8 GiB hold, the next lever is fewer or smaller regions.
      - **Device run:** the aligned reservations work (`13 aligned reservations (0 not)` after
        1 s, no trimmed holes), but the engine still wants more: at the fault ~16 regions (3,984
        MiB reserved), 856 MiB free in pieces, the largest 368 MiB, and no aligned 256 MiB slot
        left, so the fallback through Husk failed too (`mmap FAILED`, same null write). Thread
        stacks (tag 30) grew from 106 to 528 MiB while the engine ran.
      - **Next, [i] pending:** the Android side sees 2 cores (`TL_NCPU=2`, and a
        `sched_getaffinity` in front of Husk's, which ignores it; Unity read its big.LITTLE mask
        `0x3f` there): fewer job workers, so fewer threads, stacks and per-thread allocators with
        their regions. The report counts the threads the Android libraries start.
      - **Device run:** `Cores = 2` took effect (stacks before `il2cpp_init` 39 MiB instead of
        106; 20 threads after 1 s), but the engine still wants ~16 regions (3,985 MiB reserved at
        the fault, same crash). So the regions are per allocator, not per worker. The mm trace
        shows how little of them is used: summing the commits (`mprotect` rw) per 256 MiB region
        over three runs, **the highest committed offset is 1-16 MiB in every region, always from
        its start** (16 MiB = one allocator block). Also found: since the aligned reservations
        came from `vm_map`, Husk's `MADV_DONTNEED` (zero-fill, only for its own mappings) did
        nothing on them.
      - **Fix, [i] pending:** a region request gets its 256 MiB-aligned window with only the
        **first 64 MiB reserved**; the rest stays unmapped and is mapped in 16 MiB steps when the
        engine commits past the mapped end (`mprotect`, `vm_map` at a fixed address, which fails
        as ENOMEM if something else is there). `munmap`/`madvise` act only on the mapped part;
        `MADV_DONTNEED` zero-fills it. Other mappings of the Android libraries that land in a
        window's unmapped part are recorded at `mmap` and passed through untouched. 16 regions:
        1 GiB of address space instead of 4. The report counts regions and extensions.
      - **Device run: the address space holds.** 13 regions after 1 s with 64 MiB each reserved,
        none grown; at the fault 3,939 MiB free, largest gap 1,088 MiB, no `mmap FAILED`. **The
        out-of-address-space stop is gone.** New stop, in the game's code: `UB_WIN32 baselib:
        cannot open B` (il2cpp loading a native library: `Baselib_DynamicLibrary_OpenUtf16`),
        then `unhandled exception 0xe06d7363` (an MSVC C++ exception, il2cpp's form of a managed
        one) twice, then a null-pointer fault in GameAssembly+0x1bf5fd right after the
        `RaiseException` that should not have returned. C++ exceptions were caught before (M2f,
        `FormatException` through `il2cpp_runtime_invoke`); here the search found no handler.
      - **Next, [i] pending:** an unhandled exception (other than MSVC's thread-naming one) logs the
        frames the search walked (module offset, unwind info or not, handler, frame, why it
        stopped) and, for il2cpp's C++ exceptions, the managed exception's class and message; the
        failed library open logs the name's first bytes (to rule out a UTF-8/UTF-16 mix-up).
      - **First frame (user-confirmed, same run):** `Documents/Frames` held a frame: a plain pink
        image, Unity's error shader, which is what every material without a GLES3 program draws
        (the game's shaders are D3D11 only; M4). **The engine renders through ANGLE on Metal.**
      - The game's `Plugins/x86_64/` holds `lib_burst_generated.dll` (Burst-compiled x86-64 code,
        Windows, like GameAssembly.dll): likely the library il2cpp failed to open. Being x86-64 PE
        code, it can run under FEXCore like GameAssembly once the PE loader loads it as a module.
      - **Device run with the exception report:** not Burst. The managed exception is
        `System.EntryPointNotFoundException: Unable to find an entry point named 'BCryptGenRandom'
        in 'BCrypt.dll'` (.NET's random numbers / `Guid.NewGuid` P/Invoke it; the failed open of
        "B", bytes `42 00 00 00`, is il2cpp's first try at the name). Our `bcrypt.dll` was a
        built-in with no functions. The search walked 4 and 16 guest frames (`__CxxFrameHandler`
        frames among them, none catching this) up to `0x1031c0000 (no module, no unwind info)`, the
        bridge where libunity called into the game: the exception would have to cross host frames,
        which it cannot, so `RaiseException` returned and the code after it faulted.
      - **Fix, [i] pending:** `bcrypt.dll` gets `BCryptGenRandom` (system-preferred RNG or the RNG
        handle, `arc4random_buf`), `BCryptOpenAlgorithmProvider` ("RNG" only) and
        `BCryptCloseAlgorithmProvider`. Open: what to do with a managed exception that reaches the
        bridge boundary uncaught (on Android it would reach libunity's own C++ frames).
      - **Next device run:** the same `EntryPointNotFoundException` for `BCryptGenRandom`, frame for
        frame. The CI build of the fix had succeeded, but the log could not tell which IPA ran.
        Now the launch line carries the build (`commit …, Probe IPA run N`, a `build-info.txt`
        that CI writes into the bundle), and a function that `Baselib_DynamicLibrary_GetFunction`
        or `GetProcAddress` does not find is logged with its module.
      - **Device run (commit b081acd, run 47, the right build):** the BCrypt functions are there,
        but il2cpp never got to them: `cannot open B`, then `no function BCryptGenRandomW /
        BCryptGenRandom in (unknown module)`. So opening the library failed, and il2cpp went on
        as if it had not (no `DllNotFoundException`): the error state we set was not where it
        looked. `Baselib_DynamicLibrary_OpenUtf16` returns a `Baselib_DynamicLibrary_Handle` by
        value, and the evidence fits a hidden return slot in RCX (the "name" read from RCX was
        the caller's uninitialised slot, our error landed in the real name). Then
        `Baselib_SystemSemaphore_CreateInplace`, the same shape, has keyed every semaphore by the
        slot and never written the handle: il2cpp's baselib semaphores have been no-ops.
      - **Fix, [i] pending:** the three functions returning a handle by value detect the
        convention per call (a return slot is a local just above the guest's `rsp`; a semaphore's
        memory or a name is not), log which one they saw (first four calls), and handle both:
        the handle into the slot and its address in RAX, or the handle in RAX. `OpenUtf16` also
        opens built-in DLLs not yet used (`bcrypt.dll`). `ubtest.dll` checks both conventions.
      - **Device run (run 48):** the semaphores return their handle **in RAX** (so they were
        right before; the hidden-slot guess was wrong for them), and `OpenUtf16` still gets the
        name "B" (its convention line was not logged: the four lines were shared and the
        semaphores used them up). So il2cpp really passes "B" and ignores the error state; where
        the "B" comes from is open (our `MultiByteToWideChar`/`LCMapString` check out).
      - **Next, [i] pending:** a failed `OpenUtf16` logs RCX/RDX/R8, the call site in GameAssembly
        and the 32 bytes behind RCX and RDX; each function logs its convention on its own. And a
        robust way past it: `GetFunction` on a handle we never gave out looks the name up among
        the functions the built-in DLLs implement (`BCryptGenRandom` is unique) and logs that.
      - **Device run (run 49):** the fallback works (`BCryptGenRandom from an unknown handle 0:
        bcrypt.dll's`), the `EntryPointNotFoundException` is gone. (The open gets "B" followed by
        zeros, with `0x17` 24 bytes on: the open question stays.) Next stop: the GC stops the world
        with `SuspendThread` and `GetThreadContext`, both unimplemented, then `MessageBox "Fatal
        error in GC": ResumeThread failed` and a fault.
      - **Fix, [i] pending: SuspendThread/GetThreadContext for guest threads.** A thread stops only
        outside guest code. The device bridge reports every crossing (`GuestLeft` with the guest's
        registers at each import/InternalCall, `GuestReturning` before going back,
        `GuestEntering`/`GuestExited` around every `CallWin64`: thread start, bridge, nested and
        probe calls, TLS callbacks); returning or entering blocks while suspended, checked against
        the suspend count with sequentially consistent atomics. `SuspendThread` waits until the
        thread is outside guest code (2 s at most, then logs); `GetThreadContext` returns the
        registers of its last exit (integer and control), or its stack base when no guest frames
        are live. `DuplicateHandle(GetCurrentThread())`, how the GC registers a thread, now gives
        a real handle per thread (it returned the pseudo handle). `ubtest.dll` checks it (bit 29).
      - **Device run (run 50):** the GC's stop-the-world goes through (no unimplemented
        `SuspendThread`, no "Fatal error in GC"). Next: another P/Invoke, `ntdll.dll!
        NtQueryDirectoryFile` (.NET's `Directory`/`FileSystemEnumerator` on Windows), not there:
        `EntryPointNotFoundException`, uncaught up to the bridge, the same fault after it. (The
        failed opens show what reaches `OpenUtf16`: a buffer whose first character is right and
        the rest is not a string: still open, the by-name fallback covers it.)
      - **Fix, [i] pending:** `NtQueryDirectoryFile` on a directory opened with `CreateFileW`
        (`FILE_FLAG_BACKUP_SEMANTICS`): classes 1, 2, 3 and 12, entries 8-byte aligned and
        chained, `ReturnSingleEntry`, `RestartScan`, a search pattern, an entry that does not fit
        kept for the next call, NT status codes. `ubtest.dll` imports it from its own `ntdll.def`
        and checks listing, end, restart with pattern and a wrong class.
      - **Device run (run 51): the engine renders.** `NtQueryDirectoryFile` resolved (by name, as
        BCrypt), and then **`after 5 s: 500 frames (498 presented)`**: the engine draws ~100
        frames a second through ANGLE on Metal (pink: the game's shaders are D3D11 only, M4).
        Then `System.MissingMethodException: UnityEngine.Mesh::SetArrayForChannelImpl(...)`: one of
        the 18 InternalCalls never registered because they need AAPCS64 stack arguments (more than
        8 integer or 8 floating arguments), uncaught up to the bridge, the same fault after it.
      - **Fix, [i] pending: InternalCalls with stack arguments.** `IcallBridge::LayOut` places the
        arguments past 8 of a kind on the stack the way AAPCS64 does (libunity is an Android
        library: one 8-byte slot each, in argument order, integer and floating alike, narrow
        integers extended), up to 32 arguments and 24 slots; `ub_call_native_stack`
        (`call_native_arm64.S`) puts them at the callee's sp, 16-byte aligned, and frees them
        through x29. The host build has no such layout to run it with: host tests check `LayOut`
        (24 alternating Int/Float arguments, a narrow one on the stack), the 33-argument refusal,
        and the derivation of the 9-argument `Mathf::Nine`, which now registers.
      - **Device run (run 52): 60 s without a crash, the game's main menu starting.** All 1,359
        InternalCalls registered (`0 not bridgeable`); 510 frames after 5 s, 651 after 10 s,
        1,205 after 30 s, 2,029 after 60 s (~27 a second after the first burst), all presented;
        17 regions, none grown; `UNITY: engine running`. The game's own C# logs: `game manager
        is online`, `Instantiating Event`, `Event state change of Event mainMenu is initiated`.
        **M3f's goal is reached: the engine runs the game and draws** (pink, M4).
      - **The "B" explained:** the same run shows `UnityPlayer.loadLibrary` failing for `libB.so`
        and `libn.so`. il2cpp asks the engine's find-plugin callback (`il2cpp_set_find_plugin_
        callback`) for a P/Invoke library, and the Windows GameAssembly passes UTF-16 where
        Android's libunity expects UTF-8 (it read "BCrypt.dll" as "B") and returns UTF-8 that
        il2cpp then reads as UTF-16 (the "B" `OpenUtf16` got). **Fix, [i] pending:** the callback
        gets an adapter (a stub of our own, not the generic integer thunk) that converts the name
        to UTF-8 for the engine and its answer back to UTF-16, kept valid for the process; host
        test. The by-name `GetFunction` fallback stays for answers that are Android paths.
        `TL_FILE_TRACE` is off (the engine polls the CPU frequency files every frame: 7,500 of
        8,200 log lines).
      - **The frame (user-checked):** `Documents/Frames/latest.bmp`, ~9 MB (2556x1179, 24-bit, the
        full surface), plain pink all over. Expected with URP: the final blit to the surface is a
        shader pass too, D3D11-only like the rest, so the error shader covers the whole frame;
        whether menu geometry is drawn below it cannot be seen until M4 gives the shaders GLES3.
- [ ] Synthetic APK from the user's Unity Android package + game data; platform field rewrite.
- [x] Prerequisite from M2e: TLS and exceptions in the mini Win32 — done, `il2cpp_init` succeeds on iPhone (M2f).
- [ ] M4: D3D11 shaders → GLES3.

## M4 research: D3D11 shaders → GLES3 (2026-10-27) [R]

Measured with `tools/research/*.py` (UnityPy, data only):

| | Fellworld (2021.3.18) | FantasyStudio (6000.0.60) |
|---|---|---|
| Shaders / passes | 32 / 77 (URP, TextMeshPro) | 55 / 139 (URP 2D) |
| Subprograms | 2,639 (245 vertex, 2,394 pixel) | 5,489 (2,317 vertex, 3,172 pixel) |
| Shader model | SM 4.0 (95 %), SM 5.0 | SM 4.0, few SM 5.0 |
| Geometry/hull/domain | none | none |
| Compute shaders | 0 | 1 |
| Unique DXBC programs | 506 | (not counted) |

- **DXBC in Unity player builds has no reflection** (`RDEF` is stripped): only `ISGN`/`OSGN` and
  `SHDR`/`SHEX`. Names and layouts live in Unity's own tables instead: per program
  `m_CommonParameters` (or per-subprogram parameters) with `m_TextureParams` (register `m_Index`,
  `m_SamplerIndex`, `m_Dim`), `m_ConstantBuffers` (name, size, members), `m_ConstantBufferBindings`
  (register), `m_Samplers`, `m_UAVParams`; names by `m_NameIndex`.
- **Target format, from Unity's own Android resources** (2021.3.18 Android module,
  `Data/unity default resources`: platforms 5, 9 = GLES3x, 18 = Vulkan; 153 GLES3 + 153 SPIR-V programs):
  a GLES3 program is **HLSLcc output text** (`hlslcc_mtx4x4unity_ObjectToWorld`, `u_xlat0`,
  `in_POSITION0`, `SV_Target0`, `UNITY_LOCATION`/`UNITY_BINDING` macros) with **vertex and fragment in
  one source**, split by `#ifdef VERTEX` / `#ifdef FRAGMENT`, stored as one vertex subprogram.
- **Converter**: [HLSLcc](https://github.com/Unity-Technologies/HLSLcc) (MIT) is the translator Unity
  itself uses for GLES3/Vulkan/Metal, so its output matches Unity's conventions. It reads reflection from
  `RDEF`; since that is stripped, the plan is to synthesise it from Unity's parameter tables (or feed
  HLSLcc's reflection structures directly). Alternative: dxbc-spirv (DXVK 3.0, MIT per mirror) for Vulkan,
  but then Unity's Vulkan binding scheme has to be rebuilt.
- **Plan (on device at import; game data never in CI):**
  1. For each unique D3D11 program pair (vertex + pixel), build reflection from the parameter tables,
     run HLSLcc → GLSL ES 3.0, join both into Unity's one-source layout.
  2. Add a GLES3x platform to each Shader: new LZ4 blob, parameter blob and `m_PlayerSubPrograms` group
     with `kShaderGpuProgramGLES3`; write the modified serialized file next to the original.
  3. Check with the Android player (M3) that it picks GLES3 and draws (ANGLE → Metal through Husk's layer).
- Open questions: how the GLES3 parameter blob maps uniforms/texture units; whether the Android player
  accepts data built for `StandaloneWindows64` at all (M3 risk); keyword/variant selection.

### M4a: the compiled-shader formats of 2021.3, decoded (2026-10-29) [R]

Reference corpus, local only (scratchpad, never in the repo or CI): `unity default resources` of
Unity 2021.3.18f1's own players. The **Windows** player's copy carries every platform of the built-in
shaders (`platforms` 4 D3D11, 5 GLES2, 9 GLES3x, 14 Metal, 15 GLCore, 18 Vulkan), so the same shader
is there as D3D11 and as Unity's own GLES3 translation: a pair per variant to test M4b against; the
Android copy has 5, 9, 18. Reader: `tools/research/shader_blob.py` (UnityPy for the serialized part;
the record layouts after USCSandbox, GPL-3.0, github.com/nesrak1/USCSandbox).

- **Per platform** one LZ4 blob (`offsets`/`compressedLengths`/`decompressedLengths`, one segment
  each here): `int count`, then `count` x `(offset, length, segment)`, then the records.
- **Per pass and stage**, `m_PlayerSubPrograms` (4 groups, one filled here) lists every platform's
  subprograms one after another (type, keyword indices, `m_BlobIndex` into that platform's blob,
  requirements); `m_ParameterBlobIndices` runs alongside with the parameter record of each. A
  subprogram's platform follows from its GPU program type (DX11* 4, GLES3 9, ...).
- **Code record** (version 202012090): type, 4 stats, keywords (`int n`, strings), code (`int len`
  + bytes, 4-aligned), bind channels (`sourceMap`, `int n`, pairs). D3D11 code is a Unity header (6
  bytes, + 0x20 when its first byte is >= 2: 38 bytes here) then **DXBC with only ISGN/OSGN/SHDR**
  (no RDEF). **GLES3 code is one HLSLcc source for both stages** (`#ifdef VERTEX` ... `#ifdef
  FRAGMENT`, `#version 300 es`), on the vertex subprogram only; the fragment stage has no GLES3 entry.
- **Parameter record**: version, `int 1 + nCB`, a base (unnamed) cbuffer then the cbuffers, each
  `name, size, int n` x `(name, type, rows, columns, isMatrix, arraySize, offset)`, `int nStruct`; then
  `int n` typed bindings `name, kind` + kind 0 texture `(register, sampler, dim<<1|msaa)`, 1 cbuffer /
  2 buffer `(register, arraySize)`, 3 UAV `(register, original)`, 4 sampler `(bind, sampler)`.
  Textures shared by all variants may sit in the pass's `m_CommonParameters` instead (D3D11 pixel
  shaders here), names through `m_NameIndices`.
- **GLES3 differs from D3D11 in its tables**: `$Globals`, `UnityPerDraw` and `UnityPerFrame` are
  flattened into one `$Globals` of plain uniforms (offsets by declaration order: e.g.
  `unity_ObjectToWorld@0, unity_MatrixVP@64, _MainTex_ST@128, _Color@144`), while e.g.
  `UnityStereoGlobals` stays a uniform block (`UNITY_BINDING`); textures are listed per program with
  their unit. So a GLES3 table is derived from the translated source, not copied from D3D11's.

### M4b: translation with HLSLcc and a synthesized RDEF (2026-10-29)

- `scripts/fetch-hlslcc.sh`: HLSLcc (Unity-Technologies, MIT) at `3ea1fcd6`, into `build/hlslcc`, built
  unmodified (`third_party/hlslcc/PROVENANCE.md`); the host CMake builds it as a static library when
  it is there (CI's host tests do not fetch it).
- `engine/shader_xlat.{h,cpp}`: `BuildRdef` writes a D3D11 reflection chunk from Unity's tables
  (cbuffers with variables and type descriptors, bindings for cbuffers, textures and their samplers;
  half is float in a D3D11 cbuffer, precision comes from the bytecode's min-precision markers),
  `WithRdef` rebuilds the DXBC container with it, `Translate` runs HLSLcc on the vertex and the pixel
  program with a shared `GLSLCrossDependencyData` (matching varyings) and joins them in Unity's layout
  (`#ifdef VERTEX` ... `#ifdef FRAGMENT`), collecting HLSLcc's reflection callbacks (`OnConstantBuffer`,
  `OnConstant`, `OnTextureBinding`, `OnInputBinding`): the GLES3 parameter table's contents.
- Unity's flattening of `UnityPerDraw`/`UnityPerFrame` into `$Globals` in the built-in shaders happens
  in its HLSL headers (`CBUFFER_START` empty for legacy GLES3), before HLSLcc; from D3D11 bytecode the
  cbuffers stay uniform blocks, which is what URP's GLES3 shaders (SRP Batcher) use anyway.
- `tools/shader_xlat/main.cpp` (`ub-shader-xlat <case>`) and `tools/research/export_xlat_cases.py`: 51
  cases from the corpus (D3D11 VS + PS of each variant, Unity's tables, Unity's GLES3 source as the
  expected output), local only.
- **Result (run with the user's permission): all 51 cases translate**, and the output matches Unity's
  own GLES3 programs instruction for instruction in naming and structure (`hlslcc_mtx4x4...`,
  `in_POSITION0`, `vs_TEXCOORD0`, `UNITY_LOCATION(0) uniform sampler2D _MainTex`, `SV_Target0`, the
  `HLSLCC_ENABLE_UNIFORM_BUFFERS`/`UNITY_BINDING` wrappers). `GLOBAL_CONSTS_NEVER_IN_UBO` keeps
  `$Globals` plain uniforms as Unity does. What differs, by design: precision (Unity's `mediump` came
  from `fixed`/`half` in its HLSL; desktop DXBC has no min-precision, so highp), `UnityPerDraw`/
  `UnityPerFrame` stay uniform blocks (see above), and the register allocation of code compiled for
  D3D11 (equivalent). HLSLcc's `OnConstant` reports offset 0 for every member: the GLES3 table takes
  the offsets from the D3D11 tables (std140 and D3D11 packing agree for Unity's vec4-based layouts).
- Neither file carries type trees (`enableTypeTree` false, as in player builds): rewriting a Shader
  object (M4c) needs the 2021.3 layout of class 48 built in.

### M4c: GLES3x platform into the Shader objects (2026-10-29, done on host)

- **Prototype** `tools/research/add_gles3.py` (UnityPy writes through the 2021.3.18 type tree it carries,
  2,304 nodes for class 48): per pass and D3D11 keyword variant (VS and PS matched by keyword set) it
  translates with `ub-shader-xlat`, writes a GLES3 code record (type 4, stats 0, the D3D11 VS's
  `sourceMap`, no bind channels) and a parameter record (empty base, `$Globals` with the plain
  uniforms, one cbuffer per uniform block with a cbuffer binding at HLSLcc's binding point, textures
  with HLSLcc's unit; members and sizes from the D3D11 tables), packs them as a platform-9 blob (an
  LZ4 block of literals: valid for any LZ4 decoder), and appends the subprogram entries (type 4, the
  D3D11 VS's keywords and requirements, blob and parameter indices) to `progVertex`'s groups.
- **Check on the corpus**: Unity's own GLES3 platform removed from the Windows `unity default
  resources`, ours added: 51 programs in 6 shaders, none failed; the file reads back with UnityPy and
  its tables have Unity's layout.
- **C++ port** (what the device runs), host tool `ub-shader-convert <in> <out> [--replace]`:
  - `engine/unity_file.{h,cpp}`: serialized file format 22 without type trees; keeps the metadata it
    does not need as bytes, rebuilds with replaced objects (later objects move by the size change
    rounded to 8, gaps kept, same data offset, header file size updated).
  - `engine/unity_typetree.{h,cpp}` + `engine/typetree_shader_2021_3.inc` (generated by
    `tools/research/gen_typetree.py` from UnityPy's type database): generic type-tree reader/writer.
  - `engine/shader_gles3.{h,cpp}`: LZ4 block decoder, literal-only encoder, the transform of
    `add_gles3.py` with `ShaderXlat` in-process. A Shader is only rewritten if its bytes read and write
    back identically (guards against a different 2021.3 layout); files of other Unity versions are left.
- **Checks**: `ub-shader-convert --roundtrip` on both corpus files: 85 objects, 6 shaders, all
  byte-identical, and the rebuilt file is identical too. Converted with `--replace`: 51 programs in 6
  shaders, none failed, and UnityPy reads every object (Shader trees and decompressed blobs) of the
  result exactly as in the Python prototype's output.
- Next (M4d): HLSLcc and these sources into the iOS build, conversion of the game's files in
  `make_apk` (cached), test on the iPhone.

### M4d: conversion on the device (2026-10-29, built, waiting for the iPhone)

- `scripts/build-fexcore-ios.sh` fetches HLSLcc (`scripts/fetch-hlslcc.sh`, pinned) and builds it in
  FEX's project as `libhlslcc.a` (hook v2; a FEX checkout with the old hook must be deleted), the
  shader sources go into `libunitybridge_engine.a`; the app links every `.a` of the output.
- `engine/shader_import.{h,cpp}`: `ub_shader_import(src, dst, log)` maps the file, reads only the
  metadata first (no class 48 type: nothing to do), then `ConvertFile` without `--replace` (shaders
  with a GLES3 platform stay as they are) and writes the copy.
- `make_apk` (`app/Sources/unity_loader.c`, `convert_shaders`): every game file without extension or
  with `.assets` (not `Managed/`) goes through it; a converted copy lives in
  `Documents/Unity/shaders/<name>` and the APK entry points at it (the build-target rewrite then
  applies to the copy). A stamp `<name>.src` (converter version, source path, size, mtime, result)
  skips the work on later runs, also for files with nothing to convert. The log has a line per file
  converted: shaders, programs, failures (first reasons).
- Host check: `ub-shader-convert --import` on the Windows `unity default resources` with Unity's
  GLES3 removed: 6 shaders, 51 programs, none failed, same content as the reference; Unity's
  Android copy and the original Windows copy: nothing to convert; a non-Unity file: skipped.
- CI run 57 (`3a08365`) green: `libhlslcc.a` and the shader sources built for iOS and linked into the app.
- Next: on the iPhone: the first run converts (log lines `shaders:`), frames should
  show the game instead of pink.
- **iPhone, run 57** (2026-10-29): `globalgamemanagers` skipped (no shaders), then the app ended during
  `resources.assets` without a crash report. Most likely a stack overflow: the probe runs on a
  `Thread.detachNewThread` thread (512 KiB stack) and HLSLcc recurses over the control flow of
  programs much larger than Unity's built-in ones (the host checks ran on the 8 MiB main thread).
  Fix: `ub_shader_import` runs the conversion on a thread of its own with a 64 MiB stack, and logs a
  line per Shader object (`reading`) and per shader (`translating`) before the work, so a crash
  can be placed from the log.
- **iPhone, run 58**: the 64 MiB stack did not help: the log ends at `TextMeshPro/Sprite: translating`,
  a small shader (5,568 bytes), so not the stack. HLSLcc dereferences a binding it does not find in
  the RDEF (`GetShaderVarFromOffset` on a missing cbuffer, a missing sampler at `sample` with a
  separate sampler register, ...), and our tables only took the per-variant blob's cbuffers and
  textures plus the common textures. Host-thread faults left no report because only guest threads
  were registered with the Mach fault handler (StikDebug gets the rest).
- Fix (converter version 2):
  - `ReflectionOf` also takes separate samplers (binding kind 4, `m_CommonParameters.m_Samplers`) and
    the common constant buffers (`m_ConstantBuffers` with `m_ConstantBufferBindings`).
  - `ShaderXlat::CompleteReflection` reads the program's declarations (dcl_constantbuffer,
    dcl_sampler, dcl_resource) and adds stand-ins for what the tables lack: a cbuffer as one float4
    array `UnityBridge_cb<n>_data`, a sampler `UnityBridge_s<n>`. A texture the tables lack, UAVs,
    buffer resources and SM 5.1 fail that variant cleanly ("not translated: ...") instead of
    crashing. `ub-shader-xlat` runs it too.
  - The conversion thread registers with `MachFault`, so a fault there gets a report with symbols.
  - Host: the corpus result unchanged (0 stand-ins needed); a case with UnityPerDraw and the sampler
    removed from the tables translates with stand-ins; one with the texture removed fails cleanly.
- **iPhone, run 59**: now a fault report: `ToGLSL::TranslateVariableNameWithMask`, load from 0xc (a null
  `ShaderVarType`'s `Columns`): `GetShaderVarFromOffset` found no variable at an offset the program
  reads, in a cbuffer that is there. Reproduced on the host with the run-59 code and a case whose
  table lacks two variables the program reads (same function, same address 0xc).
- Fix (converter version 3): `CompleteReflection` also scans the instructions' operands (opcode and
  extended tokens, nested relative indices, immediates) for constant buffer reads `cb<n>[i].xyzw`
  and checks each component against HLSLcc's own lookup rule (`IsOffsetInType`, matrices as vec4
  arrays); a component without a variable gets a scalar `UnityBridge_cb<n>_<byte>`. The corpus
  needs none (output unchanged); the mutated case translates.
- **iPhone, run 60**: the conversion went through every file: `resources.assets` 4 programs,
  `sharedassets0.assets` 17, `unity_builtin_extra` 209, `globalgamemanagers.assets` 220 (2 of
  URP's UberPost not translated: "malformed code record"); then the engine started and swapped
  frames. Three findings:
  1. **Unity runs GLES2.** `Desired shader compiler platform 5 is not available in shader blob` (35
     times, in every run since the first frames): platform 5 is GLES20, although ANGLE gives an
     OpenGL ES 3.0 context. The Windows build's `BuildSettings.m_GraphicsAPIs` lists only desktop
     APIs; the Android player finds none of them, shows "Your device does not match the hardware
     requirements" (the dialog every run had) and falls back to GLES2, so our GLES3x programs are
     never asked for. Fix: the import also rewrites BuildSettings (class 141, type tree generated
     like class 48's: `engine/typetree_buildsettings_2021_3.inc`) to `m_GraphicsAPIs = [11]`
     (OpenGLES3) when it names no Android API. Checked by `tests/host/unity_assets_test.cpp`
     (synthetic object, round trip, layout identical to UnityPy's writer) since the game's file is
     not here.
  2. **Every program needed stand-ins**, also Unity's own cbuffers (UnityPerDraw, ...): the game's
     per-variant tables carry no cbuffer bindings, so every cbuffer got register 0. Fix: registers
     also from `m_CommonParameters.m_ConstantBufferBindings` (by name); a cbuffer bound nowhere is
     left to CompleteReflection's stand-in instead of register 0. Converter version 5.
  3. **Crash**: il2cpp asked GetProcAddress for `BCryptGenRandomW` first; our built-in bcrypt.dll
     handed out a stub for any name, and the unimplemented stub returned 0 (STATUS_SUCCESS) without
     random bytes: all-zero GUIDs, so .NET's case-sensitivity probe file
     `CASESENSITIVETEST00000000000040008000000000000000` from an earlier run already existed, the
     IOException went unhandled across the bridge and the process faulted. Fix: GetProcAddress /
     Baselib_DynamicLibrary_GetFunction on a built-in DLL return NULL for functions we do not
     implement, as Windows does, so il2cpp falls back to `BCryptGenRandom`.
- **iPhone, run 62**: `BuildSettings: graphics APIs [2] -> [OpenGLES3]`, and no more "platform 5"
  errors or the hardware-requirements dialog: the engine now takes the GLES3 path. BCrypt works
  (`no function BCryptGenRandomW`, then the real one). The game reached `mainMenu` again, then
  P/Invoked into ntdll and died on a managed NullReferenceException thrown across the bridge.
  - Likely cause: .NET's file enumeration calls `ntdll!RtlNtStatusToDosError` for any status other
    than success / no-more-files; we had none, and since run 62 GetFunction returns NULL for it (il2cpp
    turns the call through 0 into a NullReferenceException). Added `RtlNtStatusToDosError`, a trace of
    the first 24 `NtQueryDirectoryFile` calls (path, class, status, bytes) and a line per function
    Baselib resolves.
  - Stand-ins were still needed everywhere (`UnityPerDraw: 16 components without a variable` = one
    float4x4): the game lists each cbuffer in the variant's table by name only, the variables are in
    `m_CommonParameters.m_ConstantBuffers`, which were skipped when a same-named buffer existed. Now
    merged into it. Converter version 6. The corpus has no common cbuffers (checked), so this is
    for the device to show.
- **iPhone, run 63: first real frame [i].** `Frames/latest.bmp` shows Unity's splash screen ("Made with
  Unity", early in its fade-in, so dark): drawn with our translated GLES3 shaders, no longer pink.
  Every program now translates without stand-ins (shared cbuffer variables merged), 450 programs in
  5 files, 2 of URP's UberPost not translated ("malformed code record", to look at).
  `NtQueryDirectoryFile` works (the empty `Saves` folder: ".", "..", then no more files).
- Then the same managed NullReferenceException as in run 62 (same frames), unhandled across the
  bridge. On Windows il2cpp's catch blocks (`__CxxFrameHandler`, module+0x222ca0, on frames 5-15)
  would take it and Unity would log it and go on. Our dispatcher never found a handler in
  GameAssembly on the device: also `0x406d1388` (thread names, il2cpp's own `__try/__except`) was
  reported unhandled in every run. The host tests only exercise our own `__C_specific_handler`, not
  GameAssembly's statically linked MSVC handlers. Added a trace (`UB_SEH`) of the first 4 C++
  exceptions: every handler called with its disposition, and every RtlUnwindEx.
- **iPhone, run 64 (UB_SEH trace)**: GameAssembly's `__CxxFrameHandler` does find the catch: frame 5's
  handler calls `RtlUnwindEx(frame, +0xd59b9c, consolidate)` at once. But it then returns 1
  (ContinueSearch) with no resume pending, and the same repeats on frames 6..15: the resume was
  *applied* inside the language-handler callback instead of escaping to the RaiseException call
  (the guest then ran the managed code after the catch on the handler's callback and came back
  with a stray "1"). The resume root is `t_dispatchRootDepth` only while `t_dispatchActive`; the
  bridge's TakePendingResume/TakeResumeInto cleared that flag on every applied resume, so anything
  resumed while the catch funclet ran (RtlUnwindEx's consolidate callback) left the outer dispatch
  "inactive", and its resume rooted at the RtlUnwindEx call itself. Fix: the flag is only
  DispatchScope's (no more clearing on apply), and UnwindEx fixes its resume root on entry, before
  the consolidate callback runs guest code. The trace now also logs each resume request and the
  bridge's apply/escape decision.
- **iPhone, run 65**: no crash any more, but no catch either: the trace shows the resume requested
  with the right root (`root depth 1 (now 2)`), yet the handler came back with none pending and no
  apply/escape decision logged, and the engine stalled after 425 frames. Cause, also of run 64:
  `t_resumeByBridge` was `thread_local` and set only on the probe thread; the engine's threads
  (UnityMain calling il2cpp through the bridge) took the host-test path, where RtlUnwindEx moves
  the resume into CallContext fields the device bridge never reads, and clears it. Now a process
  flag. (Run 64's fix of the resume root stays: it is right, but it was not what lost the catch.)
- **iPhone, run 66: managed exceptions are caught now.** `UB_SEH` shows 24 resumes requested at
  root 1, escaped from depth 2 and applied at depth 1; Unity logs each exception with its managed
  stack trace and carries on (frames 421 at 5 s, 541 at 10 s). Two problems left:
  1. Every frame: `NullReferenceException at UnityEngine.Rendering.Universal.Internal.PostProcessPass.Render`
     (233 times). Likely the 2 UberPost variants that did not translate ("malformed code record"):
     a large shader's platform blob is split into several LZ4 segments (one offsets /
     compressedLengths / decompressedLengths entry each), and a record table entry
     `(offset, length, segment)` points into its segment; we decompressed segment 0 only (as
     UnityPy and USCSandbox do). Now all segments are decompressed and records read from theirs.
     Converter version 7.
  2. After ~20 s: a write fault in libunity at `0x323e04038`. Unity's allocator committed 2 MiB at
     `0x323e04000`, crossing the 64 MiB head of the window at `0x320000000`; the commit reached the
     kernel unextended and failed (ENOMEM), with no "grown" and no "no room" line, so `region_of`
     did not take it for the window's. Suspected: a stale foreign-mapping entry (one only partly
     unmapped keeps its entry) over address space a window took later. Now entries overlapping
     newly reserved space are dropped, each growth is logged, and a refused commit logs which
     region / foreign entry it was taken for.
- **iPhone, run 67: Fellworld's main menu [i] (2026-10-29).** The frame shows the game's title screen
  rendered correctly (logo, text, the Continue / New Game / Load Game / Settings / Quit buttons):
  the Windows game's IL2CPP code under FEXCore, Unity's Android engine, D3D11 shaders converted to
  GLES3 on the device, ANGLE over Metal. 60 s without a crash, 1941 frames (1939 presented), no
  window growth needed. All 222 programs of `globalgamemanagers.assets` translate now (blob
  segments), and the PostProcessPass null reference is gone with UberPost.
- Left in the log: `TextMeshPro/Distance Field` does not link ("Field numbers of uniform block
  'UnityPerCamera' differ between VERTEX and FRAGMENT shaders"): Unity's tables list each stage's
  used variables only, and HLSLcc declares a uniform block's members from the RDEF. A cbuffer both
  stages use now gets the union of both tables' variables, sorted by offset, in both stages (only
  when they differ; the corpus is unchanged). Converter version 8.
- **iPhone, run 68**: no link errors any more (TextMeshPro/Distance Field links), 60 s, 1866 frames.

### M5: the game on the screen, with touch (2026-10-29, built, waiting for the iPhone)

- The probe app only wrote frames to BMP files; the menu could be seen but not used. Now "Run Unity
  engine" opens a full-screen game view (`app/Sources/GameView.swift`): a UIView backed by a
  `CAMetalLayer`, turned to landscape (`requestGeometryUpdate`; Info.plist allows landscape), whose
  layer and size in pixels go to Husk (`tl_unity_config.metal_layer`, width, height) through
  `ub_unity_set_surface` before the engine starts; ANGLE presents into it (no BMP frames then).
- Touches go to the engine through `ub_unity_touch` → Husk's `tl_unity_touch` (pixels, y down, up to
  10 fingers, phase 0 down / 1 move / 2 up).
- One view (and layer) for the session, retained for good: a small × closes the game screen (the
  engine keeps running), "Show game" in the toolbar brings it back.
- **iPhone, run 69: the game is playable [i].** The game view shows the game in landscape, touches
  work: the user got from the main menu into character creation (the lab room, its text, the
  action buttons and the log panel). Some images are missing: the portrait panel, the bars under it
  and the map show as near-black shapes.
- Likely cause: textures in desktop formats. ANGLE over Metal on the iPhone offers ETC1/ETC2, ASTC and
  PVRTC, no S3TC/DXT nor BPTC/BC7 (the extension list in the log), and a Windows build compresses
  its textures as DXT1/DXT5/BC7 (Unity's own `unity default resources`: DXT1/DXT5 in the Windows
  copy where the Android copy has ETC_RGB4/ETC2_RGBA8). First step: a census of every file's
  Texture2D objects by format at import (`engine/unity_textures.{h,cpp}`, class 28's 2021.3 type tree
  generated like the others), logged as `shaders:   N textures: DXT5 .., BC7 ..`. Converter version 9
  (so every file is looked at again once). Next: decode the formats the census shows to RGBA32 (or
  re-encode) in the converted copies, including the data in `.resS` files.
- Also in the log: `MethodAccessException: ... ICollection<IEventSystemHandler>.Clear on
  List<TMPEffects.Modifiers.Rotation>` and "Could not load TMPEffectsSettings" (TMPEffects, a text
  effects package); to look at.
- **iPhone, run 70**: the user played: character creation, the lab, a fight ("Tragmaw has been
  incapacitated!"), 60 s+ at ~28 fps. A managed exception during the fight was caught (`UB_SEH`:
  resume at depth 2, Unity logged the MethodAccessException of TMPEffects and went on). The census
  did not show the game's files: they came from the import cache, and the census was only logged
  when a file was converted. Now each file's import summary (census included) is kept as the cache
  stamp's second line and logged on every start; converter version 10 rewrites the stamps once.
- The crash, ~2 min in, at "Loading area: Malith": three bridge calls into GameAssembly+0x16ade0
  failed in CallWin64 with stage Mapping / EFAULT, then libunity read through a null pointer
  (0x20). CallWin64 returns that for three different reasons (target not in guest code, guest stack
  too low, stack-argument slots not writable); each now logs which (`UB_FEX CallWin64(...)`), and
  the bridge's failure line names the GameAssembly offset, the thread, the HLE depth and whether the
  call nested on a running guest thread.
- **iPhone, run 71**: the census: Fellworld's textures are DXT5 (141 in sharedassets0, 6 in
  resources.assets), plus RGBA32/RGB24/Alpha8 (fine on GLES) and Unity's own DXT1/DXT5; no BC7.
  The crash on "Loading area: Malith" again: `stack arguments at 0x126c77fe0 not writable (nested,
  rsp 0x126c78078)` on UnityMain at HLE depth 1, with no exception dispatched before: most likely
  the 8 MiB guest stack of UnityMain's bridge thread ran out (a scene load nests engine -> managed
  -> engine calls on it). Bridge threads now get 64 MiB (pages are only used when touched); the
  failure line also names the bridge stack's range, to tell an overflow from a wrong rsp.
- **Textures decoded at import**: DXT1 (BC1) and DXT5 (BC3) Texture2D objects become RGBA32, every
  mip level (`UnityTextures::DecodeBlocks`, `ToRgba32`). Pixels kept in the object are replaced
  there; streamed ones (`m_StreamData` into a `.resS`) are read from the game's resource file and
  written, 16-byte aligned, to a new `<file>.ub.resS` next to the converted copy, which `make_apk`
  adds beside it; the objects point there (offset, size, path). The original files are not changed.
  Host checks: a DXT1 and a DXT5 block decode to the expected texels; Unity's Windows
  `unity default resources` converted: its two DXT textures (the splash cube, 2048x1024 with 12
  mips, and a 32x32 DXT1) match UnityPy's own decoding within 1 per channel. Converter version 11.
- **iPhone, run 72: M5 reached [i] (2026-10-29).** All images show (147 DXT5 textures decoded to
  RGBA32, 2 streamed `.ub.resS` files in the APK); the user played through several areas (Lab,
  Malith, TheSpire, RisingSun, back and forth) without a crash, and saving works. The 64 MiB bridge
  stack carried the area loads that ended run 70 and 71. Left in the log: TMPEffects'
  MethodAccessException (caught, logged by Unity, harmless so far) and its missing settings asset.

## M6: Unity 6 (2026-10-29, in progress)

Target: "Milf Idle Life" v0.10 (the user's pick), **Unity 6000.3.15f1**, IL2CPP x64, Direct3D 12/11.
Of the other games the user offered, five were Mono builds (`Managed/Assembly-CSharp.dll`, no
GameAssembly.dll; out of reach of this approach) and one also 32-bit. Game files stay in the
scratchpad; none in the repository.

### M6a: what changes [R]

- **il2cpp metadata v39** (2021.3: v29). We never parse the metadata ourselves (InternalCall
  signatures come through il2cpp's own API), so the version itself does not matter.
- **il2cpp API**: libunity 6000.3 asks for 234 `il2cpp_*` functions; GameAssembly exports all of them.
  Every one we use exists. Three new ones take callbacks (`il2cpp_debug_foreach_method`,
  `il2cpp_thread_walk_frame_stack`, `il2cpp_current_thread_walk_frame_stack`): added to the bridge's
  host-callback list (answered with 0 and a log line instead of a host pointer run as guest code).
- **Win32 imports**: 246, of which 68 were missing; now all of kernel32 (153), advapi32 (ETW
  `Event*` as no-ops, `GetUserNameW`, time zone enumerations), baselib (12) are implemented; ws2_32
  and WinRT stay stubs. New: `SleepConditionVariableCS`, `InitializeConditionVariable`, `Local*`,
  `Get/SetThreadDescription`, `CopyFile2`, `GetTimeZoneInformationForYear`, `GetComputerNameW`,
  `RtlUnwind` (RtlUnwindEx's handler), Baselib timer and futex.
- **Data exports**: baselib.dll exports two variables (`Baselib_Timer_TickToNanosecondsConversionFactor`,
  a double, and `Detail_Baselib_Cpu_FeatureData_CpuIdArray`). Imports used to bind to code stubs
  only; `RegisterDataExport` / `DataExport` now bind such an import (and GetProcAddress) to the
  variable. The CPUID table is left empty (no SSE4/AVX bits): il2cpp keeps to baseline paths.
- **Files**: serialized format 22 as before. Type trees for 6000.3 from UnityPy's database
  (`engine/typetree_{shader,texture2d,buildsettings}_6000_3.inc`), chosen per file version by
  `TypeTree::TreesFor`. Shader: `m_SerializedKeywordStateMask` per program is new, editor fields
  gone; the parts we change are the same. All 48 of the game's shaders round-trip byte-exactly.
- **Conversion on the host** (the game's files): globalgamemanagers `[18, 2] -> [OpenGLES3]`;
  globalgamemanagers.assets 39 shaders, 1185 GLES3 programs (2 URP debug shaders with UAVs not
  translated); resources.assets 4; sharedassets0 26. Textures are mostly RGBA32 already (the 475 MB
  .resS); 1 DXT1, 1 DXT5, 4 BC7.
- **BC7 decoder** (`Bc7Block`, all 8 modes, partition and anchor tables): 100,000 random blocks
  match texture2ddecoder (UnityPy's) bit for bit, and the game's four BC7 textures (up to
  3872x3492, streamed into `.ub.resS`) decode identical to UnityPy's images. A vector per mode is in
  the host test.
- **Unity's Android player 6000.3.15f1**: from Unity's own download (the macOS Android Support
  package; the Windows NSIS installer did not open with 7-Zip): `libunity.so`, `libmain.so`,
  `unity default resources`; `classes.dex` made from the package's `classes.jar` with Google's D8
  (r8 8.5.35, `--min-api 23`, DEX 035). Handed to the user privately, not in the repository.

### M6b: first device run (2026-11-15, Probe IPA run 74)

The run 73 IPA had expired, so run 74 rebuilt the same commit. On the iPhone:

- **Conversion OK**: graphics APIs `[18, 2] -> [OpenGLES3]`. In total 95 shaders and 1414 GLES3 programs
  (7 Physics2D/URP debug shaders with UAVs not translated). 1 DXT1, 1 DXT5 and 4 BC7 textures decoded
  to RGBA32. The APK is 808 MB.
- libunity 6000.3 loads (484 constructors), NativeLoader.load works, UnityMain starts, and the
  "Dynamic Heap" allocator comes up. Then the log stops with no fault report, right after a thread
  stack is mapped.
- **Cause found**: `unity: native UnityPlayer.initJni(Context;I)V was not registered`, so initJni was
  never called. libunity 6000.3 registers it as `initJni(Context, int, String)V` on
  `UnityPlayerForActivityOrService` (found in its JNINativeMethod table). `UnityPlayer.initialize` in
  `classes.jar` calls it as `initJni(context, 0 /* ActivityOrService */, "")`. Without that call the
  engine has no player class: `GetMethodID(NULL class, executeMainThreadJobs()V)`, and the same for
  `initializeGoogleAr` and `shouldSetGameState`.
- **Fix** (`unity6_init_jni` in `app/Sources/unity_loader.c`, Husk left unmodified): when the 3-argument
  initJni is registered, it is called on a new `UnityPlayerForActivityOrService` object (declared as a
  subclass of UnityPlayer) before `tl_unity_run`. `nativeInitWebRequest` no longer exists in Unity 6.
  Its "not registered" line is harmless.
- **Run 75**: the call did not happen. Husk's RegisterNatives files each native under the class that
  declares it (ART's rule), and `initJni` is declared `private final native` on **UnityPlayer**. The
  lifecycle natives (nativeRender, ...) are declared on the host class. The 3-argument initJni is now
  looked up on UnityPlayer, the host class and UnityPlayerForGameActivity. If none of them has it, the
  log lists what each class has registered.
- **Caches**: the shader stamps and the APK's `.inputs` stamp held absolute paths. Those include the data
  container's UUID, which changed between installs, so every run converted again and rewrote the 808 MB
  APK. Both now compare the path from `/Documents/` on.
- **Run 76**: `Unity 6: initJni(Context, 0, "") (registered on com/unity3d/player/UnityPlayer) done`,
  and the engine logs `Context Type: ActivityOrService`. The NULL-class GetMethodID calls are gone.
  `executeMainThreadJobs` and `shouldSetGameState` now reach Husk as unimplemented Java methods that
  return 0. That is right for both: the job queue is empty and there is no game-state manager. The log
  still ends at the same place, right after a guest thread's stack is mapped (`mmap ... 0x20122`). In
  Fellworld the next step there is reading the APK through ZipFile. The engine thread's "after 1 s"
  status line is missing too, so the process either froze completely or ended within about a second.
  There is no `bionic: exit` or `abort` line.
- **Hang watch** (`unity_loader.c`, `MachFault::DumpThreads`): probe.log is stderr, so its size shows
  whether anything is still writing. After 10 s of silence, every thread's name, run state, pc, lr and
  frame chain are written, symbolized through dladdr and Husk's loader (`UB_HANG`), at most 3 times. An
  atexit handler does the same for a host `exit()` (`UB_EXIT`). If neither appears, the whole process
  is stopped (for example on a trap under the debugger) or it was killed.

- **Run 77** (four starts and one il2cpp probe run):
  - The engine run ends at the same place every time, 20 s apart (conversion and APK write included).
    There was no hang dump and no exit dump, so the process ended within a few seconds and without exit().
  - Most likely cause: Husk starts UnityMain with the host's `pthread_create`. It is therefore not one of
    the threads `ub_pthread_create` registers with MachFault, and under StikDebug a fault there ends the
    app with no trace. Fix: HLE `executeMainThreadJobs` and `shouldSetGameState` (Unity 6 calls both on
    UnityMain as it starts) register the calling thread on its first call. Both still do what Husk did
    before, which was nothing.
  - Cache: `Resources/unity default resources` and Unity's Android `unity default resources` shared a
    stamp under `shaders/` and overwrote each other, so one file was converted again on every start and
    the 808 MB APK was rewritten. Files in subfolders now get a folder of their own
    (`shaders/Resources/`). The base name stays, because converted files name their `<base>.ub.resS`.
  - **il2cpp probe with Unity 6's GameAssembly**: BRIDGE, ICALL and INTERCEPT checks all pass, and
    `il2cpp_init` succeeds (metadata v39). Only two WinRT imports are unimplemented
    (RoSetErrorReportingFlags, WindowsCreateStringReference). M6b, the il2cpp side, works.
- **Run 78**: UnityMain is registered (`thread 'UnityMain' registered for fault reports (first call:
  executeMainThreadJobs)`), and the silent end now has a report: `EXC_BAD_ACCESS` at 0 in
  `_platform_strlen`, called from libunity +0xabf27c. That is UnityMain's start-up after
  `prctl(PR_SET_NAME, "UnityMain")`: `strlen(GetStringUTFChars(context.getPackageCodePath()))`, and the
  call returned null. initJni keeps the context (a global ref of its argument), gets the player's
  ClassLoader and loads classes with `Class.forName(String, boolean, ClassLoader)`. Husk answers only
  `forName(String)`, so this one returned 0 ("UNIMPLEMENTED"). Without the class there is no method and
  the call yields null.
  - Fix: an HLE for the 3-argument `Class.forName` with Husk's own rule (framework or APK class:
    found; otherwise ClassNotFoundException), with one log line per class.
  - JNI lookup trace (`tl_jni_set_trace(1)`) for the first 10 s of the start, so the next missing
    piece shows by name.
  - Cache: the two Resources/ files were converted once more (expected, since their stamps moved to
    `shaders/Resources/`), and the APK was rewritten for that reason. From the next start on, both should
    come from the cache.
- **Run 79**: big step. With `Class.forName(String, boolean, ClassLoader)` answered, the engine got
  through its JNI set-up (display, configuration, orientation), printed `Company Name: Bosom` and
  `Product Name: Milf Idle Life`, created its EGL context on ANGLE (ES 3.1 and 3.2 refused, 3.0 taken:
  `GL_VERSION = OpenGL ES 3.0 (ANGLE ...)`, Apple A16) and resolved the GL functions. Then:
  `loadLibrary("libswappywrapper")` (Java, unanswered, returns false). The dlopen fails as expected, and
  the engine faults at libunity +0xabb708: `ldrb w8, [x0, #0xe8]` with x0 = 0. That function belongs to
  the object that posts work to the Android UI thread (mutex, condition, pipe), and the null is the UI
  thread's ALooper, which the engine never got ("Couldn't retrieve native ALooper for UI thread" at
  JNI_OnLoad).
  - Fix: the engine-run thread stands in for the UI thread. It calls Husk's `ALooper_prepare` before
    libunity's JNI_OnLoad and polls the looper (`ALooper_pollOnce`, which runs the posted callbacks)
    instead of sleeping. For Unity 6 it keeps doing that after the 60 s status loop.
- **Run 80: the engine runs**. No crash for 1-2 minutes. The UI-thread looper works:
  `ALooper 0x... on this thread`, and the engine got past the former fault. Unity's start-up banner:
  `Built from '6000.3/staging' branch, Version '6000.3.15f1'`, `Device Model 'Google Pixel 8'`,
  `ApplicationInfo ... Target API Level '36'`. il2cpp started inside the engine: 1862 InternalCalls
  registered, 10 callbacks wrapped, 236 il2cpp dlsym. Only three WinRT imports are unimplemented
  (RoSetErrorReportingFlags, WindowsCreateStringReference, RoGetActivationFactory). 23-27 threads.
  **2 frames, 0 presented, a black screen.**
  - Hang dumps (3 of them, 10 s and 60 s apart): every worker waits in its futex, as expected for an
    idle engine. **UnityMain is RUNNING at one fixed pc** (0x127a17aac) inside FEX's 16 MiB code buffer
    (translated GameAssembly code), with lr in FEX's dispatcher. In one dump it sits in
    `MachFault::Trampoline`, and the Mach service thread is busy with `thread_set_state`. That is a
    fault loop: an access faults, the handler finds the site in its "already fixed" table and re-runs
    it, and it faults again, without end.
  - Fix (diagnosis): a slot counts faults in a row at the same host pc whose resume re-runs the same
    instruction. At 16 in a row it writes the full fault report (type and code, fault address, guest RIP
    and module offset, guest registers, code words) instead of resuming. An access FEX steps past resets
    the count.
- **Run 81**: the loop guard fired: `the same pc 0x13e0f7f1c faulted 17 times in a row`. The report: a read
  at 0x52, guest rip GameAssembly +0x313020 = `il2cpp_method_get_param_count` (a jmp to
  `movzx eax, byte [rcx+0x52]; ret`) with rcx = 0. So libunity called it with a NULL MethodInfo. It had
  logged `Unable to find method InvokeIsStopAudioOutputOnMuteEnabled / InvokeOnMuteStateChanged in
  [UnityEngine.AudioModule.dll]UnityEngine.AudioSettings/Mobile`: Android's engine expects mobile-only
  managed methods that the game's Windows assemblies do not have, and goes on with the NULL. (FEX's
  alignment fixup "handled" the null read, which is why it looped instead of ending.)
  - Fix: the bridge returns 0 without entering the guest when the first argument is NULL for
    `il2cpp_method_*`, `il2cpp_class_*`, `il2cpp_field_*`, `il2cpp_property_*` and
    `il2cpp_runtime_invoke(_convert_args)`. The first 32 such calls are logged. Covered by
    il2cpp-bridge-test.
- **Run 82**: the guard caught both NULL calls (`il2cpp_method_get_param_count(NULL)`,
  `il2cpp_runtime_invoke(NULL)`). Next fault: libunity +0xa31930, `ldrb w8, [x0, #0x10]` with x0 = 0.
  That is Unity's typed invocation helper (Invoke<bool>): it calls runtime_invoke, and unless the
  exception slot is set it unboxes the result object at +0x10. A NULL result with no exception
  faults.
  - Fix: a NULL `il2cpp_runtime_invoke` / `_convert_args` also stores an exception in the caller's slot:
    il2cpp's own `ArgumentNullException("method")`, made by the guest export
    `il2cpp_get_exception_argument_null`. The engine then takes its error path. Covered by
    il2cpp-bridge-test.
- **Run 83: Milf Idle Life renders on the iPhone.** First start: 67 frames after 5 s, 211 after 10 s,
  526 when the hang watch looked, all presented through ANGLE/Metal. The user saw the game's picture and
  the game loading, in portrait, because the rotation request was refused ("Supported: portrait"). Unity 6
  is the second engine version running under UnityBridge.
  - Start 2 (phone held landscape, game view 2556x1179) and start 3 (portrait): the URP pipeline
    constructor threw `NullReferenceException` in `Stack<T>.Push` (RenderGraphCompilationCache..ctor,
    RenderGraph.cs:649). Every later frame then threw `Blitter is already initialized` (1332 times), so
    nothing was drawn. Start 1 did not hit this: its managed exception at the same moment was an
    `IndexOutOfRangeException` elsewhere, and rendering came up. Nondeterministic. Open: a race (memory
    ordering, class init) is the leading suspect.
  - Start 2 ended with the loop guard: a write (`stlur`, code 2 = protection) to 0x12b366000, a
    page-aligned buffer being zeroed, in no traced mmap. Fault reports now print the VM region that holds
    the fault address (range, protections, tag).
  - **Rotation fixed**: an app delegate supplies the allowed orientations
    (`application(_:supportedInterfaceOrientationsFor:)`). The game screen allows only landscape and tells
    the view controllers on screen to ask again before requesting the rotation. Closing the game allows
    all orientations but upside down again.
  - **StreamingAssets → APK `assets/`**: Addressables asked for
    `jar:file://.../base.apk!/assets/aa/settings.json` and got 404, then "No Locale could be selected".
    On Android `Application.streamingAssetsPath` is the APK's `assets/`, so `<Game>_Data/StreamingAssets`
    now goes there (and no longer under assets/bin/Data). The bundles (`aa/StandaloneWindows64/*.bundle`,
    localization tables, ...) are Windows builds: text loads, but D3D shaders or BC textures inside
    bundles are not converted yet (UnityFS bundles are a next step).
  - Seen, not acted on: `Curl error 60: Cert verify failed` (UnityTLS has no host interface:
    `il2cpp_unity_install_unitytls_interface` is blocked); `libswappywrapper` missing (frame pacing,
    harmless).
- **Run 84** (one start, landscape: game view 2556x1179): still black. The same chain as starts 2-3
  of run 83: `NullReferenceException` in `Stack<T>.Push` from `RenderGraphCompilationCache..ctor`, then
  `Blitter is already initialized` every frame. Rotation was still refused ("Supported: portrait")
  despite the app delegate. The game view was landscape anyway, because the phone was held that way.
  - Addressables now finds `assets/aa/settings.json` and the catalog. The bundles are loaded from the
    APK (the `aa\StandaloneWindows64\...` paths with backslashes resolve), but refused: "can't be loaded
    because it was not built with the right version or build target". So the locales are missing
    ("No Locales were available").
  - **The NRE**: `Stack<T>._array` null right after `new Stack<T>()`, whose constructor stores
    `Array.Empty<T>()`, which is never null. A value read before its store is visible is a memory-order
    problem between cores. FEX ran with its defaults: TSO for scalar accesses, but
    **`VectorTSOEnabled` and `MemcpySetTSOEnabled` off**. MSVC zeroes and copies objects with SSE moves
    and `rep stos/movs`, so another core can see a published object whose fields are still stale. Start
    1 of run 83 worked, which fits a race.
  - Fix: FEX config sets `VECTORTSOENABLED` and `MEMCPYSETTSOENABLED` (environment
    `BACHATA_FEX_WEAK_VECTOR_TSO` turns them off, for comparison). This costs some speed.
  - **Bundles retargeted** (`engine/unity_bundle.{h,cpp}`, called from the import): UnityFS formats 6-8,
    blocks info at the end or after the header, none/LZ4/LZ4HC (LZMA refused). Every serialized file's
    build target 2/5/19/24 becomes 13, written back uncompressed. All 18 of the game's bundles
    (localization tables and locales, monoscripts, unifiedraytracing): UnityPy reads the output with the
    same objects, byte for byte, and target Android. A synthetic bundle in unity-assets-test covers it
    (the test found that Stats were not reset per call). Import version 12, so all files are converted
    again once.
- **Run 85** (one full start, then a second one): the bundles now load as far as their checksum:
  `CRC Mismatch. Provided 618df254, calculated fd44dc93`. The NullReferenceException in
  `Stack<T>.Push` came back even with vector and REP TSO, so memory order was not its cause. Later
  another NRE fired while an exception's stack trace was being built ("Couldn't extract exception
  string"), and libunity faulted in strlen(NULL) on the missing message.
  - **The cause: the GC never scanned GameAssembly's globals.** `VirtualQuery` answered MEM_FREE for every
    address outside VirtualAlloc reservations, the loaded image included. il2cpp's Boehm GC registers
    its roots on Windows with `GC_register_root_section`: it walks the module that holds the GC with
    VirtualQuery and adds every committed writable run. With MEM_FREE it found nothing, so `.data` and
    `.bss` (il2cpp's globals, static fields, metadata caches) were not roots. Objects only they referred
    to were collected and their memory reused. That fits fields read back null right after being set,
    and a different exception from run to run.
  - Fix: `Win32::Module` carries the image's size and sections, filled where GameAssembly (and the test
    DLL) is registered. VirtualQuery reports image pages as Windows does: MEM_IMAGE, MEM_COMMIT,
    AllocationBase the image, AllocationProtect PAGE_EXECUTE_WRITECOPY, the region one section (4 KiB
    granularity), the protection from the section flags. Unknown memory stays one free page (stack
    bounds derived from it must not change). New test-DLL export `ub_test_vquery` (a real MinGW PE)
    checks `.data`, `.bss`, `.text` and the page below the image in win32-host-test.
  - **Bundle CRC kept**: the catalog's value is the CRC-32 of the uncompressed blocks (checked:
    618df254 is exactly that of the original locales bundle). After retargeting, four forged bytes after
    the last file (in no directory entry, appended to the last block) restore it. On the game's bundles
    the original CRCs come out again and UnityPy reads the same objects. `BlocksCrc` plus a check in
    unity-assets-test. Import version 13.
  - Vector/REP TSO stays on for now (correct, somewhat slower start).
- **Run 86** (two starts): the bundles load now, with no CRC or locale errors, so localization comes
  up. Rendering is still black. The NullReferenceException in `Stack<T>.Push` (RenderGraph) comes in
  both starts at the same moment, right after our injected `ArgumentNullException` for the missing
  AudioSettings.Mobile method. So it is **deterministic**: neither the GC roots nor memory order caused
  it. Both starts then crashed: one with `sp=0` in host code (a broken resume or context), one in a
  fault loop reading `[x20]` with x20 = 0x135 at GameAssembly +0x4a60a6 while an exception was in
  flight (r10 = 0xe06d7363).
  - Next diagnosis: the SEH trace (now the first 8 C++ exceptions) prints each exception's frame
    chain as module offsets (`UB_SEH  frames: +... +...`, unwound with the module's .pdata). That gives
    the il2cpp method and the null check that throws, to disassemble in GameAssembly.
- **Crash 2 of run 86, analysed**: +0x4a60a6 is a catch continuation (code right after a C++ catch).
  Just before it, `test byte [rax+0x135], 1` with rax = [[r14+0x38]+0x18] read at 0x135, so r14 (a
  nonvolatile register) was wrong after the catch. Is the resume's nonvolatile state wrong?
  - New test-DLL check (`SehNonvolatiles`, in `ub_test_vquery`): a frame sets rbx, rdi, r12-r15,
    xmm6, xmm15. A deeper frame saves (unwind codes), overwrites and raises, and the `__except` reads
    them back. On the host, through the unwinder and the guest `__C_specific_handler`: **all
    correct** (rsi is left out, because the compiler keeps its own value in it). A first version was
    invalid: clang dropped the `__except` because asm cannot throw, which the test now avoids.
  - The device resume path differs: FEX's HLE return with `frame.gpr`. The Windows DLL test on the
    iPhone ("Run Windows DLL test") now runs the same check, so it shows whether FEX keeps nonvolatile
    registers that the bridge changed on a resume.
- **CI**: run 88 (the commit with the device register test) got no `macos-26` runner. It was queued for
  15 minutes twice, then cancelled, with no runner assigned, no GitHub incident, and a public repository
  (no minute limit). The workflow now runs on `macos-latest` (a manual dispatch can name another label)
  and picks the newest Xcode 26 on the image itself instead of a fixed `Xcode_26.6.app`. The ANGLE
  and ccache caches are keyed independently of the image.
- **Run 89 (frame chain): found it.** The NRE is thrown at GameAssembly +0x7f6a25. That is
  `Stack<T>.Push` (reference T): `_array` at `this+0x10` is null. It is called from
  `RenderGraphCompilationCache..ctor` (+0x199bd23), on the second pool's first Push. Both Stacks were
  just built by the same shared constructor (+0x6ed530), which stores `EmptyArray<T>.Value` from
  the class's static fields. The object had been zeroed under the constructor's feet.
  **The cause is the GC again, this time the stacks**: BDWGC's Windows `GC_get_stack_base` takes a
  thread's stack top from `VirtualQuery(sp)` (BaseAddress + RegionSize, if committed and writable).
  Our VirtualQuery answered MEM_FREE/PAGE_NOACCESS for everything not VirtualAlloc'd, every stack
  included, so the GC took each stack as 0 bytes and never scanned one. Objects only a stack held (a
  new RenderGraphCompilationCache and its pools) were collected at the first collection and reused
  zeroed. That happens at the same allocation count every run, so it is deterministic. Run 83's one
  good start just collected at a different moment.
  - Fix: VirtualQuery asks the host for memory it did not VirtualAlloc (`vm_region_64` on iOS,
    `/proc/self/maps` on Linux). A mapped region is MEM_COMMIT (or MEM_RESERVE if PROT_NONE) with its
    real start and end and its protections as Windows flags. Unmapped is MEM_FREE up to the next
    mapping. The test DLL checks a stack local: committed, PAGE_READWRITE, the region reaching past
    the frame. It also runs in the device's Windows DLL test.
- **Run 90**: the GC now scans, and that showed the change was too broad. Right after the first guest
  thread started (GameAssembly +0x3023c0), a GC loop read 0x14d6cc210, in a 16 KiB host region with
  `prot 0 max 7`. VirtualQuery had answered MEM_COMMIT/MEM_PRIVATE for **all** host memory, so the GC
  took the host's own regions (iOS, FEX, Husk) as roots (`GC_register_dynamic_libraries`), and one of
  them was inaccessible by the time it was scanned.
  - Fix: only noted guest stacks are reported committed. `NoteGuestStack` now also keeps a
    process-wide list (a new stack over an old one's memory replaces it). VirtualQuery answers
    `[limit, base)` as MEM_COMMIT/PAGE_READWRITE for a page inside one, while the host still maps it
    writable. Everything else outside reservations and images is one free page again. The device's
    Windows DLL test and the host test note their stacks as well.
- **Run 91**: the same crash as run 90, so host regions were not the cause. The fault is at stack top +
  0x210, in the 16 KiB guard region just above a guest stack, as soon as the GC scans. Boehm's
  `GC_get_stack_base` computes the top as `trunc_sp + RegionSize`, with sp truncated to **4 KiB**
  (our GetSystemInfo page size). VirtualQuery gave BaseAddress and RegionSize from the host's
  **16 KiB** page, so the sum overshot the stack by up to 12 KiB.
  - Fix: VirtualQuery works in 4 KiB pages throughout (BaseAddress, RegionSize, the free page). The
    test DLL now also checks that a stack address's BaseAddress is its own 4 KiB page. The host has 4
    KiB pages, so only the device's Windows DLL test can catch a regression there.
- **Run 92: the game is playable.** The start screen, the menu, then the game. The user played for a
  while; 1700+ frames at about 28 fps, and the GC scans stacks without faults now. Two problems:
  - **Black screen after the menu** = the intro video, which the user could skip. Three things are
    missing: Android's `Hidden/VideoDecodeAndroid` shader (not in the game's Windows
    `unity_builtin_extra`), the `trailer.mp4` path, which the game builds with a backslash
    (`...apk!/assets\trailer.mp4`, "Vídeo não encontrado"), and MediaCodec decoding. **Deferred** (a
    separate piece of work: video on Android under Husk).
  - **The crash**: a store loop (zeroing) at 0x14b995000, `prot 0`, while the GC grew its heap. Our
    `VirtualAlloc(MEM_COMMIT)` into a reservation rounded the start down to the 16 KiB host page but took
    the length from the original address, so with a start aligned to 4 KiB but not to 16 KiB, the end
    of the range stayed PROT_NONE. `VirtualFree(MEM_DECOMMIT)` also replaced whole 16 KiB host pages
    for a 4 KiB-granular range, which could wipe live neighbours.
  - Fix: commit makes every host page the range touches accessible and returns the 4 KiB page.
    Decommit releases only host pages wholly inside the range and leaves partial ones committed.
- **Run 93** (the commit fix): the game ran well for about 2.5 minutes (4200+ frames), then
  `Could not allocate memory: System out of memory!` (a 10 MB FMOD sample), although iOS still offered
  2.7 GB. The commit before it, `mprotect(0x3d3e5c000, 0xa1c000)`, failed with ENOMEM: it reached past
  the first 64 MiB of a 256 MiB region window, the part reserved up front.
  - **The cause, older than M6**: Husk keeps at most 8 interposed names (`MAX_INTERPOSE 8` in
    husk-tl-ld.c) and drops the rest silently. The loader asked for 10, so the last two, **mprotect and
    madvise, were never in effect**. A region never grew past its head ("0 grown" in every status line),
    and MADV_DONTNEED inside regions never zeroed.
  - Fix: the libraries' actual imports (llvm-nm): libunity 6000.3 and 2021.3 import dlopen, dlsym, mmap,
    munmap, mprotect, madvise, pthread_create; 2021.3 also sched_getaffinity; libmain imports dlopen and
    dlsym. None imports mmap64 or android_dlopen_ext, so those two are dropped. That leaves exactly 8,
    and the loader logs a warning if it ever asks for more than Husk keeps.

- **Run 96: Milf Idle Life is stable.** Played for about 12 minutes (20,400+ frames) without a crash;
  footprint steady near 1.35 GB with 2.7 GB more available. The whole-window reservation holds.
  **M6 reached [i]** (the intro video aside: deferred, see M8).

## M8: Snapshot! (Unity 2022.3.62f3) (2026-11-18, in progress)

The user's next game. **il2cpp, not Mono** (GameAssembly.dll 25 MB, global-metadata.dat), Unity
**2022.3.62f3**, 2.0 GB unpacked. Game files stay in the scratchpad (Milf Idle Life's were deleted now
that its host checks are done).

- **Android player 2022.3.62f3**: from Unity's own download (the macOS Android Support package, release
  API: changeset 96770f904ca7). `libunity.so`, `libmain.so`, `unity default resources`, and `classes.dex`
  made from `classes.jar` with D8 (`--min-api 23`). Handed to the user privately, not in the repository.
- **Type trees 2022.3** (`engine/typetree_{shader,texture2d,buildsettings}_2022_3.inc`, `TreesFor("2022.3.")`):
  every Shader in the game round-trips byte for byte (12 + 13 + 58 + 29 + 42 in unity_builtin_extra).
- **Rebuild fix**: 2022.3's globalgamemanagers has zero-size objects at the same offset as the next
  one. `std::sort` placed one after its neighbour and moved its start. A stable sort now puts empty
  objects first, and the file is identical again.
- **Import on the host**: graphics APIs `-> OpenGLES3`; more than 11,000 GLES3 programs. Open points:
  - about 4,500 variants fail with "struct parameters in cbuffer UnityInstancing_PerDraw0", the
    **GPU-instancing** variants of Standard and terrain shaders (the RDEF builder has no struct types);
  - **crunched** textures (DXT1Crunched/DXT5Crunched, 73 in the data files, 97 in bundles) are not
    decoded;
  - **bundles**: 113 (312 MiB): 930 Texture2D (661 DXT1, 153 DXT5, 97 DXT1Crunched, 16 BC7), 833 Sprites,
    **93 VideoClips** (mp4 overlays, 1664x896, part of the game). Only retargeting happens there so far.
- **Size**: decoding every BC texture to RGBA32 multiplies it by 4 to 8, several GB for this game. The
  app now logs at start whether the GPU samples BC textures (`MTLDevice.supportsBCTextureCompression`).
  If it does, the converter can keep BC instead of decoding it.
- **Run 94** (Milf Idle Life with mprotect/madvise really interposed): worse. Out of memory right at
  start: `region at 0x420000000: no room to commit up to +64 MiB (something else is mapped there)` for a
  64 MiB allocation ("Manager"). With growth active, the windows grow on demand behind their 64 MiB
  head, and another mapping had already taken that space.
  - Fix: windows are reserved **whole** up front (256 MiB, no access, `UB_REGION_HEAD` unlimited). The head
    dates from when the app's address space was a few GB (M3f). The logs now show about 63 GB with 50+ GB
    free, and a reservation costs no memory. If a full window does not fit, Husk's own mmap reserves the
    whole request, as before.
- **ETC2 instead of RGBA32** (`engine/unity_textures.cpp`, etcpak fetched by `scripts/fetch-etcpak.sh`,
  BSD-3-Clause, `third_party/etcpak/PROVENANCE.md`): DXT1 -> ETC2_RGB (45), DXT5 -> ETC2_RGBA8 (47),
  each mip decoded to RGBA and re-encoded (padded to whole 4x4 blocks). BC7 stays RGBA32.
  `TextureIO::targetRgba32Only` keeps the old path. On Snapshot!'s resources.assets, decoded
  independently with UnityPy against the DXT originals: median 39.2 dB PSNR, worst 32.8 dB (33 textures),
  so the channel order is right. A synthetic DXT1/DXT5 texture (two mips) in unity-assets-test checks
  formats and sizes. Import version 14: everything is converted once more, Milf Idle Life included.
- **Textures in bundles (M8c)**: `UnityBundle::Transform` packs a bundle out into its files
  (path, flags, bytes), lets an edit step change them or add new ones, and packs it back uncompressed
  (1 MiB blocks). The blocks' CRC-32 stays the original one: four bytes after the last file. Retarget is
  now just one such step. The import (version 15) retargets every serialized file in a bundle and runs
  `ConvertFile` on it (shaders, BuildSettings, textures, as for the data files). Streamed pixels from
  `archive:/CAB-x/CAB-x.resS` are read from the bundle's own files, and the new ones go into a new file
  `CAB-x.ub.resS` in the same bundle. `UnityFile::Parse` now also reads files with type trees (as in
  bundles), skipping the trees. Host test: an added file is read back, CRC unchanged.
  - On the host with all 113 Snapshot! bundles (4 min): **830 textures converted, none failed**. UnityPy
    reads every converted bundle again; all 930 Texture2D decode (661 ETC2_RGB, 153 ETC2_RGBA8,
    18 RGBA32 from BC7, 97 DXT1Crunched untouched, 1 RGB24), against the originals median 38.9 dB PSNR,
    worst 34.7 dB.
  - Still open: instancing cbuffers, video.
- **Crunched textures (M8d)**: DXT1Crunched (28) and DXT5Crunched (29) are unpacked to DXT1/DXT5 with the
  header-only decoder of Unity's crunch fork (`engine/unity_crunch.cpp`; `scripts/fetch-crunch.sh`, branch
  `unity`, rev 8708900e, ZLIB, `third_party/crunch/PROVENANCE.md`). Then they go to ETC2 like every DXT
  texture. Apple has no `<malloc.h>`: `compat/crunch/malloc.h` maps `malloc_usable_size` to `malloc_size`.
  Import version 16. Snapshot!'s 113 bundles: **927 textures converted, none failed** (all 97 crunched
  ones among them). UnityPy: all 930 decode (758 ETC2_RGB, 153 ETC2_RGBA8, 18 RGBA32, 1 RGB24), median
  38.6 dB, worst 31.9 dB.
- **IPA run 98** (9e61e8f: ETC2 plus bundle conversion) built successfully.
- **IPA run 99** (6141143: crunched textures too) built successfully.
- **Instancing structs (M8e)**: the parameter records' struct parameters (USCSandbox's
  StructParameter: name, offset, array size, element size, members) are now read instead of refused, as are
  the program's shared `m_StructParams`. Example from Snapshot!'s Standard shader: UnityInstancing_PerDraw0
  holds `unity_Builtins0Array[2]` (stride 128) with unity_ObjectToWorldArray/unity_WorldToObjectArray. The
  RDEF builder writes them as fxc does: a struct variable (class struct, member table, member types), so
  HLSLcc recognises the flexible instancing buffer and emits `UNITY_RUNTIME_INSTANCING_ARRAY_SIZE`. The
  stand-in check counts struct ranges as covered, both stages get the union, and the GLES3 record carries the
  structs with the D3D11 layout. Host tests are green.
  - Snapshot! on the host: **16,286 GLES3 programs, 15 not translated** (before: about 4,500 failed).
    sharedassets0 5,189/0, sharedassets1 9,381/7, sharedassets2 1,452/0, resources.assets 264/8. The 15
    remaining use UAVs or buffer resources, which GLES3 does not map. The GLSL looks like Unity's own: struct
    `unity_Builtins0Array_Type`, `unity_Builtins0Array[UNITY_RUNTIME_INSTANCING_ARRAY_SIZE]` in the uniform
    block, indexed per instance (`[u_xlati0 / 8]`, 128-byte stride).
- **IPA run 100** (9981855: instancing structs too) built successfully.
- **Player files supplied again** (2026-11-28): the user reinstalled UB Probe. The Unity folder for Snapshot!
  (libmain.so, libunity.so, `unity default resources`, classes.dex via D8 8.5.35) was rebuilt from Unity's
  macOS Android Support package 2022.3.62f3 (changeset 96770f904ca7) and handed over privately. Layout in the
  app's Documents folder: `Game/GameAssembly.dll`, `Game/Snapshot!_Data/`, `Unity/` (the four files).
- **Run 100 on the device, Snapshot! (2026-11-28): black screen, the iPhone's storage full.** Every import
  ran (116 files: shaders 16,286 programs as on the host, all bundles), then
  `could not write .../Documents/Unity/base.apk (errno 28)`: ENOSPC. The APK holds a full copy of the game
  data (151 files, 3,658 MiB). Next to it lay the game itself (about 2 GB) and the converted copies in
  `Unity/shaders`. One bundle had already failed with "write failed" for the same reason. The engine never
  started, so the screen stayed black.
  - Fix (`make_apk`):
    - An APK written from the same game files with the same import version is used as it is: no conversion,
      no copy (`base.apk.sources`).
    - Before writing, it checks the free space (statvfs). If there is too little, it logs exactly how many
      MiB are missing (`NOT ENOUGH STORAGE`), and errno 28 is spelled out.
    - After writing, the converted copies and their stamps are deleted, since the APK holds them.
  - Space for Snapshot!: about 2 GB game + 3.6 GB APK for good; while converting, the copies on top for a
    short while. The APK is close to the zip32 limit of 4 GiB.
- **IPA run 101** (b4a39d0: APK reused when the game is unchanged, free-space check, copies removed) built successfully.
- **Run 101 on the device, Snapshot! (2026-11-28): engine up, crash while loading the first scene.** The space
  check worked (12.7 GB free, APK 4,187,409,600 bytes: just under the zip32 limit; 2.6 GB of copies removed).
  Unity started (log, GLES via ANGLE, FMOD, 3 swaps), then crashed: `EXC_BAD_ACCESS` at
  libunity+0x97fe38 (`strb w8, [x1]`) with x1 = 0x5fb500000011. That is the deserializer writing a bool
  field into a managed object whose pointer is garbage. The caller walks the transfer commands of an
  object it has just created.
  - Diagnosis: Boehm (in GameAssembly) scans each thread's guest stack and its x86 registers only.
    The engine's threads hold managed objects in their **ARM64** frames: an object being filled, its
    script fields, lists. Boehm never saw those, so when a collection ran during the load, it freed
    objects still in use. Milf Idle Life loads far less, which fits its rare late crashes.
  - Fix:
    - **Own frames (collecting thread):** every host -> guest call (BridgeCall, CallGuestNested) keeps a
      slot on the guest stack above its arguments (`Win64Call::ReserveBytes`/`ReservedAt`, aetherps4):
      256 KiB outermost, 64 KiB nested. It is filled only when the thread starts a collection (its
      SuspendThread calls): the host frames between that call and the next outer one (`FillOwnSlots`).
      Boehm's scan of its own stack then covers them.
    - **Other threads:** GetThreadContext stops the host thread for a moment (Mach `thread_suspend`), reads
      sp and x0-x30, and copies registers and host frames (up to 1 MiB) just below the guest stack that
      Boehm scans anyway. Then it resumes the thread, with no locks or allocation in between. Rsp is
      reported there; re-entry into guest code stays blocked until ResumeThread. A thread with no guest
      frames (depth 0) used to be scanned not at all; now its host frames are.
    - Host tests green (Linux: no Mach, no snapshot).
- **IPA run 102** (73f3949: GC scans the engine threads' ARM64 frames) built successfully, so the Apple code compiles.
- **Run 102 on the device, Snapshot! (2026-11-28): start screen visible, then a crash.** The APK was reused
  ("game files unchanged"), so the start was fast. The GC crash of run 101 is gone: the loading screen
  showed, the game ran its start code ("[Load] No save exists for slot 0", ZipRunGuard noted a missing
  MessageBox and carried on), 5 frames presented. Then every bridge call from UnityMain failed with
  `stack arguments ... not writable (nested, rsp 0x138a68318)`: 2,500 times, with rsp 0x318 above the
  bottom of its 64 MiB guest stack. A NULL from one of them crashed the engine (libunity, fault address 0).
  - Cause: an old leak in CallWin64, made large by run 102's slots. A nested call sets the caller's guest
    rsp to its own entry rsp and leaves it there. The syscall handler restores it only when the import
    returns, so every further nested call within the same import started lower. Before, about 0x120 bytes
    a call (hundreds of thousands of callbacks to fill 64 MiB); with a 64 KiB slot per call, about a thousand.
  - Fix (aetherps4 `CallWin64`): nested, the caller's rsp is restored after the call (and on failure).
  - Also seen: `Hidden/VideoDecodeAndroid` is missing (the video shaders of Unity's Android player).
    Expected; the video work comes next.
- **IPA run 103** (ea011c2: nested CallWin64 restores the caller's rsp) built successfully.
- **Run 103 on the device, Snapshot! (2026-11-28): runs without crashing, menus visible, no photos.**
  - The menus and UI draw. Black wherever the game renders into a RenderTexture:
    `'R16G16B16A16_SFloat' is not supported. RenderTexture::GetTemporary fallbacks to None`, then
    `RenderTexture.Create failed: colorFormat & depthStencilFormat cannot both be none`, 1,404 times.
    ANGLE reports OpenGL ES 3.0 with GL_EXT_color_buffer_float and _half_float. Why Unity's format caps
    still say no is open.
  - Speed: 252 frames from 30 s to 60 s, about 8 FPS. Part of that is likely the error spam above (an
    error with a stack trace every frame).
  - Also: the video shaders missing (expected), UnityTls has no CA store (`Curl error 60`), and two
    AudioSettings.Mobile methods missing from the metadata.
  - Memory: limit about 4 GB (footprint + what iOS grants = 4,095 MiB), address space over 400 GB. So the
    app's `increased-memory-limit` and `extended-virtual-addressing` entitlements are already granted by
    the user's signing profile. GetMoreRam (which adds "Increased Memory Limit" to an App ID for
    SideStore/AltStore-signed apps) would add nothing here.
- **Next build:**
  - **FPS counter** in the game view: frames presented per half second (`ub_unity_frames_presented`).
  - **GL probe**: before the engine starts, a context of our own reports the extensions, the
    glGetInternalformativ sample counts and framebuffer completeness for RGBA16F, R11F_G11F_B10F,
    RGBA32F, RG16F, R16F and RGBA8. This shows whether ANGLE or Unity's caps logic refuses the format.
- **IPA run 104** (03711b5: FPS counter, GL probe) built successfully.
- **Run 104 (2026-11-28):** same picture as run 103 (1,422 RenderTextures not created). The GL probe in a
  context of its own got nothing: glGetString returned NULL, no query answered. Our context was not
  usable that way.
  - Next build: the probe moves into **the engine's own context**. The engine resolves
    `glGetInternalformativ` and `glCheckFramebufferStatus` through dlsym (interposed), so it gets wrappers
    that log its first 80 format queries with ANGLE's answers and every incomplete framebuffer. On the
    first query (Unity's context current) the wrapper tests RGBA16F, R11F_G11F_B10F, RGBA32F and RGBA8:
    sample counts and a framebuffer with a 16x16 texture each. The run-104 probe is removed.
- **IPA run 105** (5e90135: GL probe in the engine's context) built successfully.
- **Run 105 (2026-11-28), the answer:**
  - ANGLE has all of it. In the engine's context: EXT_color_buffer_float and _half_float, RGBA16F,
    R11F_G11F_B10F, RGBA32F and RGBA8 framebuffers complete, renderbuffer sample counts 4 and 2. Unity
    queried sample counts for R16F, RG16F, R11F_G11F_B10F, R32F, RG32F and the 8-bit formats, but **never
    for RGBA16F or RGBA32F**: it had decided beforehand that it cannot render to them.
  - Cause: libunity's GPU vendor scan (+0xf5dbcc) searches the vendor/renderer string for "PowerVR",
    "Apple" and "Mali" and sets a flag for each. ANGLE says `Google Inc. (Apple)` / `ANGLE (Apple, ANGLE
    Metal Renderer: Apple A16 GPU ...)`, so the Apple flag is set. Where it is read, it switches off the
    extension checks 0x35/0x36 (+0xf61e64, +0xf61ee8) and changes further limits: the workarounds for
    Apple's own iOS GLES driver. ANGLE over Metal has none of that driver's bugs.
  - Fix: the engine's `glGetString` (resolved through dlsym, interposed) returns GL_VENDOR and
    GL_RENDERER with "Apple" written as "Metal".
  - User's FPS counter: 16-24 FPS in the menus (run 103 by the log: about 8).
- **IPA run 106** (f4f949a: vendor strings without "Apple") built successfully.
- **Run 106 on the device (2026-11-28): the scene draws, but green; 6 FPS in the game.**
  - The vendor fix worked: no "not supported" warnings, the 3D scene renders. The world is green, the UI
    right. Black (empty background) became bright green, brown floors green, pink stayed pink. That is
    the green axis of PostProcessing's colour-grading LUT upside down.
  - Cause: the game's shaders are D3D11 programs, built with UNITY_UV_STARTS_AT_TOP. PostProcessing's
    fullscreen triangle flips v, so on GL each pass drew upside down, and the LUT baker, which makes
    colours from v, inverted green. Unity's GLES device keeps GraphicsCaps.usesOpenGLTextureCoords (caps
    +0xe0, read by SystemInfo.graphicsUVStartsAtTop; found through the icall table: names at
    libunity+0x1777018, functions at +0x177db50, 0xd67 of them) and therefore never inverts the
    projection for RenderTextures, as D3D/Metal/Vulkan do.
  - Fix:
    - The caps store (libunity+0xf5d9c4, `mov w9,#1` -> `mov w9,#0`) is patched after the library loads,
      only if the instruction is the expected one. It is written through Husk's writable view of the code,
      or with mprotect.
    - The engine's `glBindFramebuffer` (dlsym-interposed) switches EXT_clip_control: upper-left origin
      while a framebuffer object is bound for drawing, lower-left for the screen. Clip y = +1 then lands
      on a render target's first row, as on D3D. With Unity's inverted projection, a RenderTexture's rows
      come out as before, and the D3D-built passes line up.
    - Open risks: Unity's GLES-built shaders from the Android `unity default resources` (now under D3D
      rules), viewport/scissor rectangles inside render targets, culling (EXT_clip_control flips the
      front face along with y, by its spec).
- **IPA run 107** (390cb59: D3D render target conventions) built successfully.
- **Run 107 on the device (2026-11-29): colours right, the whole frame upside down, 6 FPS.**
  - The patch took (`D3D conventions: on`, glClipControlEXT found). The scene's colours are correct now:
    wood, walls, the character.
  - But the whole frame, the UI included, is flipped vertically, and the main character is partly
    see-through. Unity's GLES device draws the frame into a framebuffer object of its own (its back
    buffer) and blits that to the window. To Unity that object is the screen: no inverted projection.
    The upper-left origin turned everything drawn into it upside down, and the facing of what was drawn
    there too.
  - Fix: the engine's `glBlitFramebuffer` (interposed) recognises the framebuffer that is blitted to
    framebuffer 0 as the back buffer. From then on it is drawn with the lower-left origin, like the window.
    The first blits are logged (source, target, rectangles).
- **IPA run 108** (b01df24: back buffer keeps the lower-left origin) built.
- **Run 108 (2026-11-29): still upside down.** The log shows no glBlitFramebuffer at all: Unity copies
  its back buffer to the window with a draw, so the back buffer was never recognised. Change: the window
  (framebuffer 0) is drawn with the upper-left origin too. Every target is then upper-left, as on D3D,
  and the copy into the window turns the rows over once more. Blit detection stays, for engines that blit.
- **IPA run 109** (d5adf75: window upper-left too) built.
- **Run 109 on the device (2026-11-29): the picture is right** (orientation, colours), with three
  problems left:
  - The main character is see-through in places. Cause open; the user is asked for a screenshot.
  - Menus' close buttons lie outside the screen. The game view covered the whole screen, under the
    rounded corners and the Dynamic Island. Fix: the game view stays inside the safe area, with a black
    background around it.
  - Speed: 245 -> 514 frames from 30 s to 60 s, about 9 FPS; the user sees 6 in the game. Next build has a
    **sampling profiler**: every 5 ms the pc of UnityMain and of the GL worker (UnityGfxDeviceWorker) is
    read through Mach and assigned to a library (Husk's loader for the Android libraries, dladdr for the
    app's). Anything in neither counts as FEXCore's JIT code, i.e. the game's x86 code. Every 15 s for two
    minutes the shares go into the log ("profile UnityMain: ...").
- **IPA run 110** (3460da4: safe area, profiler) built.
- **Run 110 on the device (2026-11-29):** menus reachable. Almost every object is see-through, not only
  the character. The first profiles:
  - UnityMain spends 70-88 % of its samples in libsystem_kernel (waiting), 8-13 % in libunity, only
    4-15 % in the game's x86 code under FEX, and 1-3 % in the bridge (CallWin64, XMM state).
  - The GL worker spends 61-89 % waiting, 6-16 % in ANGLE, 2-4 % in the Metal driver.
  - So the 6-9 FPS are not CPU-bound emulation: both threads mostly wait.
  - Changes:
    - **See-through objects**: back faces drawn, front faces culled. The upper-left clip origin flips the
      winding, and ANGLE's front face did not follow. So while the origin is upper-left (now always), the
      engine's glFrontFace (interposed) is applied the other way round, and the GL default (CCW) is turned
      to CW when the origin changes.
    - **Profiler**: a sample in the system libraries is attributed to the first caller outside them, as
      `wait<-library:symbol`. The frame chain is read with vm_read_overwrite, so it cannot fault. This shows
      who waits: Unity for its GL worker, the worker for a Metal drawable, Husk's looper, or something else.
- **IPA run 111** (321665a: front face, wait profiler) built.
- **Run 111 on the device (2026-11-29): the models are solid** (front-face fix works). Shadows are buggy;
  that comes after the speed.
  - Profile with callers:
    - UnityMain waits 60-75 % in `tl_linux_syscall`, which is Husk's raw Linux syscalls (futex: Unity's
      semaphores). Then come libunity 10-14 % and the game's x86 code 5-9 %.
    - The GL worker waits 48-79 % in `b_cond_wait`, i.e. for commands from UnityMain.
    - So UnityMain waits for some other thread. Husk's futex (per-address waiters, own cond each) looks
      right.
  - Next profiler: per-thread CPU use (thread_basic_info, everything above 2 %). Waits are followed past
    Husk's shims (`tl_*`, `b_*`, `w_*`) to the first engine frame, given as `libunity+offset`, to find what
    is waited for.
- **IPA run 112** (8cf79c4: per-thread CPU, libunity wait sites) built.
- **Run 112 (2026-11-29): no thread is busy.** CPU use per thread: UnityMain 19-34 %, the GL worker 11-38 %,
  everything else under 5 % once loading is done (at the start Loading.PreloadManager 78 %, Job.Worker 0
  35 %). About 6.6 FPS, so the frames wait for a clock, not for work.
  - Unity's Android frame pacing, **Swappy** (Android Game SDK, in libunity), is active. A
  `SwappyChoreographer` thread exists. Swappy paces by Android's display timing (presentation timestamps,
  refresh periods from `SwappyDisplayManager`), which Husk only stubs.
  - Fix: Swappy is switched off the way Unity does it outside an Activity. At libunity+0x9cfd0c, `cbnz x8`
    (past "Swappy is disabled when not running under Activity") becomes a nop. The flag at +0x187f274 is
    then set, and Unity paces with eglSwapInterval. Patched through the same checked helper as the UV flag.
  - Profiler: waits are also followed past `bionic_*` and unnamed app frames, to the libunity offset.
- **IPA run 113** (dad5578: Swappy off) built.
- **Run 113 on the device (2026-11-29): Swappy off -> about 24 FPS by the log** (926 -> 1291 frames in
  15 s); the user sees 12-18, mostly 18, in the game.
  - Now the GL worker is the bottleneck: CPU 82-86 %. Of its samples, ANGLE 33-36 %, libunity (GLES
    device) 23 %, the Metal driver 6 %, objc 6 %. UnityMain is at 45-70 % CPU and waits on the worker
    30-44 % of its samples (libunity+0x12d3730). The game's x86 code takes 8-17 %, the bridge
    (CallWin64, XMM state) 4-6 %.
  - Changes (the logging stays until last, as the user asked):
    - **Contexts without error checking**: Husk is patched in `scripts/fetch-husk.sh` (idempotent, marked
      "UnityBridge:", listed in third_party/husk/PROVENANCE.md). With `TL_EGL_NO_ERROR` set, the engine's
      eglCreateContext asks for EGL_CONTEXT_OPENGL_NO_ERROR_KHR, so ANGLE skips its per-call validation.
      If ANGLE refuses, an ordinary context is made. The app sets it.
    - **4 cores** for the engine instead of 2 (`UB_NCPU`; the address-space reason is gone with the
      granted extended-virtual-addressing entitlement): more job workers beside UnityMain.
- **IPA run 114** (937fecc: no-error context, 4 cores) built.
- **Run 114 on the device (2026-11-29): 14-16 FPS on average in the game, up to 18, rarely 8; mini games
  bad.** The user wants a steady 30.
  - 4 cores took (`Cores = 4`, three job workers). The no-error context took for the engine's contexts
    (two early ones were refused and fell back), but ANGLE still takes 34 % of the GL worker.
  - The GL worker is at 86-95 % CPU, about 22 FPS by the log. It is the bottleneck.
  - Change: **shadows off**. In a directional light's shadow map every caster is drawn again per cascade,
    and on this device the shadows were drawn wrong anyway. The il2cpp bridge now runs a hook on UnityMain
    every 2 s, from inside its il2cpp calls (`ub_il2cpp_set_main_hook`). The hook calls Unity's own icalls
    QualitySettings.get/set_shadows, whose native functions are taken from libunity's icall table
    (names +0x1777018, functions +0x177db50; indices 935/936, used only if the entry points where this
    build has the function). It logs quality level, shadows and antiAliasing once, and turns shadows off
    whenever the game turns them back on.
- **IPA run 115** (0bf08ff: shadows off) built.
- **Run 115 (2026-11-29): crash at start-up**, twice. The log ends just after the engine opens the il2cpp
  bridge, with no fault report. The quality hook ran on UnityMain's first il2cpp call, long before Unity
  had its quality settings. Fix: the hook does nothing until 300 frames have been drawn.
- **IPA run 116** (1b7f622: quality hook after 300 frames) built.
- **Run 116 on the device (2026-11-29): 26-30 FPS steady, at times 36, drops to about 20.** By the log
  about 34 FPS (3594 -> 4103 frames in 15 s); before shadows went off, 22.
  - Quality as the game has it: level 2, shadows 2 (all) -> off, antiAliasing 2.
  - The GL worker is still the limit (78-93 % CPU; ANGLE 30-35 %, libunity 21-24 %). UnityMain waits for it
    29-42 % of its samples. Logging is small (~1,100 lines over minutes), not a cost.
  - Next: the hook also turns off soft particles (they make the camera render a depth texture, every
    opaque object once more), cuts pixel lights to 1 (each further one draws what it lights again), and
    turns off realtime reflection probes (up to six renders of the scene). Each is logged with its old value.
    MSAA 2x stays: it costs GPU, which is not the limit, and looks better.
- **IPA run 117** (17c2b1d: soft particles, pixel lights, reflection probes) built.
- **Run 117 on the device (2026-11-29): often 60 FPS**; drops to 30-36 in mini games, to about 40 when
  running across the map.
  - The hook found: shadows 2 -> off, pixel lights 2 -> 1, realtime reflection probes -> off (soft
    particles were already off).
  - In the profile the GL worker now waits 78 % on QuartzCore (the next drawable: the 60 Hz display),
    and UnityMain is at 24 % CPU.
  - Next: **drop detection**. The profiler keeps a quarter-second window beside its 15 s totals. Every
    250 ms, fewer than 8 frames (under ~30 FPS) once the game is up is logged as `drop:` with the top
    entries of UnityMain and the GL worker in that window (at most 40). It runs for the whole session; the
    full reports still stop after 2 minutes.
- **IPA run 118** (87d85ed: drop detection) built.
- **Run 118 (2026-11-29): 30 drops caught**, in three kinds:
  1. **Game logic** (most in the mini games): UnityMain runs the game's x86 code 20-46 % plus libunity,
     and the GL worker waits for it.
  2. **Whole stalls** (0 frames in three quarter-seconds): everything waits, the GL worker even inside
     guest code. Likely a GC stopping the world.
  3. **GPU-bound**: the GL worker waits 76-94 % for a drawable from QuartzCore.
  - Changes:
    - (1) `Win64Call::IntegerOnly`: CallWin64 skips rebuilding and writing FEX's XMM state for the bridge's
      and the HLE's calls (integers in, rax out). That was 2-4 % of UnityMain's samples.
    - (2) SuspendThread/ResumeThread time the stop from the first suspension to the last resumption and log
      pauses over 30 ms (`world stopped for N ms`), to confirm the GC.
    - (3) The quality hook also turns 2x MSAA off (QualitySettings.antiAliasing, icall 976).
- **IPA run 119** (37c860d: IntegerOnly calls, GC pause log, MSAA off) built.
- **Run 119 on the device (2026-11-29): ~20 minutes of play, then the app ended without a report.**
  - The quality hook turned off shadows, one pixel light, realtime reflection probes and 2x MSAA.
  - No GC stop over 30 ms was logged, so run 118's whole stalls were not the GC.
  - 69,000 frames in ~20 minutes. The late drops are steady 7 frames per 250 ms with the GL worker waiting
    74-90 % for a drawable: frames just over 16.7 ms that fall back to 30 FPS on the 60 Hz display.
  - Memory: footprint 0.9 GB at 1 s, 1.5 GB at 5 s, 1.9 GB at 10 s, 3.1 GB at 30-60 s, against a limit of
    about 4.1 GB. An end with no report after 20 minutes fits iOS ending the app at its memory limit.
  - Changes:
    - The memory dump runs every 2 minutes for the whole session, and its per-tag lines now give dirty plus
      compressed pages (what counts against the limit) beside the mapped size, sorted by that.
    - The game renders at 85 % of the view's pixels (`GameLayerView.renderScale`; Core Animation scales the
      drawable up; touches use the same scale): about 28 % fewer pixels for the GPU.
- **IPA run 120** (72ffe7b: memory by tag every 2 min, 85 % render scale) built.
- **Run 120 on the device (2026-11-29): ended again near 18 minutes; the memory log shows why.**
  - Graphics memory (VM tag 100) levels off at ~1.77 GB after the first minute, and Unity's own (tag 0,
    dirty) at ~1.31 GB.
  - Small malloc blocks (tag 2) grow steadily: 80 MiB at 1 minute, 170 at 5, 410 at ~11, 595 at ~13, 764
    at ~16. That is ~1 MiB/s, until the footprint reached 4,001 MiB with 94 MiB left, and iOS ended the app.
  - Cause (most likely): ANGLE's Metal backend autoreleases objects every frame, and Unity's GL worker is a
    plain pthread whose autorelease pool is never drained.
  - Fix: the engine's glBindFramebuffer (interposed), when it binds the window (once a frame, for the copy
    to the screen), pops the thread's previous autorelease pool and pushes a new one. This is outside any
    GL call, where a run loop would drain.
- **IPA run 121** (e8e3baa: autorelease pool on the GL thread) built.
- **Run 121 on the device (2026-11-29): the autorelease pool did not stop it.** Small malloc blocks (tag 2)
  still grow: 88 MiB at 1 min -> 157 -> 256 -> 356 -> 438 -> 524 -> 636 -> 765 -> 818 MiB at ~19 min,
  ~50 MiB/min. The footprint reached 3,972 MiB, and the app ended at ~69,600 frames.
  - Next: a **leak finder**. The app sets libmalloc's `malloc_logger` (the hook MallocStackLogging uses).
    One in 16 allocations of 512 bytes or more is noted with the first three return addresses outside
    libsystem_malloc (its __TEXT bounds from its Mach-O header), and dropped again when freed. Fixed
    tables, an unfair lock, no allocation in the hook. Every 2 minutes, beside the memory dump, the 8 call
    sites holding the most live samples are logged (`leak finder: ~N MiB live from A <- B <- C`, with
    library:symbol or libunity+offset).
- **IPA run 122** (1710bfe: leak finder) built.
- **Run 122 (2026-11-29): crash right at start, in the leak finder itself.** A FEX thread allocating in
  HeapFree's path had garbage in its frame chain (fp 0xffff...ff0), and the walk read through it. Fix: the
  walk follows frames only within the thread's own stack (pthread stack bounds, cached per thread).
- **IPA run 123** (717234f: bounded leak-finder walk) built.
- **Run 123 (2026-11-29): the leak finder ran but missed the leak.** Tag 2 grew 28 -> 945 MiB, while the
  top call sites held a steady 2-5 MiB each (Metal, AGX, objc, libc++abi, the game's code). The site table
  (4096, keyed by three frames) had filled within minutes with the game's code's many distinct return
  addresses, and every later sample was dropped. Now it is keyed by the nearest frame, with 65,536 sites.
  The report also gives the total live sampled bytes (to compare with the tag-2 growth) and the number of
  samples dropped.
- **IPA run 124** (b1d3095: leak finder by nearest frame) built.
- **Run 124 (2026-11-29): the leak is not a growing set of live mallocs >= 512 bytes.** No samples were
  dropped, and the sampled live total stayed at ~121 MiB (one 80 MiB block from the game's code, Metal,
  AGX, objc, operator new), while tag 2 grew to 894 MiB. Either many small blocks under 512 bytes, or memory
  malloc keeps after frees (iOS 26's allocator). Next: samples of any size, and each malloc zone's own
  statistics (size in use, blocks, size allocated from the system) in the report.
- **IPA run 125** (7d2a4c9: all sizes sampled, zone statistics) built.
- **Run 125 (2026-11-29): a real leak of small blocks.** DefaultMallocZone: 171 MiB in use (1.59 M blocks)
  -> 301 (3.97 M) -> 429 (6.36 M) -> 527 (8.18 M) -> 597 MiB (9.49 M), every ~2 minutes. In use tracks
  allocated from the system, so it is not fragmentation. That is ~10,000 blocks a second of ~50-70 bytes
  that are never freed. The growing sites printed as "other" (the profiler's 256-name table was full),
  and the 262 k sample slots overflowed. Next: sites printed as library+offset (with symbol) without the
  name table, 1 M slots, 1 in 64 sampling.
- **IPA run 126** (985a3f4: leak sites as library+offset) built.
- **Run 126 (2026-11-29): the leak is in Husk's JNI.** Sites by library+offset:
  - `tl_jni_new_string <- String_init_bytes <- invoke` (~72 bytes each, ~262 MiB at ~10 min): Java Strings
    made through JNI NewObject(String, <init>([B)).
  - `tl_jni_new_prim_array <- libunity+0x9d215c <- IcallBridge::Marshal` (~88 + 22 MiB): primitive arrays
    made through the game's C# AndroidJNI calls.
  - `strdup <- lookup_field <- tl_jni_set_field` (~14 bytes, ~54 MiB): 14 bytes is "detailMessage", the
    exception message field.
  - Husk never frees a Java object once its Java runtime is up (`tl_jni_unref` returns early under tl_dvm:
    "a tracing collector's job", and there is none). So everything made per frame stays.
  - JNI tracing showed `Choreographer$FrameCallback.doFrame` proxy invocations every frame (a C#
    AndroidJavaProxy). Next: six frames per site (keyed by the nearest two), to see which Java or C# code
    drives these allocations before changing Husk's object lifetime.
- **IPA run 127** (610b65e: six-frame leak finder) built.
- **Run 127 (2026-11-29): the source of the leak.** Every leaking site comes from the game's C# through
  `IcallBridge::Marshal` into libunity's JNI wrappers:
  - NewObject(String, <init>([B)) at libunity+0x16a0784;
  - NewByteArray at +0x9d215c;
  - CallStaticObjectMethod(android.net.Uri.encode) at +0x16855e8;
  - NewStringUTF at +0x16a0884;
  - each ~1,400 a second, i.e. ~24 a frame.
  - That is Unity's Android **PlayerPrefs**: keys URI-encoded, values through byte arrays and
    new String(byte[]). Husk's SharedPreferences are stand-ins anyway (get returns the default, put keeps
    nothing), so the game's PlayerPrefs never persisted either.
  - Fix: **PlayerPrefs kept natively** (`engine/player_prefs.{h,cpp}`). When the engine registers the ten
    PlayerPrefs icalls (GetInt/GetFloat/GetString, TrySetInt/TrySetFloat/TrySetSetString, HasKey,
    DeleteKey, DeleteAll, Save), Il2cppIntercept registers native functions instead.
    - Values are read from the Il2CppString (length at +16, UTF-16 at +20); strings come back through
      il2cpp_string_new_utf16 (bridge).
    - The values are held in a map and written to `<app data>/playerprefs.txt` (escaped, UTF-8) at most every
      2 s after a change and on Save.
    - No JNI per frame, so no leak, and PlayerPrefs persist for the first time. Host test in
      il2cpp-intercept-test.
- **IPA run 128** (4d72fb1: native PlayerPrefs) built.
- **Run 128 on the device (2026-11-29): native PlayerPrefs work, and the leak is gone.**
  - `PlayerPrefs icalls answered natively (no JNI)` is logged at startup. No `UB_PREFS ... read` line yet,
    because this was the first run with the file.
  - Small malloc blocks (tag 2): 77 -> 82 -> 87 MiB over three dumps ~2.4 minutes apart, about 2 MiB/min.
    Run 127 grew about 50 MiB/min. DefaultMallocZone: 119 MiB in use (326 k blocks), against 597 MiB
    (9.5 M blocks) by this point in run 125.
  - Footprint 2.32 -> 2.36 -> 2.46 GB. Graphics memory (tag 100) is still settling: 981 -> 997 -> 1049 MiB.
    In run 120 it levelled off at ~1.77 GB.
  - Only two quarter-second drops were logged in ~14,400 frames, so frame pacing is mostly steady.
  - The log ends at ~14,400 frames (a few minutes of play) with no crash report. That is too short to show
    the app now lives past the old ~20-minute limit. Next: a long session (20+ minutes) on the same IPA.
- **Run 128, long session (2026-11-29): more than 20 minutes without a crash.** The user stopped playing
  at ~92,400 frames (~25 minutes).
  - PlayerPrefs persist: on the second start, `UB_PREFS 15 PlayerPrefs entries read from .../playerprefs.txt`.
  - The footprint stays flat at 2.32-2.54 GB over 23 dumps, ~1.55 GB below the limit. Graphics memory
    (tag 100) holds at ~1.05 GB.
  - Tag 2 still creeps by ~2 MiB a minute (DefaultMallocZone 169 MiB, 650 k blocks at the end). That would
    take hours to matter.
  - The remaining sources are Husk Java objects that are never freed:
    - the per-message boxes of the looper thread (`tl_jni_new_object`/`field_slot` <- `box` <- `looper_thread`);
    - touch MotionEvents (`tl_input_motion_event`);
    - one remaining Uri.encode-style JNI call (`ME_obtainCopy` <- libunity+0x16855e8).
  - Only 14 quarter-second drops in 25 minutes. In most of them the GL worker waits for a drawable
    (QuartzCore): frames just over 16.7 ms that fall to 30 FPS on the 60 Hz display.
  - The goal for Snapshot! (steady 30+ FPS, no crash) is met on this IPA.

## M9: video (Unity's VideoPlayer under Husk)

- **Why clips failed** (runs 92-128): `VideoPlayer cannot play clip` for every clip (the update teaser at
  the start, `ShowOverlayImage*` overlays in events, 93 VideoClips in all). There are two reasons:
  - Husk's libmediandk is all stubs (`media decoding is not provided`). Unity's Android player demuxes
    through AMediaExtractor and decodes through AMediaCodec.
  - On GLES, Unity decodes to a SurfaceTexture. It then draws the frame from a GL_TEXTURE_EXTERNAL_OES
    texture with `Hidden/VideoDecodeAndroid`, a shader the Windows game's data does not have.
- **The decoder path** (libunity 2022.3.62f3 with its symbol file):
  - `AndroidVideoMedia<AndroidMediaNDK>`'s constructor sets the path at +0x288. Under Vulkan it is 2
    (AHardwareBuffer) if supported, else 1 (buffers). Otherwise it is 0 (SurfaceTexture, plus an external
    texture made on the render thread under a write lock).
  - Path 1 makes `IsOutputToBufferEnabled` true. Frames then go through `ConvertToYUVPlanar` (I420 when
    the output's colour format equals `MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Planar`) and
    Unity's generic YUV conversion (`Hidden/VideoDecode`, which the game has).
  - Patch: +0xdf00b4 `b.ne +0x14` (0x540000a1) becomes `b +0x50` (0x14000014), straight to "path = 1".
    This skips the lock and the external texture, as Unity's own Vulkan branch does.
  - The Java colour constants Unity compares with (19, 21, 0x7fa30c00, MediaFormat's COLOR_*) are set as
    statics of Husk's framework classes.
- **The NDK media API, new** (`engine/android_media.{h,cpp}`, `engine/mp4_demux.{h,cpp}`):
  - AMediaFormat: a typed key/value store, with getters that convert between number types.
  - AMediaDataSource: the game's readAt/getSize/close callbacks.
  - AMediaExtractor reads MP4/QuickTime: moov, stsd (avc1/avc3/hvc1/hev1 with avcC/hvcC, mp4a with esds),
    stts/ctts/stss/stsc/stsz/stz2/stco/co64, and the edit list's start. Sources:
    - a path, opened through Husk's open/pread;
    - a file descriptor range: a plain file through a host dup; one of Husk's virtual APK descriptors
      is read into memory, because Unity closes the descriptor right away;
    - the game's callbacks.
    Samples are given in file order across selected tracks, and seeking handles previous, next and
    closest sync samples. Audio tracks are not listed yet: the video plays without sound.
  - AMediaCodec decodes to buffers. The first output is a format change (width, height, stride,
    slice-height, colour format 19). Frames come out in presentation order (reordered by 4 frames for
    tracks with B-frames). End of stream and flush follow Android's rules.
  - The decoder is a backend. On iOS it is `engine/android_media_vt.cpp`, VideoToolbox for H.264 and HEVC
    (the avcC/hvcC as a sample description extension atom; NV12 out, copied to I420). A new session is made
    after `kVTInvalidSessionErr` (the app was in the background).
  - The loader interposes all 57 functions (`tl_ld_interpose`). `scripts/fetch-husk.sh` raises Husk's
    MAX_INTERPOSE from 8 to 128.
- **Host test** `android-media-test`: a synthetic MP4 (reordered video plus AAC audio, an edit list,
  interleaved samples) read through each kind of source, including short callback reads. It checks
  seeking, the formats, and decoding through a stand-in backend (format change first, presentation
  order, end of stream, flush). All 6 host tests pass.
- **IPA run 129** (df9c9b0: NDK media API, VideoToolbox, buffer decode path) built.
- **Run 129 on the device (2026-11-29): videos play** (confirmed by the user).
  - The update teaser comes from a virtual APK descriptor, read into memory: `fd 48 +61625312`, 793,587
    bytes, H.264 2268x976, 40 samples. Its AAC track is not listed yet. The codec gave 295 frames for the
    looping clip.
  - An overlay comes through the game's data source: H.264 1536x896, 150 samples, 5 s, 164 frames.
  - No sample failed to decode. Unity opens each clip twice, first for 2 frames (probing), then to play.
  - Still logged, and harmless now: `Could not find video decode shader pass RGBAExternal_To_RGBA`. That
    is Unity's start-up check for the SurfaceTexture path, which is no longer used.
  - Next for video: sound. That needs AAC decoding (AudioToolbox) as a second backend; then audio tracks
    are listed.
- **No sound at all, in the whole game** (the user, after run 129). FMOD is not at fault: it mixed at
  24 kHz (`fmod: FMODAudioDevice playing`). The cause is on our side:
  - Husk's FMOD device hands each block to `tl_cocos_audio_hook`, and only Husk's own app launcher sets
    that hook (`tl_audio_install()`, before it starts any engine).
  - The loader calls `tl_unity_start` directly, so the hook was NULL and every block was dropped. No
    `audio: output running` line in any log.
  - Fix: the loader calls `tl_audio_install()` before `tl_unity_start`. FMOD's blocks then go to an
    AudioQueue (24 kHz doubled to 48 kHz by Husk).
- **Sound in videos**: AAC through AudioToolbox (`AacBackend` in `engine/android_media_vt.cpp`).
  - An AudioConverter decodes to interleaved 16-bit PCM. The AudioSpecificConfig goes in as an esds magic
    cookie, falling back to the bare config.
  - Audio tracks are listed by default on Apple platforms (still hidden on the host, where no backend
    decodes them).
- **IPA run 130** (badfedb: Husk's audio output installed, AAC for videos) built.
- **Run 130 on the device (2026-11-29): sound works** (the user: "had sound, and I think in the videos too").
  - `audio: output running, 48000 Hz, 2 channel(s)`: FMOD's output reaches the speaker.
  - The teaser's AAC track is listed and its codec configured, but it gets no input (0 frames). That is
    Unity's choice: `ConsumeInputBuffers` (+0xdf3e4c) skips an audio track's samples unless that track's
    decoder is enabled (+0x5c, set by `EnableAudioDecoding`, i.e. by the VideoPlayer's audio output mode).
    The game evidently plays this clip without its own sound. The AAC path stays in place for clips that
    use it.
  - ~22,000 frames, 18 quarter-second drops, footprint flat at 2.38-2.51 GB.

## M10: Mono games (planned, 2026-11-29)

- The user's priorities: logging and diagnostics stay (Mono and further Unity versions come next). The
  remaining ~2 MiB/min leak and the shadows are deferred.
- **The core problem:** Unity's Android player has Mono only for 32-bit ARMv7 (`Variations/mono/*/Libs/`
  has only `armeabi-v7a`). An iPhone runs only arm64, so the Android Mono player cannot be used.
- **The plan:**
  - The game's own **Windows x64 Mono runtime** (`MonoBleedingEdge/EmbedRuntime/mono-2.0-bdwgc.dll`)
    runs under FEX, the same way GameAssembly.dll does. Mono's JIT emits x64 code at run time, and FEX
    translates it.
  - The arm64 **il2cpp** libunity stays. A new layer answers its 234 `il2cpp_*` imports from Mono's
    embedding API (`mono_*`), and the bridge would point at that layer instead of GameAssembly's exports.
    This works because libunity asks for object layout through the API
    (`il2cpp_array_object_header_size`, `il2cpp_offset_of_array_length_in_array_object_header`,
    `il2cpp_class_get_userdata_offset`, ...). The icall names are the same, because a Mono build's
    UnityEngine*.dll carry the same InternalCalls.
- **To check first:**
  - Whether FEX on iOS handles code that a guest generates (Mono writes and runs RWX pages; self-modifying
    code invalidation).
  - Where libunity reads il2cpp structures directly instead of through the API.
  - How il2cpp-only concepts (MethodInfo with invoker pointers, Il2CppClass fields) map to Mono.
- **Needs:** a Mono test game from the user (with `<Game>_Data/Managed/Assembly-CSharp.dll` and
  `MonoBleedingEdge/`), its Unity version, and Unity's Android player (il2cpp arm64) for that version.
- **M10a (2026-11-29): the game's Mono runtime runs on the host through the mini Win32.**
  - Test game: Town of Temptation v0.16 (the user offered five; this is the smallest, 207 MB zip). Unity
    **2019.2.15f1** (changeset dcb72c2e9334), Mono x64, URP/LWRP 2D. Game files stay in the scratchpad.
    Unity's Android player 2019.2.15f1 (il2cpp arm64) came from Unity's download server: libunity asks
    for 202 `il2cpp_*` functions.
  - `tools/mono_probe` (`ub-mono-probe`, x86-64 host only) loads `mono-2.0-bdwgc.dll` (313 imports),
    runs DllMain, then calls `mono_set_dirs`, `mono_jit_init_version` and
    `mono_domain_assembly_open(Assembly-CSharp)` (1,192 types). Through `mono_runtime_invoke` it ran
    `Environment.ProcessorCount` (4) and `String.Concat` ("Hello from Mono under the mini Win32").
    No unimplemented import was called.
  - Win32 additions:
    - `GetFileAttributesW`, `GetModuleHandleA`, `SetErrorMode`;
    - `FileTimeToSystemTime`, `SystemTimeToFileTime`, `SystemTimeToTzSpecificLocalTime` and its inverse
      (local time = UTC);
    - `GetFileInformationByHandleEx(FileBasicInfo)`, `OpenThread`;
    - `Add/RemoveVectoredExceptionHandler`, called before the frame-based search;
    - a real guest environment (`Get/SetEnvironmentVariableW`, `GetEnvironmentStringsW`,
      `Win32::SetGuestEnvironment`).
  - **TLS in the TEB**, as on Windows: slots 0-63 at TEB+0x1480 and expansion slots through TEB+0x1780.
    Mono's JIT inlines `mov rax, gs:[0x1480 + 8 * slot]`, and our values used to live only in host
    thread_locals. The TEB is noted per thread: `InitTeb`, and the device's `GuestThread::Create` (its
    TEB page is 16 KiB). `kTebSize` is now 0x2000.
  - On x86-64 hosts, `PAGE_EXECUTE*` pages are executable, because Mono runs its JIT output natively
    there. The device is unchanged: FEX translates from readable memory.
  - `MONO_DEBUG=explicit-null-checks`: JIT code checks for null itself, so a null dereference needs no
    hardware fault. No guest fault reaches the Win32 SEH yet, on either path.
  - Next:
    - Mono under FEX on the device: Mono writes its code at run time, and FEX must notice code that it
      writes or patches later.
    - The il2cpp-over-Mono layer for libunity's 202 `il2cpp_*` functions.
- **IPA run 131** (8d52b63: TLS slots in the TEB, Win32 additions for Mono) built. Snapshot! should behave as in run 130; to be confirmed on the device.
- **Run 131 on the device (2026-11-29): Snapshot! still runs** (the user), with TLS slots in the TEB.
- **M10b research: how libunity 2019.2 (il2cpp arm64) uses il2cpp** (its symbol file):
  - Unity's scripting layer (`scripting_*`, ~130 functions) calls nearly everything through the
    `il2cpp_*` function pointers: object class, unbox, string chars/length, class flags, instance size,
    method invoke. That is what makes an il2cpp-over-Mono layer feasible.
  - Inlined layout so far: `scripting_array_element_ptr` = array + 0x20 + index * size. Mono's array
    (vtable, sync, bounds, max_length, data) puts its data at 0x20 too. Mono's strings (length at +16,
    UTF-16 at +20) and reflection types (header + type pointer) also match il2cpp's.
  - **The one layout difference:** an object's first word is a MonoVTable*, not a class pointer. The
    plan is for the layer to hand out **vtables as class handles**. `obj->klass` read inline then equals
    the handle, the layer gets the MonoClass from `vtable->klass`, and gets back with
    `mono_class_vtable`. Any direct read of Il2CppClass fields would still break; to be found by testing.
  - **Icalls:** Mono calls them with the Win64 convention under FEX, so they need guest-callable thunks
    into libunity's arm64 functions (as `engine/icall_bridge` does for GameAssembly). The managed method's
    signature, from Mono, gives the argument kinds.
  - **Calls into managed code:** `il2cpp_runtime_invoke(method, obj, void** args, exc)` maps onto
    `mono_runtime_invoke` with the same argument convention.
- **M10c (2026-11-29): the il2cpp-over-Mono layer, `engine/mono_il2cpp.{h,cpp}`.**
  - It answers all 202 `il2cpp_*` names libunity 2019.2 asks for, from Mono's exports through a GuestCall
    (the same shape as `Il2cppBridge`).
  - Handles: Il2CppClass* is MonoClass*. Unity's Mono keeps the class userdata slot at
    `mono_class_get_userdata_offset` (232 here), and `il2cpp_class_get_userdata_offset` reports it. A
    MonoVTable* given as a class (an object's first word) is recognised by the domain at +16 and mapped to
    its class.
  - `il2cpp_init` starts the JIT (with `mono_set_dirs` and the assemblies path) and opens every assembly in
    Managed, because il2cpp has them all loaded and Unity lists them. Image names are given in il2cpp's
    form, "X.dll".
  - Monitor wait/pulse go through managed Monitor methods. Liveness (UnloadUnusedAssets) uses Mono's own,
    its callbacks routed through guest-callable stubs. Profiler, stack-frame and debugger functions are
    no-ops.
  - `ub-mono-probe <dll> <Managed> <MonoBleedingEdge> --shim` drives the layer as libunity would, against
    the game's real Mono runtime: **31 of 31 checks pass**. Covered:
    - 105 assemblies and 1,192 Assembly-CSharp classes;
    - UnityEngine.Object (m_CachedPtr at 16, size 24), class userdata, MonoBehaviour's parent;
    - Vector3 (a value type without references);
    - strings (UTF-8 in, UTF-16 out), int[] (data at +32), String.Concat;
    - boxing, StringBuilder (new, .ctor, instance calls), invoke_convert_args, gchandles;
    - a managed FormatException returned and formatted;
    - String.Empty static, type names, and a vtable used as a class.
  - Win32: `GetLocaleInfoA`.
  - Next: icall thunks. Mono calls libunity's icalls with the Win64 convention; argument kinds come from
    the managed signature.
- **M10d (2026-11-29): InternalCalls for Mono.**
  - `il2cpp_add_internal_call` in the layer keeps the registrations until `il2cpp_init` has opened the
    assemblies. Then each one gets a reverse thunk (`IcallBridge::Make`): its argument kinds come from the
    managed declaration via `Il2cppIntercept::DeriveSignature`, which runs on the layer's own il2cpp API.
    The thunk goes to `mono_add_internal_call`.
  - **Exceptions raised inside an icall.** il2cpp throws a C++ exception there. Mono's
    `mono_raise_exception` would unwind past the host frames. While a raiser is set
    (`IcallBridge::SetExceptionRaiser`, i.e. Mono mode), each thunk `setjmp`s around its native call.
    `il2cpp_raise_exception` inside one `longjmp`s back. The guest then leaves the stub through the
    existing resume path, as if the managed caller had called `mono_raise_exception(exc)` itself: the
    registers as at the call, and rsp at the return address. il2cpp mode is unchanged.
  - Host checks, now 36 of 36:
    - `Mathf.GammaToLinearSpace(float)` (a float argument and result, through the thunk);
    - `Mathf.ClosestPowerOfTwo(int)`;
    - an ArgumentException raised by the native function reaches the managed caller, and the thread
      makes further icalls normally;
    - an unknown icall is counted as absent;
    - `resolve_icall`.
- **M10e (2026-11-29): Unity 2019.2 data, first step.**
  - `engine/unity_file`: serialized formats **19-22** (was 22 only).
    - Formats 19-21 have a 20-byte header (metadata size, file size, version, data offset, all 32-bit
      big-endian) and 32-bit object offsets; format 20 has no type dependencies.
    - Rebuild writes each format back as it came.
  - Type trees for **2019.2** (Shader, Texture2D, BuildSettings) from UnityPy's database, chosen for
    "2019.2.*" by `TypeTree::TreesFor`.
  - Town of Temptation through `ub-shader-convert`: every file parses, and BuildSettings' graphics APIs are
    rewritten to [OpenGLES3]. Shaders still fail ("D3D11 blob unreadable"), because 2019's shader data
    differs:
    - one blob offset per platform (no segments) and 8-byte record-table entries (12 from 2019.3);
    - D3D11 subprogram records of version 201806140 (global and local keyword lists, then the code);
    - the parameters (vectors, matrices, textures, cbuffers, bindings) live in the shader's tree
      (`SerializedSubProgram`), not in a parameter record in the blob as from 2021.2.
  - Next: read and write 2019's shader format: GLES3 records of version 201806140, and
    SerializedSubProgram entries with the parameters from HLSLcc's reflection.
- **M10f (2026-11-29): shaders of Unity 2019.2 translated** (`engine/shader_gles3.cpp`).
  - **The 2019 format**, read from the game's D3D11 data and from Unity's own 2019.2 Android shaders
    (`unity default resources`, platform 9):
    - a subprogram record (version 201806140) is 2021's code record plus a local keyword list, followed
      by the source map, the bind channels (count, then pairs) and the parameter tables of a 2021.2+
      parameter record, without that record's version;
    - the shader's tree holds the same tables per subprogram (SerializedSubProgram);
    - for GLES3, the vertex record carries both stages (`#ifdef VERTEX`/`FRAGMENT`) and the fragment
      record is empty;
    - one blob offset and length per platform; 8-byte record-table entries before 2019.3.
  - **Code:**
    - The translation core is shared (`TranslateCore`: Unity's tables, HLSLcc, the GLSL program and its
      tables). The 2021+ path is unchanged around it.
    - For 2019, `Add2019Pass` pairs D3D11 vertex/pixel subprograms by global and local keywords and
      tier. It writes a GLES3 vertex record with the program and its tables, and an empty fragment record.
    - It adds tree entries with the tables (`$Globals` and UBOs as constant buffers, UBO bindings,
      textures) and extends the pass's name table with new names (`NameTable`).
    - Variants sharing D3D11 records (the three tiers) share the GLES3 records.
  - **Town of Temptation:** **2,044 GLES3 programs** over its four asset files (5 + 9 + 6 + 28 shaders).
    Only 7 PostProcessing debug programs (Histogram, LightMeter: UAVs/compute) are not translated, as
    before. UnityPy reads the converted files back: the GLES3 records (201806140, type 4), the vertex and
    fragment entries, and the tables.
  - All 6 host tests pass. Next: device integration of Mono mode (loader, the Mono DLL under FEX,
    Unity 2019.2's player).
- **M10g (2026-11-29): Mono mode on the device (first build).**
  - **App:** with no `Game/GameAssembly.dll` but `Game/MonoBleedingEdge/EmbedRuntime/mono-2.0-bdwgc.dll`,
    the probe loads that. The Unity player folder is `Documents/Unity-<version>` when it exists (the
    version from the globalgamemanagers header, e.g. `Unity-2019.2.15f1`), else `Unity`. Snapshot!'s
    2022.3 player and a 2019.2 player can stay side by side.
  - **Probe (`ub_il2cpp_probe_run`):** a Mono DLL is loaded and registered like GameAssembly (DllMain
    under FEX). Then:
    - `MONO_DEBUG=explicit-null-checks`;
    - `IcallBridge::Init`;
    - `MonoIl2cpp::Init` with `BridgeCall`, the runtime's callback stubs (`MonoIl2cpp::CallbacksFrom`) and
      the paths (Managed and MonoBleedingEdge as Windows paths);
    - `ub_il2cpp_symbol` answers from the layer once it is active.
  - **FEX and JIT code:** the mini Win32 notes VirtualAlloc reservations made executable
    (`Win32::ExecutableAllocation`). `QueryExecutableRange` reports them, so FEX translates the code
    Mono's JIT writes. Self-modifying code is not tracked. Mono patches only call sites, whose stale
    translations keep going through its trampolines: correct, if slower.
  - **PlayerPrefs:** the native PlayerPrefs replace the icalls in Mono mode too, with strings made by
    the layer (`PlayerPrefs::SetStringMaker`).
  - **libunity 2019.2.15f1:**
    - the D3D-conventions flag (GraphicsCaps.usesOpenGLTextureCoords) is stored at caps+0xdc in
      `gles::InitCaps`: +0x76f93c `orr w8, wzr, #1` becomes `mov w8, #0`;
    - the quality hook (2022.3.62f3 icall-table offsets) is installed only for that build;
    - the other 2022.3 patches (Swappy, video path) check their bytes and leave 2019.2 alone.
  - **Unity 2019.2.15f1 player for the user:** classes.dex, libmain.so, libunity.so and unity default
    resources from Unity's download (il2cpp arm64). It stays local, never in the repository.
- **IPA run 137** (87da643: Mono mode on the device; run 136 failed on a syntax slip in the loader) built.
- **Run 137 on the device (2026-11-29): the first Mono run gets far.**
  - The app takes the Mono path: `game: Unity 2019.2.15f1, Mono; player folder Unity-2019.2.15f1`, and
    loads mono-2.0-bdwgc.dll under FEX.
  - Unity 2019.2.15f1 starts (`Built from '2019.2/staging' branch ... Scripting Backend 'il2cpp'`), and
    the D3D-conventions patch for 2019.2 applies.
  - Shaders convert on the device: 1,899 + 49 + 64 + 32 + 190 GLES3 programs.
  - **Mono runs under FEX:** il2cpp_init starts the JIT and opens 104 assemblies. JIT code runs (Mono's
    class loading, System.Core).
  - EGL: Unity 2019 asks for GLES 3.2 and 3.1 first (refused by ANGLE), then gets 3.0 contexts and a
    window surface.
  - **It ended in a Mono assertion:** `mono_class_from_mono_type: implement me 0xffffffcd` (class.c:6603).
    Cause: `il2cpp_class_enum_basetype` returned a class where il2cpp returns the underlying *type*, so
    every enum icall parameter was classified from a class's bytes ("type 205") and handed to Mono as a
    type. Fixed.
  - **The thunk table was full** (2,048): Unity 2019.2 registers ~7,350 icalls. `IcallBridge::kMaxThunks`
    is now 12,288.
  - Host checks:
    - an enum's underlying type is I4;
    - QualitySettings.shadows (enum argument and result) goes through thunks;
    - **all 7,346 icall names** in libunity 2019.2 (`UB_ICALL_NAMES=<file>`) register: 7,336 bridged,
      15 not in the game's assemblies, 0 not bridgeable.
- **IPA run 138** (250fa09: enum base type, 12,288 icall thunks) built.
- **Run 138 on the device (2026-11-29): further.**
  - All icalls register: 9,798 with thunks, 22 absent, 0 not bridgeable. The GLES 3.0 context and surface
    are up.
  - It ended in `Assertion at threads.c:1788, condition 'internal' not met`, right after a new engine
    thread made its first call into the layer ("bridge thread: FEX thread heap ready").
  - Unity asks `il2cpp_thread_current()` whether a thread is attached before attaching it. il2cpp answers
    NULL; Mono's `mono_thread_current` asserts on a thread it does not know.
  - Fix: `il2cpp_thread_current` returns NULL when Mono has no current domain on the thread.
  - Host check with a real second thread: NULL while unattached; after `il2cpp_thread_attach` it is
    current and makes strings.
- **IPA run 139** (4dae509: il2cpp_thread_current on unattached threads) built.
- **Run 139 on the device (2026-11-30): Town of Temptation's loading screen** (the user: shown, but
  mirrored/flipped; a crash after it).
  - Unity 2019.2 with Mono under FEX rendered: 185 frames in 5 s, 24 threads.
  - **The crash:** a fatal Mach fault in FEX's JIT code, `stp x21, x0, [x25, #-16]!`, writing into a
    guard page (prot 0). x25 is FEX's call-ret stack (REG_CALLRET_SP), the return-address stack it keeps
    for guest call/ret. Mono's trampolines call without ever returning through ret, so the stack runs
    down into its guard page.
    - FEX's Windows frontends catch exactly this fault and reset the pointer
      (`CallRetStack::HandleAccessViolation`).
    - Now our Mach fault trampoline does the same:
      `AetherPS4::Fex::ResetCallRetStackOnFault(faultAddr, ctx)`. If the fault is in the current FEX
      thread's call-ret stack (or its guard pages), x25 is set back to base + size/4 and the same
      instruction runs again. This is logged at most four times.
  - **Orientation:** with the window drawn upper-left (2022.3's setting since run 108), 2019.2's frame
    was upside down. 2022.3 copies its back buffer to the window with a draw; 2019.2 evidently draws the
    frame to the window directly. With the 2019.2 patch, the window keeps GL's lower-left origin; render
    targets stay upper-left.
- **IPA run 140** (9e28d70: call-ret stack reset, 2019.2 window origin) built.
- **Run 140 on the device (2026-11-30): further again** (the user). The call-ret stack reset worked
  (4 resets logged); 434 frames in 30 s.
  - **The crash:** inside libunity, called by Mono through an icall thunk.
    - The function is `mecanim::CreateValueArrayMask` (+0x18dc20). It wrote to `x17` = its own code
      address (+0x18dc18) and incremented the instruction there (`b9400230` -> `b9400231`).
    - The code before it is a jump table: `add x18, x17, x15; mov x17, x19; br x18`. The case expects
      x17 = x19.
    - **Husk's x18 rewrite** (iOS clobbers x18, so every instruction naming it goes to a stub on a
      virtual x18) jumped for `br x18` **through x17**, overwriting the live value.
  - Fix (`scripts/fetch-husk.sh`): the `br x18` stub jumps through a register the instructions before the
    branch did not write (back to the previous branch, at most 16; x16 first, then x17, x15, ...). Here
    that is x16, and x17 keeps x19.
- **IPA run 141** (483bbd4: Husk br x18 scratch) built.
- **Run 141 on the device (2026-11-30): Town of Temptation is playable** (the user: "the game loaded past
  the loading screen, I could play"), with the images pink, at ~2 FPS. The Husk x18 fix held: no crash.
  - **2 FPS:** UnityMain at 100 % CPU. About 35 % is Mono's JIT code under FEX, the rest the cost of Win32
    calls:
    - `MachFault::NoteImport` formatted the import's name with snprintf on every call;
    - `Runtime::Dispatch` and `StubName` took a global mutex on every call;
    - the HLE transition itself.
  - **Changes:**
    - `NoteImport` keeps two string_views (the stub names are stable) and formats only for a fault report.
    - `bound_` is reserved for every stub the memory holds. `Dispatch`, `StubName` and `FunctionForStub`
      read it without the lock, up to an atomic count. This also fixes a latent dangling pointer:
      Dispatch held `&bound_[id]` past the lock while BindCallback could reallocate the vector.
    - **TlsGetValue/TlsSetValue of slots 0-63 run as guest code** in their stubs
      (`cmp ecx, 63; mov rax, gs:[rcx*8+0x1480]; ret`), falling through to the HLE call otherwise.
      `kStubSize` is now 64.
    - A per-import call counter. Every 2^21 calls on a thread, the 10 most called imports are logged
      (`UB_WIN32 most called imports: ...`), to see what else to take out of the host.
  - **Exceptions in the game's code** (`Message_Manager.init`, `Translator.translate`:
    IndexOutOfRange): the game reads `Language/german/*.txt` relative to the current directory, which on
    Windows is the game's folder.
    - The mini Win32 now has a guest current directory (`SetGuestCurrentDirectory`, `SetCurrentDirectoryW`,
      used by `GetCurrentDirectoryW`, `GetFullPathNameW` and relative paths in `HostPath`). Mono mode sets
      it to the game's folder.
  - Pink images: to look at with the next log (shader programs that fail to compile or are missing).
  - **Diagnostics for the pink images:** the release player logs no shader errors. The engine's
    `glCompileShader`/`glLinkProgram` are wrapped (dlsym). A shader that does not compile or a program
    that does not link is logged with ANGLE's info log, and for shaders the start of the GLSL source.
    At most 24 entries.
- **IPA run 143** (30eec09: cheaper Win32 calls, TLS as guest code, call counters, game folder as cwd, GLSL error log; run 142 cancelled by it) built.
- **Run 143 on the device (2026-11-30): 6 FPS** (from 2), images still pink, no GLSL compile/link errors
  logged.
  - UnityMain: 67 % translated x86 code. In a Mono game that is Mono's runtime and its Boehm GC too,
    not only the game's JIT code.
  - Most called imports (about 15 s): LeaveCriticalSection 17.5 M, EnterCriticalSection 14.3 M,
    TryEnterCriticalSection 3.3 M, HeapAlloc 3.1 M, HeapFree 3.0 M; then icall thunks and
    QueryPerformanceCounter.
  - The host benchmark (`UB_INVOKE_BENCH`) rules out `mono_runtime_invoke`: 100 invokes made 15 Win32
    calls. The sections are Boehm's allocation lock (one per managed allocation). The host also went
    through a global mutex and a `std::map` (SideTable) for each lock operation.
  - **CRITICAL_SECTION in guest memory, as on Windows:** OwningThread (+16) holds the owner's thread id
    (gs:[0x48]), RecursionCount (+12) its depth.
    - Enter takes a free or own section in its stub (lock cmpxchg) and calls the host only to wait.
    - Leave and TryEnter never call the host.
    - Host waiters poll: spin, then yield, then 20-100 µs sleeps.
    - SleepConditionVariableCS releases the section under the condition's host mutex and retakes it
      at its old depth; Wake* take that mutex, so no wake is lost.
  - Host: all 6 tests pass (including recursive sections in ubtest.dll). Through the shim test, no
    section call reaches the host any more; HeapAlloc/HeapFree lead now.
- **Pink images (run 143), analysed on the host:**
  - The textures are not the cause. The device's import (`ub-shader-convert --import`) on all of Town of
    Temptation's files, read back with UnityPy: every converted texture (DXT -> ETC2, BC7 -> RGBA32)
    decodes cleanly, with no magenta.
  - The shaders are the cause. Unity reported "Could not find video decode shader pass ... in shader
    Hidden/VideoDecode". That shader is one of ours (unity_builtin_extra, converted), so Unity had
    rejected it, as every converted 2019 shader (error shader: pink).
  - Compared with Unity's own 2019.2 Android shaders (`unity default resources`): their GLES3
    subprograms always come per tier, with m_ShaderHardwareTier 0, 1 and 2. The game's D3D11
    subprograms are compiled once for all tiers (tier 3, the tier count), and the converter copied that
    3 into the GLES3 entries.
  - **Fix:** a tier-3 D3D11 pair gives three GLES3 entries, for tiers 0, 1 and 2, sharing one record.
    Import version 17, so the device converts again.
  - Town of Temptation now: per file, (GLES3, tier 0/1/2) x 380 (unity_builtin_extra), x 3798
    (sharedassets1), x 64 (globalgamemanagers.assets). All 6 host tests pass.
- **Run 145 on the device:** 10-14 FPS on average (from 6, the guest-memory critical sections),
  sound works. The screen is still pink, with the same 13 "Could not find video decode shader pass"
  errors, so the tier fix alone was not the cause.
  - **Cause, found on the host:** each record table entry in the GLES3 blob was 12 bytes (offset,
    length, segment: 2019.3 and later), but Unity 2019.2 reads 8-byte entries (offset, length). The
    reader already knew this (the D3D11 records are read with 8-byte entries); the writer did not.
    Unity therefore found every converted record at the wrong place.
  - The records have now been compared, parsed, with Unity's own 2019.2 GLES3 records (GUI/Text
    Shader): same table, version 201806140, type 4, keywords, code, source map, empty bind channels,
    tables; empty fragment record of 68 bytes like Unity's.
  - **Fix:** 2019 shaders get 8-byte entries; import version 18. The per-tier entries stay (they match
    Unity's own files). All 6 host tests pass.
- **Run 146 on the device: images render** (the 8-byte record tables fixed the pink). About 12 FPS.
  Videos do not play yet (2019.2: "video: left on Unity's SurfaceTexture path"; the 2022.3 decoder
  patch does not apply).
  - UnityMain: up to 84 % in FEX-translated x86 code. In a Mono game that is the game's JIT code and
    Mono's own runtime (Boehm GC, marshalling). HeapAlloc/HeapFree run about 900k times each per
    log interval.
  - Ways to go faster, for the user to choose:
    1. **Native arm64 Mono:** the game's code is IL, which needs no x86 at all. Unity's Mono fork,
       built for arm64, would compile IL straight to arm64 (JIT memory from the same dual mapping
       FEX uses). The il2cpp-over-Mono layer stays; only its calls become direct.
    2. **il2cpp AOT on a computer:** run Unity 2019.2's il2cpp over the game's Managed DLLs, then
       build a native arm64 libil2cpp.so. Fastest, like a real Android build, but it needs a build
       step per game outside the iPhone.
    3. **Small steps under FEX:** a guest-side fast path for HeapAlloc/HeapFree; FEX's x86 memory
       ordering (TSO) relaxed for vectors/memcpy (an experiment, risky with threads).
- **M11 (2026-11-30): native Mono instead of FEX, step 1 (host).** The user chose way 1.
  - `scripts/build-mono-native.sh <dir>` builds Unity's Mono fork for this machine:
    Unity-Technologies/mono at the unity-2019.2-mbe commit 0014187 (2020-03-04), with Unity's bdwgc and
    libatomic_ops at the commits the tree pins. Only the runtime is built (`libmonobdwgc-2.0.so`); the
    game brings its own class libraries. Nothing of it goes into the repository. Checked from an empty
    folder: builds.
  - The layer has a native mode (`Config::native`):
    - host paths;
    - direct calls (`MonoIl2cpp::NativeCall`) and callbacks as they are (`NativeCallbacks`);
    - InternalCalls registered with `mono_add_internal_call` directly: no thunks, no derived
      signatures, no Win32;
    - an exception raised in an icall is Mono's own `mono_raise_exception`.
  - `ub-mono-probe <libmonobdwgc-2.0.so> <Managed> <MonoBleedingEdge> --shim` runs the layer's checks
    against it with Town of Temptation's Managed and MonoBleedingEdge: **all checks pass**:
    - 105 assemblies, 1,192 classes;
    - userdata offset 224 here (232 in the Windows DLL; the layer asks Mono for it);
    - icalls with float/int/enum arguments, an exception raised inside an icall, a second thread.
  - All 157 Mono functions the layer uses are exported by the native build.
  - 200,000 runtime_invoke calls in 10.9 ms (0.05 µs each).
  - All 6 host tests pass.
  - Next: arm64. The same build for aarch64 Linux (cross gcc), run under qemu-user, with JIT code
    written through a second, writable mapping as on iOS (patch to Mono's arm64 emitter).
- **M11, step 2 (host): arm64 Mono with JIT code through a writable alias, under qemu.**
  - `scripts/mono-patches/0001-jit-code-alias.patch`:
    - `mono_jit_set_code_region(rx, rw, size)` gives Mono's code manager a region; it hands out its
      chunks from there.
    - Every write into code memory goes through `mono_jit_w()`, which turns an address in the region
      into its writable alias. That covers the arm64 emitter (`arm_emit`, `arm_set_ins_bits`), so
      instruction patching too; thunk data words; the final copy of a method; switch tables; and
      clearing of chunks.
    - Code is emitted at its RX address (PC-relative branches stay right) and only stored through the
      alias.
  - `scripts/build-mono-native.sh <dir> [x64 | aarch64-linux | ios]` applies the patches.
    - aarch64-linux is a cross build with aarch64-linux-gnu-gcc.
    - ios is arm64 iPhoneOS with Xcode's clang, as Unity's own iOS runtime: pthread TLS, no
      sigaltstack, no shared handles, no executables, no COM.
    - x64 and aarch64-linux were checked from the script.
  - `ub-mono-native-probe` (CMake, x86-64 or aarch64 Linux; `cmake/aarch64-linux.cmake`):
    - `UB_JIT_ALIAS=1` maps a memfd twice: read-execute, which cannot be written, and read-write, like
      the iPhone's StikDebug region.
    - Under qemu-aarch64 with Town of Temptation's assemblies: **all layer checks pass, and 124 KiB of
      JIT code were written only through the alias**. A write it missed would fault on the RX mapping.
  - **Device (first build):**
    - `ub_il2cpp_probe_run` in engine mode, for a Mono game, first tries `libmonobdwgc-2.0.dylib` from
      the app's Frameworks.
    - It allocates a 128 MiB dual-mapped JIT region (StikDebug, as for FEX and Husk) and sets
      `MONO_DEBUG=explicit-null-checks`, with signal chaining on.
    - It changes to the game's folder and binds the layer natively.
    - Without the dylib (or with `UB_MONO_FEX`) it takes the FEX path as before.
  - CI "Probe IPA" builds Mono for iOS (cached by the script and patches) and puts it in Frameworks.
    The step may fail without failing the IPA; logs go to `logs/mono-ios`.
  - Known risk: libunity's icalls follow Android's AAPCS64, but Mono's iOS JIT calls them with
    Apple's convention. The two differ only for arguments passed on the stack (after 8 integer or 8
    float arguments), which Apple packs by size.
- **M11, step 3: the calling convention for libunity's InternalCalls, and the iOS build in CI.**
  - **The problem:** on iOS, Mono's arm64 JIT uses Apple's convention, which packs arguments on the
    stack by their size. libunity is an Android library (AAPCS64: 8-byte slots).
    - The game's Unity assemblies have **48 InternalCalls with more than 8 arguments**
      (`UB_WIDE_ICALLS`); among them `TextGenerator.Populate_Internal_Injected` (23 arguments, UI text),
      `CommandBuffer.GetTemporaryRT` and `Graphics.Internal_DrawMesh_Injected`.
  - **The fix, `scripts/mono-patches/0002-icall-aapcs.patch`:**
    - `mono_add_internal_call_aapcs` registers and marks the function.
    - Only the native call inside the managed-to-native wrapper is then laid out per AAPCS64
      (`MONO_CALL_FASTCALL` on that call's signature; `CallInfo.apple_abi` per call instead of the
      global `ios_abi`). A first version marked the wrapper's own signature, so its managed callers
      no longer matched its prologue.
    - The layer registers libunity's icalls with it on aarch64.
  - **Test** (`ub-mono-native-probe`, qemu-aarch64; `MONO_ARM64_APPLE_ABI=1` forces Apple's layout on
    Linux): a stand-in for `TextGenerator.Populate_Internal_Injected` checks all 23 values.
    - Passes with AAPCS64.
    - Passes with Apple's layout and the mark.
    - **Fails** with Apple's layout without the mark (`UB_MONO_NO_AAPCS`): values from the 10th
      argument on are wrong. The test catches the problem, and the patch fixes it.
  - **iOS build in CI, step by step:**
    - configure's cross-compile answers as in Unity's build.pl;
    - gnu99, and Mono's old libgc skipped (Xcode 26's clang rejects its K&R C);
    - only the `libmonobdwgc-2.0.la` target;
    - `OBJC_OLD_DISPATCH_PROTOTYPES` for `mono-threads-mach-helper.c`.
- **M11, step 4: Unity's Mono for arm64 iOS builds in CI (IPA run 159).**
  - **Fixes on the way**, each from a CI log:
    - configure's cross answers;
    - gnu99;
    - Mono's old libgc and its runtime variant left out (only `libmonoruntimebdwgc.la` and
      `libmonobdwgc-2.0.la`);
    - typed `objc_msgSend`/`objc_msgSendSuper` and `objc_super.super_class` (patch 0003);
    - no getentropy, fork, exec or system;
    - Unity's iOS defines (`HOST_IOS`, `DISABLE_PROCESS_HANDLING`, `DISABLE_POLICY_EVIDENCE`; not
      MONOTOUCH).
  - **The result:** `libmonobdwgc-2.0.dylib`, 4.4 MB, 1,104 exported `mono_*` functions including
    `mono_jit_set_code_region` and `mono_add_internal_call_aapcs`. It is in the IPA's Frameworks,
    ad-hoc signed like ANGLE.
    - It links only CoreFoundation, Foundation, libSystem, libiconv and libobjc. Its 321 undefined
      symbols are all from those (checked by name: libc, pthread, mach, CF, objc, CommonCrypto MD5/SHA1).
  - The aarch64-linux build from the same script passes the layer's checks under qemu, including the
    23-argument icall with Apple's layout forced.
  - The device loads it from `<app>/Frameworks/libmonobdwgc-2.0.dylib` (`_NSGetExecutablePath`). The
    probe.log then shows "Mono: native arm64 Mono, JIT code executed at ..., written at ...". Without it,
    or with `UB_MONO_FEX`, it uses FEX as before.
- **Run 159 on the device: Town of Temptation on the native arm64 Mono.** The first texts ran at 60 FPS,
  then the frame rate settled at 30.
  - The log shows the native path ("native arm64 Mono, JIT code executed at 0x126ec4000, written at
    0x12eec4000 (128 MiB, 614 ms)"), with 9,820 icalls registered and no FEX at all.
  - UnityMain mostly waits now (wait<-libunity+0x197930 60-67 %); JIT code is 9-12 %, libunity 8-10 %.
    The GL worker waits in QuartzCore for the next drawable (80-90 %). CPU is no longer the limit.
  - **The cause of the 30 FPS:** the game's quality level 5 ("Ultra", read from globalgamemanagers on the
    host) has `vSyncCount 2`, so every second vblank, 30 FPS at 60 Hz. Unity on Android passes it on as
    `eglSwapInterval(2)`. (Medium/High/Very High have 1; Ultra also has shadows 2 and 4 pixel lights.)
  - **Fix:** the loader interposes `eglSwapInterval` (import and dlsym) and takes any interval above 1
    as 1, logging the first ones.
  - Memory: footprint 561 MiB, then 2,444 MiB once the game had loaded its scene, then steady (2,465 MiB).
- **Run 160 on the device:** still about 30 FPS, falling the longer it runs. The `eglSwapInterval` clamp
  never fired: Unity 2019.2 did not ask for an interval above 1.
  - The game itself asks for 60: its `FPS_Limit.Start` (Assembly-CSharp IL, read on the host with dncil)
    sets `vSyncCount = 0` and `targetFrameRate = 60` (300 in its other branch).
  - UnityMain waits 65-80 % (libunity+0x197930), the GL worker waits 80 % in QuartzCore, i.e. for the
    next drawable. The CPU is not the limit; the GPU, or the display path, is. Falling over time suggests
    thermal throttling.
  - **Measurement, next build:**
    - `app/Sources/gpu_timing.m` hooks `-[MTLCommandBuffer commit]` of the device's command buffer
      classes (ANGLE has no GL timer queries) and sums each buffer's GPU interval.
    - Each profile round then logs "gpu: FPS, GPU busy %, ms a frame, command buffers a frame, longest
      buffer, thermal state" (NSProcessInfo.thermalState).
- **Run 161 on the device: GPU-bound, measured.**
  - "gpu: 43.8 FPS, GPU busy 60 % (13.7 ms a frame)", then "35.7 FPS, busy 100 % (27.9 ms)", then
    "30.4 FPS, busy 100 % (32.9 ms), longest buffer 68 ms; thermal serious".
  - Command buffers: -[AGXG15FamilyCommandBuffer commit], 4-6.5 a frame. Memory: 2.5 GB.
  - **From the game data (host):** five cameras, all HDR with MSAA allowed. One renders into
    "Call-System", a 2560x1600 render texture with 4x MSAA. Quality "Ultra".
  - **Change (layer, native and FEX Mono):**
    - Every 3 s, on the engine's main thread inside a runtime_invoke, Unity's own API turns off:
      - allowHDR/allowMSAA of every camera (`Camera.allCameras`);
      - MSAA of every render texture with antiAliasing > 1 (`Resources.FindObjectsOfTypeAll`,
        `Release`, `antiAliasing = 1`);
      - `m_MSAA`/`m_SupportsHDR` of the render pipeline asset.
    - The main thread is the one that called il2cpp_init.
    - It logs "UB_MONO GPU load: ..." when something was changed. `UB_GPU_DESKTOP` keeps the game's
      settings.
    - On the host (no libunity) the calls end in caught exceptions; the layer's checks pass.
