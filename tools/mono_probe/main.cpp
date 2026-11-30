// SPDX-License-Identifier: GPL-3.0-or-later
// ub-mono-probe (M10, x86-64 Linux host only): runs a Windows Unity game's own Mono runtime
// (MonoBleedingEdge/EmbedRuntime/mono-2.0-bdwgc.dll) natively on the host through the mini Win32, the way
// the device will run it under FEX. Loads it, starts the JIT, opens the game's Assembly-CSharp.dll and
// invokes managed code, reporting each step and every Win32 import Mono called that is not implemented.
// Game files are only read from the paths given; nothing of them is kept.
//
// usage: ub-mono-probe <mono-2.0-bdwgc.dll> <Game_Data/Managed> <MonoBleedingEdge> [--shim]
//        ub-mono-probe <libmonobdwgc-2.0.so> <Game_Data/Managed> <MonoBleedingEdge> --shim
//   (M11: Unity's Mono fork built natively for this machine; the layer calls it directly.)
#include "loader/pe_image.h"
#include "win32/hle.h"

#include <asm/prctl.h>
#include <dlfcn.h>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <pthread.h>
#include <span>
#include <string>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include <vector>

extern "C" void ub_win32_host_entry();

#include "engine/mono_il2cpp.h"
int RunShimTest(UnityBridge::Win32::Runtime* runtime, std::function<std::optional<uintptr_t>(std::string_view)> lookup,
                UnityBridge::MonoIl2cpp::GuestCall call, const std::string& managed, const std::string& mono,
                const std::string& hostManaged, void (*threadSetup)());

namespace {

using namespace UnityBridge;

std::vector<uint8_t> ReadFile(const char* path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

struct GuestTeb {
  uint8_t* teb = nullptr;
  uint8_t* peb = nullptr;
  uintptr_t tls = 0;
};

GuestTeb SetupGuestTeb() {
  uintptr_t stackBase = 0, stackLimit = 0;
  pthread_attr_t attr;
  if (pthread_getattr_np(pthread_self(), &attr) == 0) {
    void* base = nullptr;
    size_t size = 0;
    if (pthread_attr_getstack(&attr, &base, &size) == 0) {
      stackLimit = reinterpret_cast<uintptr_t>(base);
      stackBase = stackLimit + size;
    }
    pthread_attr_destroy(&attr);
  }
  GuestTeb out;
  out.teb = new uint8_t[Win32::kTebSize]();
  out.peb = new uint8_t[4096] {};
  out.tls = Win32::AllocThreadTls();
  const uint64_t tid = static_cast<uint64_t>(syscall(SYS_gettid));
  Win32::InitTeb(out.teb, stackBase, stackLimit, reinterpret_cast<uintptr_t>(out.teb), reinterpret_cast<uintptr_t>(out.peb),
                 static_cast<uint32_t>(getpid()), static_cast<uint32_t>(tid), out.tls);
  syscall(SYS_arch_prctl, ARCH_SET_GS, reinterpret_cast<uintptr_t>(out.teb));
  Win32::NoteGuestStack(stackBase, stackLimit);
  return out;
}

uint64_t CallGuestNative(uintptr_t function, std::span<const uint64_t> arguments) {
  uint64_t a[6] {};
  for (size_t i = 0; i < arguments.size() && i < 6; ++i) a[i] = arguments[i];
  using Fn = uint64_t(__attribute__((ms_abi)) *)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
  return reinterpret_cast<Fn>(function)(a[0], a[1], a[2], a[3], a[4], a[5]);
}

Win32::Runtime* g_runtime = nullptr;

uint64_t CallGuest8(uintptr_t function, const uint64_t (&a)[8]) {
  using Fn = uint64_t(__attribute__((ms_abi)) *)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
  return reinterpret_cast<Fn>(function)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
}

void ReportUnimplemented(const char* when) {
  const auto calls = g_runtime->UnimplementedCalls();
  std::printf("[%s] %zu unimplemented import(s) called\n", when, calls.size());
  for (const auto& c : calls) std::printf("    %s\n", c.c_str());
  std::fflush(stdout);
}

void OnFault(int sig, siginfo_t* info, void* uc) {
  const auto* ctx = static_cast<const ucontext_t*>(uc);
  const auto rip = static_cast<unsigned long long>(ctx->uc_mcontext.gregs[REG_RIP]);
  const auto rsp = static_cast<unsigned long long>(ctx->uc_mcontext.gregs[REG_RSP]);
  std::printf("FATAL signal %d at address %p, rip %#llx (mono +%#llx), rsp %#llx\n", sig, info->si_addr, rip,
              rip - 0x180000000ull, rsp);
  static const char* names[] = {"r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "rdi", "rsi", "rbp", "rbx", "rdx", "rax", "rcx"};
  for (int r = 0; r < 15; ++r) std::printf("  %s=%#llx", names[r], static_cast<unsigned long long>(ctx->uc_mcontext.gregs[r]));
  std::printf("\n  code:");
  const auto* code = reinterpret_cast<const unsigned char*>(rip - 32);
  for (int k = 0; k < 48; ++k) std::printf(" %02x", code[k]);
  std::printf("\n");
  const auto* sp = reinterpret_cast<const unsigned long long*>(rsp);
  for (int k = 0; k < 24; ++k)
    if (sp[k] >= 0x180000000ull && sp[k] < 0x180800000ull) std::printf("  stack[%d] mono +%#llx\n", k, sp[k] - 0x180000000ull);
  ReportUnimplemented("at the fault");
  std::_Exit(3);
}

std::string WindowsPath(const std::string& host) {
  std::string p = "C:" + host;
  for (auto& ch : p) if (ch == '/') ch = '\\';
  return p;
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 4) {
    std::fprintf(stderr, "usage: %s mono-2.0-bdwgc.dll Game_Data/Managed MonoBleedingEdge\n", argv[0]);
    return 2;
  }
  setvbuf(stdout, nullptr, _IOLBF, 0);
  if (const std::string so = argv[1]; so.size() > 3 && so.compare(so.size() - 3, 3, ".so") == 0) {
    void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) { std::printf("dlopen: %s\n", dlerror()); return 1; }
    std::printf("native Mono %s\n", argv[1]);
    const int r = RunShimTest(nullptr, [lib](std::string_view n) -> std::optional<uintptr_t> {
                                if (void* p = dlsym(lib, std::string(n).c_str())) return reinterpret_cast<uintptr_t>(p);
                                return std::nullopt;
                              }, &MonoIl2cpp::NativeCall, argv[2], argv[3], argv[2], [] {});
    std::_Exit(r);
  }
  const auto file = ReadFile(argv[1]);
  if (file.empty()) { std::printf("cannot read %s\n", argv[1]); return 1; }

  void* stubMemory = mmap(nullptr, 1 << 20, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
  Win32::Runtime runtime(Win32::StubKind::HostNative, {static_cast<uint8_t*>(stubMemory), 1 << 20},
                         reinterpret_cast<uintptr_t>(&ub_win32_host_entry));
  g_runtime = &runtime;
  Win32::Runtime::SetCurrent(&runtime);
  Win32::SetGuestCaller(&CallGuestNative);
  Win32::SetThreadRunner([](uintptr_t start, uint64_t parameter) {
    SetupGuestTeb();
    Win32::RunTlsCallbacks(Win32::DLL_THREAD_ATTACH);
    return CallGuestNative(start, {&parameter, 1});
  });
  char profile[] = "/tmp/ub-mono-profile-XXXXXX";
  if (!mkdtemp(profile)) return 1;
  Win32::SetProfileRoot(profile);
  // Explicit null checks in JIT code: a null dereference becomes a managed exception without a hardware
  // fault (the device has no path from a guest fault to Mono's vectored handler).
  Win32::SetGuestEnvironment("MONO_DEBUG", "explicit-null-checks");

  auto loaded = Pe::Load(file, [&](const Pe::Import& imp) { return runtime.Resolve(imp.dll, imp.Symbol()); }, true);
  if (!loaded.image) { std::printf("load failed: %s\n", loaded.error.c_str()); return 1; }
  auto& image = *loaded.image;
  std::printf("loaded %s at %p: %zu imports, %zu unresolved\n", argv[1], image.base, image.imports.size(), loaded.unresolved.size());

  Win32::Module module;
  module.name = "mono-2.0-bdwgc.dll";
  module.path = u"C:\\Game\\MonoBleedingEdge\\EmbedRuntime\\mono-2.0-bdwgc.dll";
  module.base = reinterpret_cast<uintptr_t>(image.base);
  module.lookup = [&image](std::string_view name) { return image.Export(name); };
  module.size = image.size;
  for (const auto& sec : image.sections) module.sections.push_back({sec.rva, sec.virtualSize, sec.characteristics});
  Win32::RegisterModule(std::move(module), true);
  if (image.tls) Win32::RegisterTlsImage(reinterpret_cast<uintptr_t>(image.base), *image.tls);
  Win32::RegisterUnwindImage(reinterpret_cast<uintptr_t>(image.base), reinterpret_cast<uintptr_t>(image.base) + image.size,
                             reinterpret_cast<uintptr_t>(image.base) + image.pdataRva, image.pdataSize);
  SetupGuestTeb();
  Win32::RunTlsCallbacks(Win32::DLL_PROCESS_ATTACH);

  struct sigaction sa {};
  sa.sa_sigaction = &OnFault;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGSEGV, &sa, nullptr);
  sigaction(SIGBUS, &sa, nullptr);
  sigaction(SIGILL, &sa, nullptr);

  if (image.entryPoint) {
    const uint64_t r = CallGuestNative(image.entryPoint, std::vector<uint64_t> {reinterpret_cast<uint64_t>(image.base), 1, 0});
    std::printf("DllMain(DLL_PROCESS_ATTACH) -> %llu\n", static_cast<unsigned long long>(r));
  }
  ReportUnimplemented("after DllMain");

  auto fn = [&](const char* name) -> uintptr_t {
    const auto a = image.Export(name);
    if (!a) { std::printf("missing export %s\n", name); std::exit(1); }
    return *a;
  };
  auto call = [&](const char* name, std::initializer_list<uint64_t> args) {
    return CallGuestNative(fn(name), std::vector<uint64_t>(args));
  };
  auto ptr = [](const std::string& s) { return reinterpret_cast<uint64_t>(s.c_str()); };

  if (argc > 4 && std::string(argv[4]) == "--shim") {
    // The il2cpp-over-Mono layer, driven like libunity drives il2cpp.
    const int r = RunShimTest(&runtime, [&image](std::string_view n) { return image.Export(n); }, &CallGuest8,
                              WindowsPath(argv[2]), WindowsPath(argv[3]), argv[2], [] {
                                SetupGuestTeb();
                                Win32::RunTlsCallbacks(Win32::DLL_THREAD_ATTACH);
                              });
    ReportUnimplemented("after the layer's checks");
    std::_Exit(r);
  }
  const std::string managed = WindowsPath(argv[2]);
  const std::string mbe = WindowsPath(argv[3]);
  const std::string lib = mbe + "\\lib", etc = mbe + "\\etc";
  std::printf("mono_set_dirs(%s, %s)\n", lib.c_str(), etc.c_str());
  call("mono_set_dirs", {ptr(lib), ptr(etc)});
  call("mono_set_assemblies_path", {ptr(managed)});
  const std::string domainName = "Unity Root Domain", version = "v4.0.30319";
  std::printf("mono_jit_init_version ...\n");
  const uint64_t domain = call("mono_jit_init_version", {ptr(domainName), ptr(version)});
  std::printf("domain %#llx\n", static_cast<unsigned long long>(domain));
  ReportUnimplemented("after mono_jit_init_version");
  if (!domain) return 1;

  const std::string game = managed + "\\Assembly-CSharp.dll";
  const uint64_t assembly = call("mono_domain_assembly_open", {domain, ptr(game)});
  std::printf("Assembly-CSharp: assembly %#llx\n", static_cast<unsigned long long>(assembly));
  if (assembly) {
    const uint64_t img = call("mono_assembly_get_image", {assembly});
    const uint64_t types = call("mono_image_get_table_rows", {img, 2 /* MONO_TABLE_TYPEDEF */});
    std::printf("Assembly-CSharp: %llu types\n", static_cast<unsigned long long>(types));
  }

  // Managed code through the JIT: System.Environment.get_ProcessorCount, then String.Concat.
  const uint64_t corlib = call("mono_get_corlib", {});
  const std::string ns = "System", envName = "Environment", method = "get_ProcessorCount";
  const uint64_t env = call("mono_class_from_name", {corlib, ptr(ns), ptr(envName)});
  const uint64_t m = env ? call("mono_class_get_method_from_name", {env, ptr(method), 0}) : 0;
  std::printf("System.Environment %#llx, get_ProcessorCount %#llx\n", static_cast<unsigned long long>(env),
              static_cast<unsigned long long>(m));
  if (m) {
    uint64_t exc = 0;
    const uint64_t boxed = call("mono_runtime_invoke", {m, 0, 0, reinterpret_cast<uint64_t>(&exc)});
    const int32_t* value = boxed ? reinterpret_cast<const int32_t*>(call("mono_object_unbox", {boxed})) : nullptr;
    std::printf("mono_runtime_invoke -> %#llx (exception %#llx): ProcessorCount = %d\n", static_cast<unsigned long long>(boxed),
                static_cast<unsigned long long>(exc), value ? *value : -1);
  }
  const std::string a = "Hello from ", b = "Mono under the mini Win32";
  const uint64_t sa1 = call("mono_string_new", {domain, ptr(a)});
  const uint64_t sa2 = call("mono_string_new", {domain, ptr(b)});
  const std::string strName = "String", concat = "Concat";
  const uint64_t strClass = call("mono_class_from_name", {corlib, ptr(ns), ptr(strName)});
  const uint64_t cm = call("mono_class_get_method_from_name", {strClass, ptr(concat), 2});
  if (cm) {
    uint64_t args[2] = {sa1, sa2};
    uint64_t exc = 0;
    const uint64_t s = call("mono_runtime_invoke", {cm, 0, reinterpret_cast<uint64_t>(args), reinterpret_cast<uint64_t>(&exc)});
    const char* utf8 = s ? reinterpret_cast<const char*>(call("mono_string_to_utf8", {s})) : nullptr;
    std::printf("String.Concat -> \"%s\"\n", utf8 ? utf8 : "(null)");
  }
  ReportUnimplemented("at the end");
  std::printf("done\n");
  std::_Exit(0);
}
