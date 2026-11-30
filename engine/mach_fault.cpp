// SPDX-License-Identifier: GPL-3.0-or-later
// Hardware faults on guest threads (iPhone): see mach_fault.h.
//
// Under StikDebug the debugger holds the TASK-level Mach exception port and tells debugserver to
// IGNORE EXC_BAD_ACCESS/EXC_BAD_INSTRUCTION (QSetIgnoredExceptions, see third_party/madeira). A
// hardware fault therefore reaches no handler -- the FEX port registers none -- and never becomes a
// BSD signal: FEXCore's own fixup never runs and the process vanishes without a trace.
//
// The faults il2cpp hits are FEX translating x86 unaligned atomic / load-acquire accesses (packed
// metadata structs: 8-byte fields on 4-byte offsets) into ARM64 load-acquire/store-release, which
// the CPU rejects when unaligned (EXC_ARM_DA_ALIGN). FEXCore handles exactly this in
// HandleGuestSignal: for a BUS_ADRALN fault inside its code buffer it backpatches the JIT'd
// instruction to a plain access (so that site never faults again) and says where to resume. That
// path reads the FAULTING thread's thread-local FEX state, so it must run on that thread, not on
// the thread servicing the Mach message.
//
// So: every host thread that runs guest code registers a THREAD-level port (consulted before the
// task port, so debugserver's BRK/JIT handling is untouched; EXC_BREAKPOINT is never claimed) and
// gets a slot of its own -- saved context, trampoline stack, breadcrumb. The service thread saves
// the faulting state (GPRs and NEON) into the slot and redirects the thread onto Trampoline(slot)
// on the slot's stack. The trampoline lets FEX fix up the fault; to resume, it touches kResumeMagic
// (in __PAGEZERO), and that second fault makes the service thread load the fixed-up state back into
// the thread with thread_set_state. (setcontext() cannot do it: on Apple arm64 the ucontext functions
// are stubs that fail with ENOTSUP -- device-confirmed.) A fault FEX cannot fix gets a report of the
// guest RIP, guest registers, exact faulting ARM64 words and last Win32 import, then _exit.
//
// Fixups are serialised and remembered per site: when two threads fault on the same instruction,
// the second finds it already patched and simply re-runs it, instead of handing FEX an instruction
// it no longer recognises.
#include "engine/mach_fault.h"

#if defined(__APPLE__)
#include "core/fex/fex_guest_engine.h"

#include <atomic>

#include <csignal>
#include <dlfcn.h>
#include <os/proc.h>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 1  // Darwin <ucontext.h> hard-errors on its deprecated declarations without this
#endif
#include <ucontext.h>    // ucontext_t / _STRUCT_MCONTEXT64, to drive FEX's fault fixup
#include <mach/mach.h>
#include <mach/arm/thread_status.h>

namespace UnityBridge::MachFault {
namespace {

constexpr size_t kStackSize = 256 * 1024;     // trampoline stack per thread, safe on a stack overflow
constexpr size_t kMaxThreads = 256;
constexpr size_t kMaxFixedSites = 4096;
constexpr uintptr_t kResumeMagic = 0xfe5c0;   // in __PAGEZERO (< 4 GiB): never mapped, touching it faults
constexpr exception_mask_t kMask = EXC_MASK_BAD_ACCESS | EXC_MASK_BAD_INSTRUCTION | EXC_MASK_ARITHMETIC;

struct Slot {
  mach_port_t thread = MACH_PORT_NULL;  // our send right to the thread; also the lookup key
  uint8_t* stack = nullptr;
  _STRUCT_MCONTEXT64 mc {};             // state at the fault, fixed up in place by FEX
  uint64_t faultAddr = 0, hostPc = 0, code = 0;
  int type = 0;
  volatile sig_atomic_t resumeReady = 0;   // the trampoline's next fault is the resume request
  volatile sig_atomic_t inTrampoline = 0;  // a fault inside the trampoline itself goes to the report
  uint64_t lastPc = 0;                     // the previous fault's host pc on this thread
  unsigned repeats = 0;                    // how many faults in a row were at lastPc
};

struct FixedSite {
  uint64_t pc;
  int64_t adjustment;  // resume pc - fault pc, as FEX returned it
};

mach_port_t g_port = MACH_PORT_NULL;
uintptr_t g_imageBase = 0, g_imageEnd = 0;
std::mutex g_slotsMutex;  // registration vs. the service thread's lookup
Slot g_slots[kMaxThreads];
std::mutex g_fixMutex;    // serialises FEX fixups and the site table
FixedSite g_fixed[kMaxFixedSites];
size_t g_fixedCount = 0;
volatile sig_atomic_t g_inFatal = 0;
Slot* volatile g_reporter = nullptr;  // the thread writing the fault report
// The last Win32 import this thread called: views of the runtime's stub names (stable), formatted only
// for a report (M10: this runs on every import call, millions under Mono).
thread_local std::string_view t_lastDll, t_lastName;

void WriteStr(const char* s) {
  if (s) { ssize_t n = write(2, s, std::strlen(s)); (void)n; }
}

// Husk's loader, when linked in (the probe app): names addresses inside the Android libraries it
// loaded, which dladdr does not know.
extern "C" const char* tl_ld_symbol_at(const void* addr, const char** lib_name, const void** sym_addr)
    __attribute__((weak_import));

// "addr = image!symbol+offset" for a host address: the app and system images through dladdr, the
// Android libraries through Husk's loader.
void DescribeAddress(const char* what, uint64_t addr, const char* tag = "UB_FAULT") {
  char buf[512];
  Dl_info info {};
  if (addr && dladdr(reinterpret_cast<void*>(addr), &info) && info.dli_fname) {
    const char* image = std::strrchr(info.dli_fname, '/');
    image = image ? image + 1 : info.dli_fname;
    const uint64_t base = reinterpret_cast<uint64_t>(info.dli_saddr ? info.dli_saddr : info.dli_fbase);
    std::snprintf(buf, sizeof(buf), "%s %s %#llx = %s!%s+%#llx (image +%#llx)\n", tag, what,
                  static_cast<unsigned long long>(addr), image, info.dli_sname ? info.dli_sname : "?",
                  static_cast<unsigned long long>(addr - base),
                  static_cast<unsigned long long>(addr - reinterpret_cast<uint64_t>(info.dli_fbase)));
    WriteStr(buf);
    return;
  }
  if (addr && tl_ld_symbol_at) {
    const char* lib = nullptr;
    const void* symAddr = nullptr;
    const char* sym = tl_ld_symbol_at(reinterpret_cast<const void*>(addr), &lib, &symAddr);
    if (lib) {
      std::snprintf(buf, sizeof(buf), "%s %s %#llx = %s!%s+%#llx\n", tag, what, static_cast<unsigned long long>(addr),
                    lib, sym ? sym : "?",
                    static_cast<unsigned long long>(addr - reinterpret_cast<uint64_t>(symAddr)));
      WriteStr(buf);
      return;
    }
  }
  std::snprintf(buf, sizeof(buf), "%s %s %#llx (no image)\n", tag, what, static_cast<unsigned long long>(addr));
  WriteStr(buf);
}

// The faulting thread's registers and its frame-pointer chain. Memory is read with
// vm_read_overwrite, so a broken frame ends the walk instead of faulting inside the report.
void DumpHostState(const _STRUCT_MCONTEXT64& mc) {
  char buf[256];
  for (int i = 0; i < 29; i += 4) {
    int n = std::snprintf(buf, sizeof(buf), "UB_FAULT ");
    for (int k = i; k < i + 4 && k < 29; ++k)
      n += std::snprintf(buf + n, sizeof(buf) - n, " x%-2d=%016llx", k, static_cast<unsigned long long>(mc.__ss.__x[k]));
    std::snprintf(buf + n, sizeof(buf) - n, "\n");
    WriteStr(buf);
  }
  const uint64_t fp = (uint64_t)(arm_thread_state64_get_fp(mc.__ss)), lr = (uint64_t)(arm_thread_state64_get_lr(mc.__ss)),
                 sp = (uint64_t)(arm_thread_state64_get_sp(mc.__ss)), pc = (uint64_t)(arm_thread_state64_get_pc(mc.__ss));
  std::snprintf(buf, sizeof(buf), "UB_FAULT  fp=%016llx lr=%016llx sp=%016llx pc=%016llx\n",
                static_cast<unsigned long long>(fp), static_cast<unsigned long long>(lr),
                static_cast<unsigned long long>(sp), static_cast<unsigned long long>(pc));
  WriteStr(buf);
  DescribeAddress("pc", pc & 0x0000ffffffffffffull);
  DescribeAddress("lr", lr & 0x0000ffffffffffffull);
  uint64_t frame = fp;
  for (int depth = 0; depth < 24 && frame && !(frame & 7); ++depth) {
    uint64_t pair[2] = {};
    vm_size_t got = 0;
    if (vm_read_overwrite(mach_task_self(), static_cast<vm_address_t>(frame), sizeof(pair),
                          reinterpret_cast<vm_address_t>(pair), &got) != KERN_SUCCESS || got != sizeof(pair))
      break;
    const uint64_t ret = pair[1] & 0x0000ffffffffffffull;  // strip a pointer-authentication signature
    if (!ret) break;
    char what[16];
    std::snprintf(what, sizeof(what), "#%d", depth);
    DescribeAddress(what, ret);
    if (pair[0] <= frame) break;  // frames grow upward; anything else is not a chain
    frame = pair[0];
  }
}

void DumpAddressSpace(const char* tag);

void DumpMemoryImpl(const char* tag) {
  char buf[256];
  task_vm_info_data_t vm {};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  const bool haveVm = task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm), &count) == KERN_SUCCESS;
  std::snprintf(buf, sizeof(buf), "%s memory: footprint %llu MiB, iOS grants %llu MiB more, address space %llu MiB mapped\n", tag,
                haveVm ? static_cast<unsigned long long>(vm.phys_footprint >> 20) : 0ull,
                static_cast<unsigned long long>(os_proc_available_memory() >> 20),
                haveVm ? static_cast<unsigned long long>(vm.virtual_size >> 20) : 0ull);
  WriteStr(buf);
  // The largest map entries (submaps descended), by size, with VM tag (malloc, Unity's own mmaps, ...).
  struct Big { uint64_t addr, size; unsigned tag; int prot; } top[8] {};
  vm_address_t address = 0;
  natural_t depth = 0;
  for (int guard = 0; guard < 200000; ++guard) {
    vm_size_t size = 0;
    vm_region_submap_info_data_64_t info {};
    mach_msg_type_number_t n = VM_REGION_SUBMAP_INFO_COUNT_64;
    if (vm_region_recurse_64(mach_task_self(), &address, &size, &depth, reinterpret_cast<vm_region_recurse_info_t>(&info),
                             &n) != KERN_SUCCESS)
      break;
    if (info.is_submap) { ++depth; continue; }
    const Big entry {address, size, info.user_tag, info.protection};
    for (int i = 0; i < 8; ++i) {
      if (entry.size > top[i].size) {
        for (int k = 7; k > i; --k) top[k] = top[k - 1];
        top[i] = entry;
        break;
      }
    }
    address += size;
  }
  for (const auto& b : top) {
    if (!b.size) break;
    std::snprintf(buf, sizeof(buf), "%s   %#llx +%llu MiB tag %u prot %d\n", tag, static_cast<unsigned long long>(b.addr),
                  static_cast<unsigned long long>(b.size >> 20), b.tag, b.prot);
    WriteStr(buf);
  }
  DumpAddressSpace(tag);
}

// Where the address space goes: the top-level map entries below the first kernel-reserved one
// (an app without the extended-virtual-addressing entitlement ends there), summed by VM tag (0:
// plain mmap/vm_allocate, 1-11: malloc zones, 30: stacks, ...) and by "reserved only" (no access),
// and the free gaps between them: the largest gap is the biggest mmap that can still succeed.
void DumpAddressSpace(const char* tag) {
  char buf[256];
  struct TagSum { unsigned tag; uint64_t bytes, dirty; } sums[16] {};
  uint64_t reservedOnly = 0, used = 0, freeTotal = 0, gapMax = 0, gapAt = 0, ceiling = 0, prevEnd = 0;
  int gaps512 = 0;
  vm_address_t address = 0x100000000;  // above __PAGEZERO
  prevEnd = address;
  for (int guard = 0; guard < 200000; ++guard) {
    vm_size_t size = 0;
    vm_region_extended_info_data_t info {};
    mach_msg_type_number_t n = VM_REGION_EXTENDED_INFO_COUNT;
    mach_port_t object = MACH_PORT_NULL;
    if (vm_region_64(mach_task_self(), &address, &size, VM_REGION_EXTENDED_INFO, reinterpret_cast<vm_region_info_t>(&info),
                     &n, &object) != KERN_SUCCESS)
      break;
    // The kernel's reserved ranges past the app's limit are untagged, inaccessible and >= 1 GiB.
    if (address >= 0xfc0000000ull && info.protection == 0) { ceiling = address; break; }
    if (address > prevEnd) {
      const uint64_t gap = address - prevEnd;
      freeTotal += gap;
      if (gap >= (512ull << 20)) ++gaps512;
      if (gap > gapMax) { gapMax = gap; gapAt = prevEnd; }
    }
    used += size;
    if (info.protection == 0) reservedOnly += size;
    // Dirty and compressed pages: what counts against the app's memory limit (M8: run 119 was ended
    // after 20 minutes with the footprint near it).
    const uint64_t dirty = (static_cast<uint64_t>(info.pages_dirtied) + info.pages_swapped_out) * vm_page_size;
    for (auto& s : sums) {
      if (s.bytes == 0 || s.tag == info.user_tag) { s.tag = info.user_tag; s.bytes += size; s.dirty += dirty; break; }
    }
    prevEnd = address + size;
    address += size;
  }
  // The real end of the app's address space (below the kernel's reserved ranges for an app without
  // the extended-virtual-addressing entitlement): the space above the last mapping counts as free.
  task_vm_info_data_t vm {};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm), &count) == KERN_SUCCESS &&
      count >= TASK_VM_INFO_COUNT && vm.max_address > prevEnd) {
    const uint64_t tail = vm.max_address - prevEnd;
    freeTotal += tail;
    if (tail >= (512ull << 20)) ++gaps512;
    if (tail > gapMax) { gapMax = tail; gapAt = prevEnd; }
    ceiling = vm.max_address;
  }
  if (!ceiling) ceiling = prevEnd;
  std::snprintf(buf, sizeof(buf),
                "%s address space up to %#llx: %llu MiB mapped (%llu MiB reserved, no access), %llu MiB free; "
                "largest gap %llu MiB at %#llx, %d gaps of 512 MiB or more\n",
                tag, static_cast<unsigned long long>(ceiling), static_cast<unsigned long long>(used >> 20),
                static_cast<unsigned long long>(reservedOnly >> 20), static_cast<unsigned long long>(freeTotal >> 20),
                static_cast<unsigned long long>(gapMax >> 20), static_cast<unsigned long long>(gapAt), gaps512);
  WriteStr(buf);
  // The tags, biggest first (a selection sort over at most 16).
  for (int k = 0; k < 6; ++k) {
    int best = -1;
    for (int i = 0; i < 16; ++i)
      if (sums[i].bytes && (best < 0 || sums[i].dirty > sums[best].dirty)) best = i;
    if (best < 0) break;
    std::snprintf(buf, sizeof(buf), "%s   tag %u: %llu MiB mapped, %llu MiB dirty or compressed\n", tag, sums[best].tag,
                  static_cast<unsigned long long>(sums[best].bytes >> 20), static_cast<unsigned long long>(sums[best].dirty >> 20));
    WriteStr(buf);
    sums[best].bytes = 0;
    sums[best].dirty = 0;
  }
}

#pragma pack(push, 4)
struct ExcRequest {  // EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES message (MIG mach_exception_raise)
  mach_msg_header_t Head;
  mach_msg_body_t msgh_body;
  mach_msg_port_descriptor_t thread;
  mach_msg_port_descriptor_t task;
  NDR_record_t NDR;
  exception_type_t exception;
  mach_msg_type_number_t codeCnt;
  int64_t code[2];
  uint8_t pad[64];  // room for the trailer the kernel appends on receive
};
struct ExcReply {
  mach_msg_header_t Head;
  NDR_record_t NDR;
  kern_return_t RetCode;
};
#pragma pack(pop)

// A fault nothing can fix: report it once, then exit. Any other thread that faults meanwhile parks,
// so it cannot end the process before the report is written.
[[noreturn]] void Report(Slot* slot) {
  if (__atomic_exchange_n(&g_inFatal, 1, __ATOMIC_SEQ_CST)) {
    for (;;) pause();
  }
  g_reporter = slot;
  uint64_t tid = 0;
  pthread_threadid_np(nullptr, &tid);
  char buf[4096];
  std::snprintf(buf, sizeof(buf),
                "\nUB_FAULT ==== FATAL MACH EXCEPTION type=%d code=%#llx fault_addr=%#llx host_pc=%#llx thread=%llu ====\n",
                slot->type, static_cast<unsigned long long>(slot->code),
                static_cast<unsigned long long>(slot->faultAddr), static_cast<unsigned long long>(slot->hostPc),
                static_cast<unsigned long long>(tid));
  WriteStr(buf);
  WriteStr("UB_FAULT last win32 import on this thread: ");
  {
    char imp[160];
    if (t_lastName.empty()) std::snprintf(imp, sizeof(imp), "(none yet)");
    else std::snprintf(imp, sizeof(imp), "%.*s!%.*s", static_cast<int>(t_lastDll.size()), t_lastDll.data(),
                       static_cast<int>(t_lastName.size()), t_lastName.data());
    WriteStr(imp);
  }
  WriteStr("\n");
  uint64_t rip = 0, syscallNo = 0;
  if (AetherPS4::Fex::BachataQueryGuestRipSyscall(&rip, &syscallNo)) {
    std::snprintf(buf, sizeof(buf), "UB_FAULT guest rip=%#llx rax(syscall)=%#llx\n",
                  static_cast<unsigned long long>(rip), static_cast<unsigned long long>(syscallNo));
    WriteStr(buf);
    if (g_imageBase && rip >= g_imageBase && rip < g_imageEnd) {
      std::snprintf(buf, sizeof(buf), "UB_FAULT   -> inside the main module at +%#llx\n",
                    static_cast<unsigned long long>(rip - g_imageBase));
      WriteStr(buf);
    }
  } else {
    WriteStr("UB_FAULT no active FEX guest thread at the fault\n");
  }
  uint64_t rsp = 0;
  if (AetherPS4::Fex::BachataDumpGuestRegisters(buf, sizeof(buf), &rsp)) { WriteStr(buf); WriteStr("\n"); }
  DumpHostState(slot->mc);
  DumpMemoryImpl("UB_FAULT");
  // The host PC from the Mach message is exact (the guest RIP is only the last checkpoint); the
  // words around it also show whether the fault is inside a live JIT buffer.
  if (slot->hostPc &&
      AetherPS4::Fex::BachataDumpHostCodeWords(reinterpret_cast<void*>(slot->hostPc), buf, sizeof(buf))) {
    WriteStr(buf);
    WriteStr("\n");
  }
  if (slot->faultAddr &&
      AetherPS4::Fex::BachataDescribeHostFaultAddress(reinterpret_cast<void*>(slot->faultAddr), buf, sizeof(buf))) {
    WriteStr(buf);
    WriteStr("\n");
  }
  // Which mapping holds the fault address (run 83: a write to 0x12b366000, code 2 = protection, that no
  // traced mmap named): its range, protections and VM tag.
  if (slot->faultAddr) {
    vm_address_t start = static_cast<vm_address_t>(slot->faultAddr);
    vm_size_t size = 0;
    natural_t depth = 0;
    vm_region_submap_info_data_64_t info {};
    mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
    if (vm_region_recurse_64(mach_task_self(), &start, &size, &depth, reinterpret_cast<vm_region_recurse_info_t>(&info),
                             &count) == KERN_SUCCESS) {
      std::snprintf(buf, sizeof(buf), "UB_FAULT fault address in region %#llx-%#llx prot %d max %d tag %u%s\n",
                    static_cast<unsigned long long>(start), static_cast<unsigned long long>(start + size), info.protection,
                    info.max_protection, info.user_tag, start > slot->faultAddr ? " (no region contains it; next one shown)" : "");
      WriteStr(buf);
    }
  }
  WriteStr("UB_FAULT ==== end of fault report; exiting ====\n");
  _exit(70);
}

// Runs ON the faulting thread (so FEX's thread-local state is live), on the slot's stack.
[[noreturn]] void Trampoline(Slot* slot) {
  if (g_inFatal) {
    if (slot == g_reporter) {  // faulted again while writing the report: end it here
      WriteStr("\nUB_FAULT (a second fault cut the report short)\n");
      _exit(70);
    }
    for (;;) pause();  // another thread is writing its report
  }
  if (slot->inTrampoline) Report(slot);  // a fault inside the fixup itself
  slot->inTrampoline = 1;

  auto& ss = slot->mc.__ss;
  const auto pc = (uint64_t)(arm_thread_state64_get_pc(ss));  // uint64 (arm64) or void* (arm64e)
  // A fixed-up site does not fault again. One that keeps faulting was not an access FEX's fixup
  // removes (run 80: UnityMain spun on one JIT pc for minutes, a black screen and no report): after
  // 16 in a row it gets the report instead of another resume.
  slot->repeats = pc == slot->lastPc ? slot->repeats + 1 : 0;
  slot->lastPc = pc;
  if (slot->repeats >= 16) {
    char note[160];
    std::snprintf(note, sizeof(note), "\nUB_FAULT the same pc %#llx faulted %u times in a row: a fault loop, not a fixable access\n",
                  static_cast<unsigned long long>(pc), slot->repeats + 1);
    WriteStr(note);
    Report(slot);
  }
  bool fixed = false;
  {
    // M10: FEX's call-ret stack run into its guard page (Mono's trampolines call without returning):
    // reset it and run the same instruction again.
    ucontext_t cuc {};
    cuc.uc_mcontext = &slot->mc;
    cuc.uc_mcsize = sizeof(slot->mc);
    if (AetherPS4::Fex::ResetCallRetStackOnFault(slot->faultAddr, &cuc)) {
      fixed = true;
      static std::atomic<int> resets {0};
      if (resets.fetch_add(1) < 4) WriteStr("UB_FAULT call-ret stack ran into its guard page: reset (FEX's own remedy)\n");
      slot->repeats = 0;
      slot->lastPc = 0;
    }
  }
  if (!fixed) {
    std::lock_guard lock {g_fixMutex};
    for (size_t i = 0; i < g_fixedCount; ++i) {
      // Patched already by another thread that faulted on the same instruction: FEX re-runs the
      // rewritten code rather than emulating it (adjustment <= 0), so do the same here.
      if (g_fixed[i].pc == pc && g_fixed[i].adjustment <= 0) {
        arm_thread_state64_set_pc_fptr(ss, reinterpret_cast<void*>(pc + g_fixed[i].adjustment));
        fixed = true;
        break;
      }
    }
    if (!fixed) {
      siginfo_t si {};
      si.si_signo = SIGBUS;
      si.si_code = BUS_ADRALN;
      si.si_addr = reinterpret_cast<void*>(slot->faultAddr);
      ucontext_t uc {};
      uc.uc_mcontext = &slot->mc;
      uc.uc_mcsize = sizeof(slot->mc);
      if (AetherPS4::Fex::HandleGuestSignal(SIGBUS, &si, &uc)) {
        fixed = true;
        const auto resumePc = (uint64_t)(arm_thread_state64_get_pc(ss));
        if (g_fixedCount < kMaxFixedSites) g_fixed[g_fixedCount++] = {pc, static_cast<int64_t>(resumePc - pc)};
      }
    }
  }
  if (!fixed) Report(slot);
  // An access FEX emulated and stepped past (resume after pc) may fault again legitimately, the next
  // time a guest loop comes by: only re-runs of the same instruction count as a loop.
  if ((uint64_t)(arm_thread_state64_get_pc(ss)) > pc) { slot->repeats = 0; slot->lastPc = 0; }

  // Hand the fixed-up state to the service thread, which loads it into this thread when the
  // deliberate fault below arrives.
  slot->inTrampoline = 0;
  slot->resumeReady = 1;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  *reinterpret_cast<volatile uint32_t*>(kResumeMagic) = 0;
  _exit(72);  // unreachable: the service thread never resumes us here
}

Slot* Find(mach_port_t thread) {
  std::lock_guard lock {g_slotsMutex};
  for (auto& slot : g_slots) {
    if (slot.thread == thread) return &slot;
  }
  return nullptr;
}

void SendReply(const ExcRequest& req, kern_return_t ret) {
  ExcReply reply {};
  reply.Head.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(req.Head.msgh_bits), 0);
  reply.Head.msgh_size = sizeof(reply);
  reply.Head.msgh_remote_port = req.Head.msgh_remote_port;
  reply.Head.msgh_local_port = MACH_PORT_NULL;
  reply.Head.msgh_id = req.Head.msgh_id + 100;  // MIG reply id convention
  reply.NDR = NDR_record;
  reply.RetCode = ret;
  mach_msg(&reply.Head, MACH_SEND_MSG, sizeof(reply), 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}

// Redirects a faulting thread onto Trampoline(slot), or resumes one whose fixup is done.
kern_return_t Handle(const ExcRequest& req) {
  const mach_port_t thread = req.thread.name;
  Slot* slot = Find(thread);
  if (slot == nullptr) return KERN_FAILURE;  // not one of ours (unregistered meanwhile)
  const uint64_t faultAddr = req.codeCnt >= 2 ? static_cast<uint64_t>(req.code[1]) : 0;

  if (slot->resumeReady && faultAddr == kResumeMagic) {
    slot->resumeReady = 0;
    thread_set_state(thread, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&slot->mc.__ss),
                     ARM_THREAD_STATE64_COUNT);
    thread_set_state(thread, ARM_NEON_STATE64, reinterpret_cast<thread_state_t>(&slot->mc.__ns),
                     ARM_NEON_STATE64_COUNT);
    return KERN_SUCCESS;
  }

  arm_thread_state64_t ts {};
  mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
  if (thread_get_state(thread, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&ts), &count) != KERN_SUCCESS) {
    return KERN_FAILURE;
  }
  slot->mc.__ss = ts;
  // NEON now, before the trampoline's C code clobbers it; restored on resume.
  mach_msg_type_number_t neonCount = ARM_NEON_STATE64_COUNT;
  thread_get_state(thread, ARM_NEON_STATE64, reinterpret_cast<thread_state_t>(&slot->mc.__ns), &neonCount);
  slot->type = req.exception;
  slot->code = req.codeCnt >= 1 ? static_cast<uint64_t>(req.code[0]) : 0;
  slot->faultAddr = faultAddr;
  slot->hostPc = (uint64_t)(arm_thread_state64_get_pc(ts));

  arm_thread_state64_t nts = ts;
  nts.__x[0] = reinterpret_cast<uint64_t>(slot);  // Trampoline's argument
  arm_thread_state64_set_sp(nts, (reinterpret_cast<uintptr_t>(slot->stack) + kStackSize) & ~uintptr_t {15});
  arm_thread_state64_set_pc_fptr(nts, &Trampoline);
  thread_set_state(thread, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&nts), ARM_THREAD_STATE64_COUNT);
  return KERN_SUCCESS;
}

void* Serve(void*) {
  for (;;) {
    ExcRequest req {};
    if (mach_msg(&req.Head, MACH_RCV_MSG, 0, sizeof(req), g_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) !=
        KERN_SUCCESS) {
      continue;
    }
    SendReply(req, Handle(req));
    // The message carried a send right to the thread and one to the task; give them back (the
    // slot keeps its own right to the thread, so the name stays valid).
    mach_port_deallocate(mach_task_self(), req.thread.name);
    mach_port_deallocate(mach_task_self(), req.task.name);
  }
  return nullptr;
}

} // namespace

void Install(uintptr_t imageBase, uintptr_t imageEnd) {
  std::lock_guard lock {g_slotsMutex};
  g_imageBase = imageBase;
  g_imageEnd = imageEnd;
  if (g_port != MACH_PORT_NULL) return;
  const mach_port_t task = mach_task_self();
  mach_port_t port = MACH_PORT_NULL;
  if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS) return;
  mach_port_insert_right(task, port, port, MACH_MSG_TYPE_MAKE_SEND);
  g_port = port;
  pthread_t thread;
  if (pthread_create(&thread, nullptr, &Serve, nullptr) == 0) pthread_detach(thread);
}

void RegisterThisThread() {
  if (g_port == MACH_PORT_NULL) return;
  const mach_port_t task = mach_task_self();
  const mach_port_t self = mach_thread_self();  // kept in the slot until UnregisterThisThread
  std::lock_guard lock {g_slotsMutex};
  Slot* empty = nullptr;
  for (auto& slot : g_slots) {
    if (slot.thread == self) {  // registered already
      mach_port_deallocate(task, self);
      return;
    }
    if (empty == nullptr && slot.thread == MACH_PORT_NULL) empty = &slot;
  }
  void* stack = empty ? mmap(nullptr, kStackSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0) : MAP_FAILED;
  if (stack == MAP_FAILED) {
    WriteStr("UB_FAULT cannot register a thread for fault handling (no slot or stack)\n");
    mach_port_deallocate(task, self);
    return;
  }
  empty->stack = static_cast<uint8_t*>(stack);
  empty->resumeReady = 0;
  empty->inTrampoline = 0;
  empty->thread = self;
  thread_set_exception_ports(self, kMask, g_port, EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, ARM_THREAD_STATE64);
}

void UnregisterThisThread() {
  if (g_port == MACH_PORT_NULL) return;
  const mach_port_t task = mach_task_self();
  const mach_port_t self = mach_thread_self();
  thread_set_exception_ports(self, kMask, MACH_PORT_NULL, EXCEPTION_DEFAULT, ARM_THREAD_STATE64);
  {
    std::lock_guard lock {g_slotsMutex};
    for (auto& slot : g_slots) {
      if (slot.thread != self) continue;
      munmap(slot.stack, kStackSize);
      slot.stack = nullptr;
      slot.thread = MACH_PORT_NULL;
      mach_port_deallocate(task, self);  // the slot's right
      break;
    }
  }
  mach_port_deallocate(task, self);  // this call's right
}

void NoteImport(std::string_view dll, std::string_view name) {
  t_lastDll = dll;
  t_lastName = name;
}

void DumpMemory(const char* tag) { DumpMemoryImpl(tag ? tag : "UB_MEM"); }

void DumpThreads(const char* tag) {
  tag = tag ? tag : "UB_HANG";
  thread_act_array_t threads = nullptr;
  mach_msg_type_number_t count = 0;
  if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) return;
  const mach_port_t self = mach_thread_self();
  char buf[320];
  std::snprintf(buf, sizeof(buf), "%s %u threads\n", tag, count);
  WriteStr(buf);
  for (mach_msg_type_number_t i = 0; i < count; ++i) {
    if (threads[i] == self) continue;
    char name[64] = "";
    thread_extended_info_data_t ext {};
    mach_msg_type_number_t extCount = THREAD_EXTENDED_INFO_COUNT;
    if (thread_info(threads[i], THREAD_EXTENDED_INFO, reinterpret_cast<thread_info_t>(&ext), &extCount) == KERN_SUCCESS)
      std::snprintf(name, sizeof(name), "%s", ext.pth_name);
    // Stopped while read, so pc, lr and the frame chain belong together.
    const bool suspended = thread_suspend(threads[i]) == KERN_SUCCESS;
    arm_thread_state64_t ts {};
    mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
    const bool ok = thread_get_state(threads[i], ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&ts), &n) == KERN_SUCCESS;
    uint64_t chain[16] = {};
    int depth = 0;
    uint64_t pc = 0, lr = 0;
    if (ok) {
      pc = (uint64_t)arm_thread_state64_get_pc(ts) & 0x0000ffffffffffffull;
      lr = (uint64_t)arm_thread_state64_get_lr(ts) & 0x0000ffffffffffffull;
      uint64_t frame = (uint64_t)arm_thread_state64_get_fp(ts);
      for (; depth < 16 && frame && !(frame & 7); ++depth) {
        uint64_t pair[2] = {};
        vm_size_t got = 0;
        if (vm_read_overwrite(mach_task_self(), static_cast<vm_address_t>(frame), sizeof(pair),
                              reinterpret_cast<vm_address_t>(pair), &got) != KERN_SUCCESS || got != sizeof(pair))
          break;
        chain[depth] = pair[1] & 0x0000ffffffffffffull;
        if (!chain[depth] || pair[0] <= frame) { ++depth; break; }
        frame = pair[0];
      }
    }
    if (suspended) thread_resume(threads[i]);
    std::snprintf(buf, sizeof(buf), "%s thread %u '%s' run_state %d%s\n", tag, i, name, ext.pth_run_state,
                  ok ? "" : " (no state)");
    WriteStr(buf);
    if (ok) {
      DescribeAddress("  pc", pc, tag);
      DescribeAddress("  lr", lr, tag);
      for (int d = 0; d < depth && chain[d]; ++d) {
        char what[16];
        std::snprintf(what, sizeof(what), "  #%d", d);
        DescribeAddress(what, chain[d], tag);
      }
    }
  }
  for (mach_msg_type_number_t i = 0; i < count; ++i) mach_port_deallocate(mach_task_self(), threads[i]);
  mach_port_deallocate(mach_task_self(), self);
  vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads), count * sizeof(thread_act_t));
}

} // namespace UnityBridge::MachFault

#else  // not Apple: no Mach exceptions; the host builds never run guest code on a device

namespace UnityBridge::MachFault {
void Install(uintptr_t, uintptr_t) {}
void RegisterThisThread() {}
void UnregisterThisThread() {}
void NoteImport(std::string_view, std::string_view) {}
void DumpMemory(const char*) {}
void DumpThreads(const char*) {}

} // namespace UnityBridge::MachFault

#endif
