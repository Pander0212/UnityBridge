// SPDX-License-Identifier: GPL-3.0-or-later
// ub-mono-native-probe (M11): the il2cpp-over-Mono layer's checks against a native build of Unity's Mono
// fork (scripts/build-mono-native.sh), without the mini Win32. Built for any Linux host, including
// aarch64 (run under qemu-user on an x86-64 machine): the arm64 JIT path of the device.
//
// usage: ub-mono-native-probe <libmonobdwgc-2.0.so> <Game_Data/Managed> <MonoBleedingEdge>
// UB_JIT_ALIAS=1: JIT code in a region mapped twice, as on iOS: executed through a read-execute mapping
// that cannot be written, written through a second, read-write mapping of the same pages (needs the
// build's mono_jit_set_code_region; scripts/mono-patches).
#include "engine/mono_il2cpp.h"

#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>
#include <optional>
#include <string>

namespace UnityBridge::Win32 { class Runtime; }
int RunShimTest(UnityBridge::Win32::Runtime* runtime, std::function<std::optional<uintptr_t>(std::string_view)> lookup,
                UnityBridge::MonoIl2cpp::GuestCall call, const std::string& managed, const std::string& mono,
                const std::string& hostManaged, void (*threadSetup)());

namespace {
const unsigned char* g_rw = nullptr;
size_t g_rwSize = 0;
}

int main(int argc, char** argv) {
  if (argc < 4) {
    std::fprintf(stderr, "usage: %s libmonobdwgc-2.0.so Game_Data/Managed MonoBleedingEdge\n", argv[0]);
    return 2;
  }
  setvbuf(stdout, nullptr, _IOLBF, 0);
  void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  if (!lib) { std::printf("dlopen: %s\n", dlerror()); return 1; }
  std::printf("native Mono %s\n", argv[1]);
  if (std::getenv("UB_JIT_ALIAS")) {
    using SetRegion = void (*)(void*, void*, size_t);
    auto set = reinterpret_cast<SetRegion>(dlsym(lib, "mono_jit_set_code_region"));
    const size_t size = size_t {256} << 20;
    const int fd = memfd_create("ub-jit", 0);
    if (!set || fd < 0 || ftruncate(fd, static_cast<off_t>(size)) != 0) { std::printf("no JIT alias region\n"); return 1; }
    void* rx = mmap(nullptr, size, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    void* rw = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (rx == MAP_FAILED || rw == MAP_FAILED) { std::printf("mmap failed\n"); return 1; }
    set(rx, rw, size);
    g_rw = static_cast<const unsigned char*>(rw);
    g_rwSize = size;
    std::printf("JIT code region: executed at %p, written at %p (%zu MiB)\n", rx, rw, size >> 20);
  }
  const int r = UnityBridge::MonoIl2cpp::Active() ? 1 : RunShimTest(nullptr, [lib](std::string_view n) -> std::optional<uintptr_t> {
    if (void* p = dlsym(lib, std::string(n).c_str())) return reinterpret_cast<uintptr_t>(p);
    return std::nullopt;
  }, &UnityBridge::MonoIl2cpp::NativeCall, argv[2], argv[3], argv[2], [] {});
  if (g_rw) {  // the JIT really used the region
    size_t used = 0;
    for (size_t page = 0; page < g_rwSize; page += 4096)
      for (size_t k = 0; k < 4096; k += 8)
        if (*reinterpret_cast<const uint64_t*>(g_rw + page + k)) { used += 4096; break; }
    std::printf("  JIT code region: %zu KiB of pages written through the alias %s\n", used >> 10,
                used ? "ok" : "FAIL (unused)");
  }
  std::fflush(stdout);
  std::_Exit(r);
}
