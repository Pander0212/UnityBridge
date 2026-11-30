// SPDX-License-Identifier: GPL-3.0-or-later
// ARM64 -> x64 bridge for the il2cpp C API: see il2cpp_bridge.h.
//
// Each bound function gets a slot and one of kMaxFunctions template-instantiated thunks; thunk I
// forwards its eight register arguments to the guest export bound to slot I. No code is generated at
// run time, so the thunks are ordinary signed ARM64 functions, safe to hand to libunity.
#include "engine/il2cpp_bridge.h"

#include <array>
#include <chrono>
#include <pthread.h>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace UnityBridge::Il2cppBridge {
namespace {

using Word = uint64_t;
using Thunk = Word (*)(Word, Word, Word, Word, Word, Word, Word, Word);

struct Slot {
  std::string name;
  uintptr_t target = 0;  // guest address of the export
  bool blocked = false;  // takes a host callback: refused (a Forwarder slot never is)
  bool forwarder = false;
  bool nullGuard = false;  // a NULL first argument returns 0 without entering the guest (NullGuarded)
};

struct OverrideEntry {
  std::string name;
  void* native = nullptr;
};

// The il2cpp_* functions that hand the runtime a host function pointer (M1, plus the InternalCall
// registration): the guest would execute ARM64 code as x86, so they need an Override.
constexpr std::string_view kHostCallbackApis[] = {
    "il2cpp_add_internal_call",
    "il2cpp_set_memory_callbacks",
    "il2cpp_register_log_callback",
    "il2cpp_set_find_plugin_callback",
    "il2cpp_unity_install_unitytls_interface",
    "il2cpp_gc_foreach_heap",
    "il2cpp_gchandle_foreach_get_target",
    "il2cpp_gc_set_external_allocation_tracker",
    "il2cpp_gc_set_external_wbarrier_tracker",
    "il2cpp_register_debugger_agent_transport",
    "il2cpp_override_stack_backtrace",
    "il2cpp_class_for_each",
    "il2cpp_unity_liveness_allocate_struct",
    "il2cpp_unity_set_android_network_up_state_func",
    // Unity 6 (M6): walkers that call back per frame or method.
    "il2cpp_debug_foreach_method",
    "il2cpp_thread_walk_frame_stack",
    "il2cpp_current_thread_walk_frame_stack",
};

// Functions whose first argument is the MethodInfo, class, field or property they work on. Android's
// libunity looks up mobile-only managed methods (UnityEngine.AudioSettings/Mobile's
// InvokeIsStopAudioOutputOnMuteEnabled, ...) that a Windows build's assemblies do not have, logs
// "Unable to find method", and then still asks about the NULL it got: run 81 faulted in
// il2cpp_method_get_param_count(NULL) (movzx eax, [rcx+0x52]). The engine treats a 0 answer as
// "nothing there", which is what it is.
bool NullGuarded(std::string_view name) {
  for (const std::string_view prefix : {"il2cpp_method_", "il2cpp_class_", "il2cpp_field_", "il2cpp_property_"}) {
    if (name.substr(0, prefix.size()) == prefix) return true;
  }
  return name == "il2cpp_runtime_invoke" || name == "il2cpp_runtime_invoke_convert_args";
}

std::mutex g_mutex;
ExportLookup g_lookup;
GuestCall g_caller = nullptr;
uintptr_t g_argumentNull = 0;  // il2cpp_get_exception_argument_null, for a NULL invoke's exception
Slot g_slots[kMaxFunctions];
size_t g_used = 0;
std::vector<OverrideEntry> g_overrides;

// M8: a function the engine's main thread runs every couple of seconds, from inside its il2cpp calls
// (there it is on UnityMain, between engine work; Unity's main-thread-only APIs can be called).
std::atomic<void (*)(void)> g_mainHook {nullptr};

void MaybeRunMainHook() {
  void (*hook)(void) = g_mainHook.load(std::memory_order_relaxed);
  if (hook == nullptr) return;
  thread_local int isMain = -1;  // -1 unknown, 0 no, 1 UnityMain
  thread_local bool inHook = false;
  thread_local std::chrono::steady_clock::time_point next {};
  if (isMain < 0) {
    char name[64] = "";
    pthread_getname_np(pthread_self(), name, sizeof(name));
    isMain = std::string_view(name) == "UnityMain" ? 1 : 0;
  }
  if (!isMain || inHook) return;
  const auto now = std::chrono::steady_clock::now();
  if (now < next) return;
  next = now + std::chrono::seconds(2);
  inHook = true;
  hook();
  inHook = false;
}

// A slot is complete before its thunk is handed out (under g_mutex), and never changes afterwards.
Word Forward(size_t index, const Word (&args)[8]) {
  MaybeRunMainHook();
  const Slot& slot = g_slots[index];
  if (slot.blocked || g_caller == nullptr) {
    std::fprintf(stderr, "UB_IL2CPP_BRIDGE %s: %s, returning 0\n", slot.name.c_str(),
                 slot.blocked ? "takes a host callback and has no override" : "no guest caller");
    return 0;
  }
  if (slot.nullGuard && args[0] == 0) {
    static std::atomic<int> logged {0};
    if (logged.fetch_add(1) < 32)
      std::fprintf(stderr, "UB_IL2CPP_BRIDGE %s(NULL, ...): returning 0 (the engine passed a NULL it got from a failed lookup)\n",
                   slot.name.c_str());
    // An invoke must also report an exception: Unity's invocation helper reads the result object
    // (+0x10) unless one is set, and a NULL result without one faulted there (run 82). The exception
    // is il2cpp's own ArgumentNullException("method"), made by the guest export.
    const int excArg = slot.name == "il2cpp_runtime_invoke" ? 3 : slot.name == "il2cpp_runtime_invoke_convert_args" ? 4 : -1;
    if (excArg >= 0 && args[excArg] != 0 && g_argumentNull != 0) {
      static const char kParam[] = "method";
      const Word exArgs[8] = {reinterpret_cast<Word>(kParam)};
      *reinterpret_cast<Word*>(args[excArg]) = g_caller(g_argumentNull, exArgs);
    }
    return 0;
  }
  return g_caller(slot.target, args);
}

template <size_t I>
Word ThunkAt(Word a0, Word a1, Word a2, Word a3, Word a4, Word a5, Word a6, Word a7) {
  const Word args[8] = {a0, a1, a2, a3, a4, a5, a6, a7};
  return Forward(I, args);
}

template <size_t... I>
constexpr std::array<Thunk, sizeof...(I)> MakeThunks(std::index_sequence<I...>) {
  return {&ThunkAt<I>...};
}

constexpr auto kThunks = MakeThunks(std::make_index_sequence<kMaxFunctions>());

} // namespace

bool TakesHostCallback(std::string_view name) {
  for (const auto api : kHostCallbackApis) {
    if (api == name) return true;
  }
  return false;
}

void Init(ExportLookup lookup, GuestCall caller) {
  std::scoped_lock lock {g_mutex};
  g_lookup = std::move(lookup);
  g_caller = caller;
  g_argumentNull = g_lookup ? g_lookup("il2cpp_get_exception_argument_null").value_or(0) : 0;
  for (size_t i = 0; i < g_used; ++i) g_slots[i] = {};
  g_used = 0;
  g_overrides.clear();
}

namespace {

// The thunk for `name` of the given kind, binding a slot on first use. Caller holds g_mutex.
void* ThunkFor(std::string_view name, bool forwarder) {
  for (size_t i = 0; i < g_used; ++i) {
    if (g_slots[i].name == name && g_slots[i].forwarder == forwarder) return reinterpret_cast<void*>(kThunks[i]);
  }
  const auto target = g_lookup ? g_lookup(name) : std::nullopt;
  if (!target) return nullptr;
  if (g_used == kMaxFunctions) {
    std::fprintf(stderr, "UB_IL2CPP_BRIDGE no thunk left for %.*s\n", static_cast<int>(name.size()), name.data());
    return nullptr;
  }
  g_slots[g_used] = {std::string(name), *target, !forwarder && TakesHostCallback(name), forwarder,
                     !forwarder && NullGuarded(name)};
  return reinterpret_cast<void*>(kThunks[g_used++]);
}

} // namespace

void* Symbol(std::string_view name) {
  std::scoped_lock lock {g_mutex};
  for (const auto& o : g_overrides) {
    if (o.name == name) return g_lookup && g_lookup(name) ? o.native : nullptr;
  }
  return ThunkFor(name, false);
}

void Override(std::string_view name, void* native) {
  std::scoped_lock lock {g_mutex};
  for (auto& o : g_overrides) {
    if (o.name == name) {
      o.native = native;
      return;
    }
  }
  g_overrides.push_back({std::string(name), native});
}

void* Forwarder(std::string_view name) {
  std::scoped_lock lock {g_mutex};
  return ThunkFor(name, true);
}

} // namespace UnityBridge::Il2cppBridge

extern "C" void ub_il2cpp_set_main_hook(void (*hook)(void)) {
  UnityBridge::Il2cppBridge::g_mainHook.store(hook);
}
