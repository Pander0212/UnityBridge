// SPDX-License-Identifier: GPL-3.0-or-later
// ub-mono-probe --shim: drives engine/mono_il2cpp the way libunity drives il2cpp, against a real game's
// Mono runtime on the host. Each check prints ok/FAIL.
#include "engine/mono_il2cpp.h"
#include "engine/icall_bridge.h"
#include "win32/hle.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <chrono>
#include <thread>
#include <string>

namespace {

using namespace UnityBridge;

int g_failures = 0;
void Check(bool ok, const char* what) {
  std::printf("  %-58s %s\n", what, ok ? "ok" : "FAIL");
  if (!ok) ++g_failures;
}

// Up to 16 host callbacks behind Win32 stubs (a plain Handler cannot carry a pointer).
MonoIl2cpp::HostCallback g_cbs[16];
template <int N> uint64_t Tramp(Win32::CallContext& c) { return g_cbs[N](c.Arg(0), c.Arg(1), c.Arg(2), c.Arg(3)); }
Win32::Handler kTramps[16] = {Tramp<0>, Tramp<1>, Tramp<2>, Tramp<3>, Tramp<4>, Tramp<5>, Tramp<6>, Tramp<7>,
                              Tramp<8>, Tramp<9>, Tramp<10>, Tramp<11>, Tramp<12>, Tramp<13>, Tramp<14>, Tramp<15>};
int g_ncbs = 0;

template <typename F> F Fn(const char* name) {
  void* p = MonoIl2cpp::Symbol(name);
  if (!p) { std::printf("  no %s in the layer\n", name); std::exit(1); }
  return reinterpret_cast<F>(p);
}

// Stand-ins for libunity's InternalCalls (native functions: System V here, AAPCS64 on the device).
float FakeGammaToLinear(float x) { return x * 2.0f + 0.25f; }
int g_shadows = 0;
int FakeGetShadows() { return 2; }
void FakeSetShadows(int v) { g_shadows = v; }

int FakeClosestPowerOfTwo(int v) {
  if (v < 0) {  // as Unity does: a managed exception from inside the InternalCall
    auto fromName = reinterpret_cast<void* (*)(void*, const char*, const char*, const char*)>(MonoIl2cpp::Symbol("il2cpp_exception_from_name_msg"));
    auto corlib = reinterpret_cast<void* (*)()>(MonoIl2cpp::Symbol("il2cpp_get_corlib"));
    auto raise = reinterpret_cast<void (*)(void*)>(MonoIl2cpp::Symbol("il2cpp_raise_exception"));
    raise(fromName(corlib(), "System", "ArgumentException", "negative from the icall"));
    std::abort();  // not reached
  }
  return v + 1000;
}

// UnityEngine.TextGenerator::Populate_Internal_Injected: 23 arguments (this included), 9 of them on the
// stack, most of those smaller than 8 bytes: where Apple's arm64 convention and AAPCS64 differ.
struct PopulateArgs {
  void *self, *str, *font;
  float* color;
  int32_t fontSize;
  float lineSpacing, scale;
  int32_t style;
  bool rich, best;
  int32_t minSize, maxSize, vOver, hOver;
  bool update;
  int32_t anchor;
  float ex, ey, px, py;
  bool oob, align;
  uint32_t* error;
} g_populate;
bool FakePopulate(void* self, void* str, void* font, float* color, int32_t fontSize, float lineSpacing, float scale,
                  int32_t style, bool rich, bool best, int32_t minSize, int32_t maxSize, int32_t vOver, int32_t hOver,
                  bool update, int32_t anchor, float ex, float ey, float px, float py, bool oob, bool align,
                  uint32_t* error) {
  g_populate = {self, str, font, color, fontSize, lineSpacing, scale, style, rich, best, minSize, maxSize, vOver, hOver,
                update, anchor, ex, ey, px, py, oob, align, error};
  if (error) *error = 0x5a5a;
  return true;
}

} // namespace

// `runtime`: the mini Win32 of a Windows Mono DLL, or nullptr for a native Mono (M11).
int RunShimTest(Win32::Runtime* runtime, std::function<std::optional<uintptr_t>(std::string_view)> lookup,
                MonoIl2cpp::GuestCall call, const std::string& managed, const std::string& mono, const std::string& hostManaged,
                void (*threadSetup)()) {
  MonoIl2cpp::Config cfg {managed, mono, hostManaged, runtime == nullptr};
  MonoIl2cpp::MakeGuestCallback make = MonoIl2cpp::NativeCallbacks();
  if (runtime) {
    make = [runtime](MonoIl2cpp::HostCallback cb, const char* name) -> uintptr_t {
      if (g_ncbs >= 16) return 0;
      g_cbs[g_ncbs] = cb;
      return runtime->BindCallback(kTramps[g_ncbs++], name).value_or(0);
    };
    IcallBridge::Init(runtime);
  }
  Check(MonoIl2cpp::Init(lookup, call, make, cfg), "layer bound to the Mono DLL");
  // Registered before il2cpp_init, as libunity does: they wait for the assemblies.
  auto addIcall = Fn<void (*)(const char*, const void*)>("il2cpp_add_internal_call");
  addIcall("UnityEngine.Mathf::GammaToLinearSpace", reinterpret_cast<const void*>(&FakeGammaToLinear));
  addIcall("UnityEngine.Mathf::ClosestPowerOfTwo", reinterpret_cast<const void*>(&FakeClosestPowerOfTwo));
  addIcall("UnityEngine.QualitySettings::get_shadows", reinterpret_cast<const void*>(&FakeGetShadows));
  addIcall("UnityEngine.QualitySettings::set_shadows", reinterpret_cast<const void*>(&FakeSetShadows));
  // UB_ICALL_NAMES=<file>: every InternalCall name libunity registers (one a line), with a stand-in
  // function, to see how many the layer can bridge and why the others fail.
  if (const char* list = std::getenv("UB_ICALL_NAMES")) {
    std::ifstream in(list);
    std::string line;
    int n = 0;
    while (std::getline(in, line)) if (!line.empty()) { addIcall(strdup(line.c_str()), reinterpret_cast<const void*>(&FakeGetShadows)); ++n; }
    std::printf("  %d icall names from %s\n", n, list);
  }
  addIcall("UnityEngine.NoSuchClass::Nothing", reinterpret_cast<const void*>(&FakeClosestPowerOfTwo));
  addIcall("UnityEngine.TextGenerator::Populate_Internal_Injected", reinterpret_cast<const void*>(&FakePopulate));

  using V = void*;
  auto init = Fn<int (*)(const char*)>("il2cpp_init");
  auto domainGet = Fn<V (*)()>("il2cpp_domain_get");
  auto assemblies = Fn<V* (*)(V, size_t*)>("il2cpp_domain_get_assemblies");
  auto asmImage = Fn<V (*)(V)>("il2cpp_assembly_get_image");
  auto imageName = Fn<const char* (*)(V)>("il2cpp_image_get_name");
  auto imageCount = Fn<size_t (*)(V)>("il2cpp_image_get_class_count");
  auto imageClass = Fn<V (*)(V, size_t)>("il2cpp_image_get_class");
  auto classFromName = Fn<V (*)(V, const char*, const char*)>("il2cpp_class_from_name");
  auto className = Fn<const char* (*)(V)>("il2cpp_class_get_name");
  auto classNs = Fn<const char* (*)(V)>("il2cpp_class_get_namespace");
  auto instSize = Fn<int32_t (*)(V)>("il2cpp_class_instance_size");
  auto fieldFromName = Fn<V (*)(V, const char*)>("il2cpp_class_get_field_from_name");
  auto fieldOffset = Fn<size_t (*)(V)>("il2cpp_field_get_offset");
  auto userdataOffset = Fn<int (*)()>("il2cpp_class_get_userdata_offset");
  auto setUserdata = Fn<void (*)(V, V)>("il2cpp_class_set_userdata");
  auto isValuetype = Fn<bool (*)(V)>("il2cpp_class_is_valuetype");
  auto hasRefs = Fn<bool (*)(V)>("il2cpp_class_has_references");
  auto corlib = Fn<V (*)()>("il2cpp_get_corlib");
  auto strNew = Fn<V (*)(const char*)>("il2cpp_string_new");
  auto strLen = Fn<int32_t (*)(V)>("il2cpp_string_length");
  auto strChars = Fn<char16_t* (*)(V)>("il2cpp_string_chars");
  auto arrNew = Fn<V (*)(V, uint64_t)>("il2cpp_array_new");
  auto arrLen = Fn<uint32_t (*)(V)>("il2cpp_array_length");
  auto arrBytes = Fn<uint32_t (*)(V)>("il2cpp_array_get_byte_length");
  auto methodFromName = Fn<V (*)(V, const char*, int)>("il2cpp_class_get_method_from_name");
  auto invoke = Fn<V (*)(V, V, V*, V*)>("il2cpp_runtime_invoke");
  auto unbox = Fn<V (*)(V)>("il2cpp_object_unbox");
  auto box = Fn<V (*)(V, V)>("il2cpp_value_box");
  auto objNew = Fn<V (*)(V)>("il2cpp_object_new");
  auto objInit = Fn<void (*)(V)>("il2cpp_runtime_object_init");
  auto objClass = Fn<V (*)(V)>("il2cpp_object_get_class");
  auto gcNew = Fn<uint32_t (*)(V, bool)>("il2cpp_gchandle_new");
  auto gcTarget = Fn<V (*)(uint32_t)>("il2cpp_gchandle_get_target");
  auto gcFree = Fn<void (*)(uint32_t)>("il2cpp_gchandle_free");
  auto formatExc = Fn<void (*)(V, char*, int)>("il2cpp_format_exception");
  auto paramCount = Fn<uint32_t (*)(V)>("il2cpp_method_get_param_count");
  auto paramName = Fn<const char* (*)(V, uint32_t)>("il2cpp_method_get_param_name");
  auto staticGet = Fn<void (*)(V, V)>("il2cpp_field_static_get_value");
  auto typeName = Fn<char* (*)(V)>("il2cpp_type_get_name");
  auto classType = Fn<V (*)(V)>("il2cpp_class_get_type");
  auto ifree = Fn<void (*)(V)>("il2cpp_free");
  auto methods = Fn<V (*)(V, V*)>("il2cpp_class_get_methods");
  auto methodName = Fn<const char* (*)(V)>("il2cpp_method_get_name");
  auto hasParent = Fn<bool (*)(V, V)>("il2cpp_class_has_parent");
  auto convertArgs = Fn<V (*)(V, V, V*, int, V*)>("il2cpp_runtime_invoke_convert_args");

  Check(init("IL2CPP Root Domain") == 1, "il2cpp_init");
  V domain = domainGet();
  Check(domain != nullptr, "il2cpp_domain_get");
  size_t n = 0;
  V* list = assemblies(domain, &n);
  std::printf("  %zu assemblies\n", n);
  Check(n > 30, "every assembly of Managed opened");
  V core = nullptr, game = nullptr;
  for (size_t i = 0; i < n; ++i) {
    const std::string nm = imageName(asmImage(list[i]));
    if (nm == "UnityEngine.CoreModule.dll") core = asmImage(list[i]);
    if (nm == "Assembly-CSharp.dll") game = asmImage(list[i]);
  }
  Check(core && game, "images named as il2cpp names them (\"X.dll\")");
  if (!core || !game) return 1;
  std::printf("  Assembly-CSharp: %zu classes\n", imageCount(game));
  Check(imageCount(game) > 100, "image class count");
  int named = 0;
  for (size_t i = 0; i < imageCount(game); ++i) if (V k = imageClass(game, i); k && className(k)) ++named;
  Check(named == static_cast<int>(imageCount(game)), "every class of the image resolves");

  V uobj = classFromName(core, "UnityEngine", "Object");
  Check(uobj && std::string(className(uobj)) == "Object" && std::string(classNs(uobj)) == "UnityEngine", "UnityEngine.Object");
  V cached = uobj ? fieldFromName(uobj, "m_CachedPtr") : nullptr;
  Check(cached && fieldOffset(cached) == 16, "m_CachedPtr at offset 16 (after the object header)");
  Check(instSize(uobj) == 24, "UnityEngine.Object instance size 24");
  const int ud = userdataOffset();
  std::printf("  class userdata offset %d\n", ud);
  int marker = 0;
  setUserdata(uobj, &marker);
  Check(ud > 0 && *reinterpret_cast<void**>(static_cast<uint8_t*>(uobj) + ud) == &marker, "class userdata at its offset");
  V mb = classFromName(core, "UnityEngine", "MonoBehaviour");
  Check(mb && hasParent(mb, uobj), "MonoBehaviour derives from UnityEngine.Object");

  V vec3 = classFromName(core, "UnityEngine", "Vector3");
  Check(vec3 && isValuetype(vec3) && !hasRefs(vec3), "Vector3: value type without references");
  V strClass = classFromName(corlib(), "System", "String");
  Check(strClass && hasRefs(strClass), "String has references");

  V s = strNew("héllo");
  Check(s && strLen(s) == 5 && strChars(s)[1] == u'é', "string new/length/chars (UTF-8 in, UTF-16 out)");
  Check(objClass(s) == strClass, "object_get_class of a string");
  V intClass = classFromName(corlib(), "System", "Int32");
  V arr = arrNew(intClass, 7);
  Check(arr && arrLen(arr) == 7 && arrBytes(arr) == 28, "int[7]: length 7, 28 bytes");
  reinterpret_cast<int32_t*>(static_cast<uint8_t*>(arr) + 32)[6] = 42;  // libunity's inline element access
  Check(reinterpret_cast<int32_t*>(static_cast<uint8_t*>(arr) + 32)[6] == 42, "array data at +32");

  V concat = methodFromName(strClass, "Concat", 2);
  V a = strNew("Mono"), b = strNew(" via il2cpp");
  V args[2] = {a, b};
  V exc = nullptr;
  V r = invoke(concat, nullptr, args, &exc);
  Check(r && !exc && strLen(r) == 15, "runtime_invoke String.Concat");
  Check(concat && paramCount(concat) == 2 && paramName(concat, 0) != nullptr, "method params and names");

  V env = classFromName(corlib(), "System", "Environment");
  V pc = methodFromName(env, "get_ProcessorCount", 0);
  V boxed = invoke(pc, nullptr, nullptr, &exc);
  Check(boxed && *static_cast<int32_t*>(unbox(boxed)) > 0, "runtime_invoke returns a boxed int");
  int32_t v = 1234;
  V b2 = box(intClass, &v);
  Check(b2 && *static_cast<int32_t*>(unbox(b2)) == 1234, "value_box / object_unbox");

  V sbClass = classFromName(corlib(), "System.Text", "StringBuilder");
  V sb = objNew(sbClass);
  objInit(sb);
  V append = methodFromName(sbClass, "Append", 1);
  // Append has several 1-argument overloads; use one taking a string.
  void* iter = nullptr;
  while (V m = methods(sbClass, &iter)) {
    if (std::strcmp(methodName(m), "Append") != 0 || paramCount(m) != 1) continue;
    char* tn = typeName(Fn<V (*)(V, uint32_t)>("il2cpp_method_get_param")(m, 0));
    const bool isString = tn && std::strcmp(tn, "System.String") == 0;
    ifree(tn);
    if (isString) { append = m; break; }
  }
  V hello = strNew("abc");
  V aargs[1] = {hello};
  invoke(append, sb, aargs, &exc);
  V toString = methodFromName(sbClass, "ToString", 0);
  V out = invoke(toString, sb, nullptr, &exc);
  Check(out && strLen(out) == 3 && strChars(out)[2] == u'c', "object_new + .ctor + instance methods (StringBuilder)");
  V oargs[1] = {strNew("xyz")};
  V out2 = convertArgs(append, sb, oargs, 1, &exc);
  Check(out2 != nullptr && !exc, "runtime_invoke_convert_args");

  const uint32_t h = gcNew(s, false);
  Check(h && gcTarget(h) == s, "gchandle new/get_target");
  gcFree(h);

  V int32Parse = methodFromName(intClass, "Parse", 1);
  V bad[1] = {strNew("not a number")};
  exc = nullptr;
  invoke(int32Parse, nullptr, bad, &exc);
  char text[512];
  formatExc(exc, text, sizeof(text));
  Check(exc && std::strstr(text, "FormatException"), "a managed exception comes back and formats");
  std::printf("    %.80s\n", text);

  V emptyField = fieldFromName(strClass, "Empty");
  V empty = nullptr;
  staticGet(emptyField, &empty);
  Check(empty && strLen(empty) == 0, "field_static_get_value (String.Empty)");
  char* tn = typeName(classType(vec3));
  Check(tn && std::strcmp(tn, "UnityEngine.Vector3") == 0, "type_get_name");
  ifree(tn);
  // A vtable passed as a class (an object's first word, read inline) is taken as its class.
  V vtableAsClass = *static_cast<V*>(s);
  Check(std::string(className(vtableAsClass)) == "String", "an object's vtable works as its class handle");

  // An enum's underlying type is a type (QualitySettings' ShadowQuality: int).
  V shadowQ = classFromName(core, "UnityEngine", "ShadowQuality");
  V base = shadowQ ? Fn<V (*)(V)>("il2cpp_class_enum_basetype")(shadowQ) : nullptr;
  Check(base && Fn<int (*)(V)>("il2cpp_type_get_type")(base) == 0x08, "class_enum_basetype gives the underlying type (I4)");

  // InternalCalls: managed code calls the native functions through the reverse thunks.
  V mathf = classFromName(core, "UnityEngine", "Mathf");
  V g2l = mathf ? methodFromName(mathf, "GammaToLinearSpace", 1) : nullptr;
  float fin = 1.5f;
  V fargs[1] = {&fin};
  exc = nullptr;
  V fr = g2l ? invoke(g2l, nullptr, fargs, &exc) : nullptr;
  Check(fr && !exc && *static_cast<float*>(unbox(fr)) == 3.25f, "icall with a float argument and result (Mathf.GammaToLinearSpace)");
  V cpot = mathf ? methodFromName(mathf, "ClosestPowerOfTwo", 1) : nullptr;
  int32_t iin = 5;
  V iargs[1] = {&iin};
  V ir = cpot ? invoke(cpot, nullptr, iargs, &exc) : nullptr;
  Check(ir && *static_cast<int32_t*>(unbox(ir)) == 1005, "icall with an int argument (Mathf.ClosestPowerOfTwo)");
  int32_t neg = -3;
  V nargs[1] = {&neg};
  exc = nullptr;
  invoke(cpot, nullptr, nargs, &exc);
  formatExc(exc, text, sizeof(text));
  Check(exc && std::strstr(text, "negative from the icall"), "exception raised inside an icall reaches the managed caller");
  ir = invoke(cpot, nullptr, iargs, &exc);
  Check(ir && *static_cast<int32_t*>(unbox(ir)) == 1005, "the thread is fine after it (icall again)");
  V qs = classFromName(core, "UnityEngine", "QualitySettings");
  V getSh = qs ? methodFromName(qs, "get_shadows", 0) : nullptr;
  V setSh = qs ? methodFromName(qs, "set_shadows", 1) : nullptr;
  V shr = getSh ? invoke(getSh, nullptr, nullptr, &exc) : nullptr;
  int32_t newShadows = 1;
  V sargs[1] = {&newShadows};
  if (setSh) invoke(setSh, nullptr, sargs, &exc);
  Check(shr && *static_cast<int32_t*>(unbox(shr)) == 2 && g_shadows == 1, "icalls with enum argument and result (QualitySettings.shadows)");
  Check(Fn<void* (*)(const char*)>("il2cpp_resolve_icall")("UnityEngine.Mathf::ClosestPowerOfTwo") ==
            reinterpret_cast<void*>(&FakeClosestPowerOfTwo), "resolve_icall gives the registered function");

  // An InternalCall with arguments on the stack (TextGenerator.Populate_Internal_Injected).
  {
    V tg = nullptr;
    for (size_t i = 0; i < n && !tg; ++i) tg = classFromName(asmImage(list[i]), "UnityEngine", "TextGenerator");
    V populate = tg ? methodFromName(tg, "Populate_Internal_Injected", 22) : nullptr;
    if (populate) {
      V self = objNew(tg);
      V str = strNew("text");
      float color[4] = {0.25f, 0.5f, 0.75f, 1.0f};
      float* colorRef = color;
      int32_t fontSize = 31, style = 2, minSize = 7, maxSize = 99, vOver = 1, hOver = 0, anchor = 4;
      float lineSpacing = 1.5f, scale = 2.0f, ex = 640.0f, ey = 480.0f, px = 0.5f, py = 0.25f;
      bool rich = true, best = false, update = true, oob = false, align = true;
      uint32_t error = 0;
      V pargs[22] = {str, nullptr, colorRef, &fontSize, &lineSpacing, &scale, &style, &rich, &best, &minSize, &maxSize,
                     &vOver, &hOver, &update, &anchor, &ex, &ey, &px, &py, &oob, &align, &error};
      exc = nullptr;
      g_populate = {};
      V res = invoke(populate, self, pargs, &exc);
      const auto& p = g_populate;
      const bool ok = res && !exc && *static_cast<bool*>(unbox(res)) && p.self == self && p.str == str && !p.font &&
                      p.color && p.color[1] == 0.5f && p.fontSize == 31 && p.lineSpacing == 1.5f && p.scale == 2.0f &&
                      p.style == 2 && p.rich && !p.best && p.minSize == 7 && p.maxSize == 99 && p.vOver == 1 &&
                      p.hOver == 0 && p.update && p.anchor == 4 && p.ex == 640.0f && p.ey == 480.0f && p.px == 0.5f &&
                      p.py == 0.25f && !p.oob && p.align && error == 0x5a5a;
      if (!ok)
        std::printf("    got fontSize %d style %d rich %d best %d min %d max %d v %d h %d update %d anchor %d oob %d align %d error %#x\n",
                    p.fontSize, p.style, p.rich, p.best, p.minSize, p.maxSize, p.vOver, p.hOver, p.update, p.anchor, p.oob,
                    p.align, error);
      Check(ok, "icall with 23 arguments, 9 on the stack (TextGenerator.Populate)");
    } else {
      std::printf("  (no TextGenerator.Populate_Internal_Injected in these assemblies)\n");
    }
  }

  // UB_INVOKE_BENCH=n: n runtime_invoke calls of a no-argument instance method (as Unity calls Update), to
  // count the Win32 calls each costs (with UB_WIN32_TRACE) and time them.
  if (const char* n = std::getenv("UB_INVOKE_BENCH")) {
    V clear = methodFromName(sbClass, "Clear", 0);
    const int count = std::atoi(n);
    std::fprintf(stderr, "UB_BENCH start\n");
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < count; ++i) { V e = nullptr; invoke(clear, sb, nullptr, &e); }
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    std::fprintf(stderr, "UB_BENCH end\n");
    std::printf("  %d runtime_invoke calls: %lld us (%.2f us each)\n", count, static_cast<long long>(us), double(us) / count);
  }

  // A thread of the engine's own: not attached, il2cpp_thread_current is NULL; attached, it is a thread.
  {
    auto current = Fn<V (*)()>("il2cpp_thread_current");
    auto attach = Fn<V (*)(V)>("il2cpp_thread_attach");
    auto detach = Fn<void (*)(V)>("il2cpp_thread_detach");
    V before = reinterpret_cast<V>(1), after = nullptr, made = nullptr;
    std::thread t([&] {
      threadSetup();
      before = current();
      made = attach(domain);
      after = current();
      V str = strNew("from another thread");
      if (strLen(str) != 19) after = nullptr;
      detach(made);
    });
    t.join();
    Check(before == nullptr, "il2cpp_thread_current is NULL on an unattached thread");
    Check(made && after == made, "il2cpp_thread_attach, then the thread is current and works");
  }

  // UB_WIDE_ICALLS: InternalCalls of the game's Unity assemblies with more than 8 parameters (their last
  // ones go on the stack, where Apple's arm64 convention and Android's AAPCS64 differ).
  if (std::getenv("UB_WIDE_ICALLS")) {
    auto methodFlags = Fn<uint32_t (*)(V, uint32_t*)>("il2cpp_method_get_flags");
    auto methodParam = Fn<V (*)(V, uint32_t)>("il2cpp_method_get_param");
    auto isInstance = Fn<bool (*)(V)>("il2cpp_method_is_instance");
    int found = 0;
    for (size_t i = 0; i < n; ++i) {
      V img = asmImage(list[i]);
      const std::string nm = imageName(img);
      if (nm.rfind("UnityEngine", 0) != 0) continue;
      for (size_t c = 0; c < imageCount(img); ++c) {
        V k = imageClass(img, c);
        void* it = nullptr;
        while (V m = methods(k, &it)) {
          uint32_t iflags = 0;
          methodFlags(m, &iflags);
          const uint32_t count = paramCount(m) + (isInstance(m) ? 1 : 0);
          if (!(iflags & 0x1000) || count <= 8) continue;  // METHOD_IMPL_ATTRIBUTE_INTERNAL_CALL
          std::string line = std::string(classNs(k)) + "." + className(k) + "::" + methodName(m) + "(";
          for (uint32_t p = 0; p < paramCount(m); ++p) {
            char* t = typeName(methodParam(m, p));
            line += (p ? ", " : "") + std::string(t ? t : "?");
            ifree(t);
          }
          std::printf("    wide icall (%u args): %s)\n", count, line.c_str());
          ++found;
        }
      }
    }
    std::printf("  %d InternalCalls with more than 8 arguments\n", found);
  }

  std::printf("  %s (%d failed)\n", g_failures ? "SHIM FAILED" : "SHIM PASSED", g_failures);
  return g_failures ? 1 : 0;
}
