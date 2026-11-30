// SPDX-License-Identifier: GPL-3.0-or-later
// The il2cpp C API on top of Mono (M10): a Mono game under Android's il2cpp libunity.
//
// Unity ships Mono for Android only for 32-bit ARMv7, so a Mono game runs here with the arm64 il2cpp
// player, and the game's own Windows x64 Mono runtime (MonoBleedingEdge/EmbedRuntime/mono-2.0-bdwgc.dll)
// runs under FEX in GameAssembly.dll's place. libunity calls the il2cpp_* functions by name; this layer
// answers them with mono_* exports, called through a GuestCall (the device: on the calling host thread's
// guest thread under FEX; host tools: natively).
//
// Handles map one to one: Il2CppClass* is MonoClass* (Unity's Mono keeps a userdata slot in the class,
// mono_class_get_userdata_offset), MethodInfo* MonoMethod*, FieldInfo* MonoClassField*, Il2CppType*
// MonoType*, Il2CppImage/Assembly/Domain/Thread their Mono counterparts. Objects, strings and arrays have
// the same layout (header 16 bytes; string length at +16, chars at +20; array data at +32), except that an
// object's first word is its MonoVTable*, not its class: a "class" that turns out to be a vtable is
// mapped to its class (vtable->klass) wherever a class is taken.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace UnityBridge::MonoIl2cpp {

using ExportLookup = std::function<std::optional<uintptr_t>(std::string_view)>;
// Runs guest function `target` with the Microsoft x64 convention (args[0..3] in rcx, rdx, r8, r9, the rest
// on the stack) on the calling host thread's guest thread; returns rax.
using GuestCall = uint64_t (*)(uintptr_t target, const uint64_t (&args)[8]);
// A guest-callable address for a host function: the guest's calls arrive at `handler` with the guest's
// first four integer arguments; its return value goes back in rax. (Win32::Runtime::BindCallback.)
using HostCallback = uint64_t (*)(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3);
using MakeGuestCallback = std::function<uintptr_t(HostCallback, const char* name)>;

struct Config {
  std::string managedDir;    // Windows path of <Game>_Data/Managed (the assemblies)
  std::string monoDir;       // Windows path of MonoBleedingEdge (lib, etc)
  std::string hostManagedDir;  // the same Managed folder as a host path (to list the assemblies)
  // A native Mono (Unity's fork built for this machine, M11): host paths, direct calls, and InternalCalls
  // registered as they are, without thunks.
  bool native = false;
};

// Binds the layer to the loaded Mono DLL. False if an export it needs is missing (logged).
bool Init(ExportLookup lookup, GuestCall caller, MakeGuestCallback callbacks, Config config);

// Guest-callable stubs for host callbacks through the mini Win32's runtime (at most 16).
MakeGuestCallback CallbacksFrom(void* win32Runtime);
// For a native Mono: the callbacks themselves, and a GuestCall that calls the function directly.
MakeGuestCallback NativeCallbacks();
uint64_t NativeCall(uintptr_t target, const uint64_t (&args)[8]);

// The native il2cpp_* function for `name`, or nullptr if the layer has none.
void* Symbol(std::string_view name);
// True once Init bound the layer: libunity's il2cpp_* names then resolve here (ub_il2cpp_symbol).
bool Active();

// An icall libunity registered (il2cpp_add_internal_call), by name, or nullptr.
void* RegisteredIcall(std::string_view name);
// Called for each il2cpp_add_internal_call, to make the function callable from Mono (icall thunks).
using IcallRegistrar = void (*)(const char* name, void* native);
void SetIcallRegistrar(IcallRegistrar registrar);

// For tests and the thunks: the Mono export `name` called with up to eight integer arguments.
uint64_t CallMono(const char* name, std::initializer_list<uint64_t> args);

} // namespace UnityBridge::MonoIl2cpp
