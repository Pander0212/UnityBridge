// SPDX-License-Identifier: GPL-3.0-or-later
// The il2cpp C API on top of Mono: see mono_il2cpp.h.
#include "engine/mono_il2cpp.h"

#include "engine/icall_bridge.h"
#include "engine/il2cpp_intercept.h"
#include "engine/player_prefs.h"
#include "win32/hle.h"

#include <atomic>
#include <chrono>
#include <pthread.h>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace UnityBridge::MonoIl2cpp {
namespace {

ExportLookup g_lookup;
GuestCall g_call = nullptr;
MakeGuestCallback g_makeCallback;
Config g_config;
IcallRegistrar g_icallRegistrar = nullptr;
uint64_t g_domain = 0;
pthread_t g_mainThread {};  // the thread that called il2cpp_init (the engine's main thread)
bool g_mainKnown = false;

std::mutex g_mutex;
std::unordered_map<std::string, uintptr_t> g_exports;
std::map<std::string, void*, std::less<>> g_icalls;
std::vector<uint64_t> g_assemblies;                 // every assembly opened, corlib first
std::unordered_map<uint64_t, std::string> g_imageNames;  // image -> "Name.dll" (il2cpp's form)

void Log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void Log(const char* fmt, ...) {
  char line[600];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  std::fprintf(stderr, "UB_MONO %s\n", line);
}

uintptr_t Export(const char* name) {
  {
    std::scoped_lock lock {g_mutex};
    const auto it = g_exports.find(name);
    if (it != g_exports.end()) return it->second;
  }
  const auto a = g_lookup ? g_lookup(name) : std::nullopt;
  if (!a) Log("Mono has no export %s", name);
  std::scoped_lock lock {g_mutex};
  g_exports[name] = a.value_or(0);
  return a.value_or(0);
}

uint64_t Call(uintptr_t fn, std::initializer_list<uint64_t> args) {
  if (fn == 0) return 0;
  uint64_t a[8] {};
  size_t i = 0;
  for (const uint64_t v : args) if (i < 8) a[i++] = v;
  return g_call(fn, a);
}

// A Mono export, resolved once per call site.
#define MONO(fn) ([] { static const uintptr_t a = Export(#fn); return a; }())
#define M(fn, ...) Call(MONO(fn), {__VA_ARGS__})

template <typename T> uint64_t U(T v) {
  if constexpr (std::is_pointer_v<T>) return reinterpret_cast<uint64_t>(v);
  else return static_cast<uint64_t>(v);
}
template <typename T> T* P(uint64_t v) { return reinterpret_cast<T*>(v); }

// A class handle as the guest gave it: an object's first word is its MonoVTable*, which libunity may
// read inline and pass back as a class. A vtable starts (klass, gc_descr, domain); a class does not
// hold the domain at +16.
uint64_t AsClass(const void* p) {
  if (p == nullptr) return 0;
  const auto* w = static_cast<const uint64_t*>(p);
  if (g_domain != 0 && w[2] == g_domain) return w[0];
  return reinterpret_cast<uint64_t>(p);
}
uint64_t Vtable(uint64_t klass) { return M(mono_class_vtable, g_domain, klass); }

// Strings that must outlive the call (il2cpp returns names it owns).
const char* Intern(const std::string& s) {
  static std::mutex m;
  static std::unordered_map<std::string, std::string*> table;
  std::scoped_lock lock {m};
  auto& slot = table[s];
  if (!slot) slot = new std::string(s);
  return slot->c_str();
}

std::string Basename(const std::string& path) {
  const size_t slash = path.find_last_of("\\/");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

void NoteAssembly(uint64_t assembly) {
  if (!assembly) return;
  std::scoped_lock lock {g_mutex};
  for (const uint64_t a : g_assemblies) if (a == assembly) return;
  g_assemblies.push_back(assembly);
}

void FlushPendingIcalls();

// ---- configuration and start --------------------------------------------------------------------

void Noop() {}
void SetDataDir(const char* dir) { (void)dir; }
void SetTempDir(const char* dir) { (void)dir; }
void SetConfigDir(const char* dir) { (void)dir; }
void SetConfig(const char* exe) { (void)exe; }
void SetConfigUtf16(const char16_t* exe) { (void)exe; }
void SetCommandline(int argc, const char* const* argv, const char* basedir) {
  (void)basedir;
  M(mono_runtime_set_main_args, static_cast<uint64_t>(argc), U(argv));
}
void SetCommandlineUtf16(int argc, const char16_t* const* argv, const char* basedir) { (void)argc; (void)argv; (void)basedir; }
void SetMemoryCallbacks(void* callbacks) { (void)callbacks; }
void RegisterLogCallback(void* cb) { (void)cb; }
void DebuggerSetAgentOptions(const char* options) { (void)options; }
bool IsDebuggerAttached() { return false; }
void SetFindPluginCallback(void* cb) { (void)cb; }
void InstallUnityTls(void* iface) { (void)iface; }

uint64_t OpenAssemblyFile(const std::string& name) {
  std::string file = name;
  if (file.find('\\') == std::string::npos && file.find('/') == std::string::npos) {
    if (file.size() < 4 || (file.compare(file.size() - 4, 4, ".dll") != 0 && file.compare(file.size() - 4, 4, ".exe") != 0))
      file += ".dll";
    file = g_config.managedDir + (g_config.native ? "/" : "\\") + file;
  }
  const uint64_t assembly = M(mono_domain_assembly_open, g_domain, U(file.c_str()));
  NoteAssembly(assembly);
  return assembly;
}

int Init(const char* domainName) {
  if (g_domain) return 1;
  const char* sep = g_config.native ? "/" : "\\";
  const std::string lib = g_config.monoDir + sep + "lib", etc = g_config.monoDir + sep + "etc";
  M(mono_set_dirs, U(lib.c_str()), U(etc.c_str()));
  M(mono_set_assemblies_path, U(g_config.managedDir.c_str()));
  M(mono_config_parse, 0);
  g_domain = M(mono_jit_init_version, U(domainName ? domainName : "Unity Root Domain"), U("v4.0.30319"));
  if (!g_domain) { Log("mono_jit_init_version failed"); return 0; }
  NoteAssembly(M(mono_image_get_assembly, M(mono_get_corlib)));
  g_mainThread = pthread_self();  // il2cpp_init: the engine's main thread
  g_mainKnown = true;
  // il2cpp has every assembly of the build loaded from the start, and Unity finds them by listing the
  // domain's assemblies: open them all.
  int opened = 0;
  if (DIR* d = opendir(g_config.hostManagedDir.c_str())) {
    std::vector<std::string> names;
    while (const dirent* e = readdir(d)) {
      const std::string n = e->d_name;
      if (n.size() > 4 && n.compare(n.size() - 4, 4, ".dll") == 0 && n != "mscorlib.dll") names.push_back(n);
    }
    closedir(d);
    for (const auto& n : names) if (OpenAssemblyFile(n)) ++opened;
  }
  Log("Mono domain %#llx, %d assemblies opened from %s", static_cast<unsigned long long>(g_domain), opened,
      g_config.managedDir.c_str());
  FlushPendingIcalls();
  return 1;
}
int InitUtf16(const char16_t* domainName) { (void)domainName; return Init(nullptr); }
void Shutdown() { M(mono_jit_cleanup, g_domain); }

// ---- memory -------------------------------------------------------------------------------------

void* Alloc(size_t size) { return P<void>(M(mono_unity_alloc, size)); }
void Free(void* p) { if (p) M(mono_unity_g_free, U(p)); }

// ---- domain, assemblies, images -----------------------------------------------------------------

uint64_t DomainGet() { return g_domain ? g_domain : M(mono_domain_get); }
uint64_t DomainAssemblyOpen(uint64_t domain, const char* name) {
  (void)domain;
  if (!name) return 0;
  std::string want = name;
  if (want.size() > 4 && (want.compare(want.size() - 4, 4, ".dll") == 0)) want.resize(want.size() - 4);
  std::vector<uint64_t> list;
  {
    std::scoped_lock lock {g_mutex};
    list = g_assemblies;
  }
  for (const uint64_t a : list) {
    const char* n = P<const char>(M(mono_image_get_name, M(mono_assembly_get_image, a)));
    if (n && want == n) return a;
  }
  return OpenAssemblyFile(name);
}
const uint64_t* DomainGetAssemblies(uint64_t domain, size_t* size) {
  (void)domain;
  static std::vector<uint64_t> copy;
  std::scoped_lock lock {g_mutex};
  copy = g_assemblies;
  if (size) *size = copy.size();
  return copy.data();
}
uint64_t AssemblyGetImage(uint64_t a) { return M(mono_assembly_get_image, a); }
uint64_t ImageGetAssembly(uint64_t i) { return M(mono_image_get_assembly, i); }
const char* ImageGetName(uint64_t image) {
  {
    std::scoped_lock lock {g_mutex};
    const auto it = g_imageNames.find(image);
    if (it != g_imageNames.end()) return it->second.c_str();
  }
  const char* file = P<const char>(M(mono_image_get_filename, image));
  std::string name = file ? Basename(file) : std::string(P<const char>(M(mono_image_get_name, image)) ?: "");
  std::scoped_lock lock {g_mutex};
  return g_imageNames.emplace(image, name).first->second.c_str();
}
const char* ImageGetFilename(uint64_t image) { return P<const char>(M(mono_image_get_filename, image)); }
size_t ImageGetClassCount(uint64_t image) { return M(mono_image_get_table_rows, image, 2 /* TYPEDEF */); }
uint64_t ImageGetClass(uint64_t image, size_t index) { return M(mono_class_get, image, 0x02000000u | (index + 1)); }
uint64_t ImageGetEntryPoint(uint64_t image) {
  const uint32_t token = static_cast<uint32_t>(M(mono_image_get_entry_point, image));
  return token ? M(mono_get_method, image, token, 0) : 0;
}
uint64_t GetCorlib() { return M(mono_get_corlib); }

// ---- classes ------------------------------------------------------------------------------------

uint64_t ClassFromName(uint64_t image, const char* ns, const char* name) { return M(mono_class_from_name, image, U(ns), U(name)); }
uint64_t ClassFromType(uint64_t type) { return M(mono_class_from_mono_type, type); }
uint64_t ClassFromSystemType(uint64_t reflectionType) {
  return reflectionType ? M(mono_class_from_mono_type, M(mono_reflection_type_get_type, reflectionType)) : 0;
}
const char* ClassGetName(const void* k) { return P<const char>(M(mono_class_get_name, AsClass(k))); }
const char* ClassGetNamespace(const void* k) { return P<const char>(M(mono_class_get_namespace, AsClass(k))); }
uint64_t ClassGetImage(const void* k) { return M(mono_class_get_image, AsClass(k)); }
const char* ClassGetAssemblyName(const void* k) {
  const std::string n = ImageGetName(ClassGetImage(k));
  return Intern(n.size() > 4 && n.compare(n.size() - 4, 4, ".dll") == 0 ? n.substr(0, n.size() - 4) : n);
}
uint64_t ClassGetParent(const void* k) { return M(mono_class_get_parent, AsClass(k)); }
uint64_t ClassGetElementClass(const void* k) { return M(mono_class_get_element_class, AsClass(k)); }
uint64_t ClassGetDeclaringType(const void* k) { return M(mono_class_get_nesting_type, AsClass(k)); }
int ClassGetRank(const void* k) { return static_cast<int>(M(mono_class_get_rank, AsClass(k))); }
uint64_t ClassGetType(const void* k) { return M(mono_class_get_type, AsClass(k)); }
uint32_t ClassGetTypeToken(const void* k) { return static_cast<uint32_t>(M(mono_class_get_type_token, AsClass(k))); }
int ClassGetFlags(const void* k) { return static_cast<int>(M(mono_class_get_flags, AsClass(k))); }
bool ClassIsValuetype(const void* k) { return M(mono_class_is_valuetype, AsClass(k)) & 0xff; }
bool ClassIsEnum(const void* k) { return M(mono_class_is_enum, AsClass(k)) & 0xff; }
bool ClassIsInterface(const void* k) { return M(mono_unity_class_is_interface, AsClass(k)) & 0xff; }
bool ClassIsAbstract(const void* k) { return M(mono_unity_class_is_abstract, AsClass(k)) & 0xff; }
bool ClassIsGeneric(const void* k) { return M(mono_class_is_generic, AsClass(k)) & 0xff; }
bool ClassIsInflated(const void* k) { return M(mono_class_is_inflated, AsClass(k)) & 0xff; }
bool ClassIsBlittable(const void* k) { return M(mono_class_is_blittable, AsClass(k)) & 0xff; }
// il2cpp_class_enum_basetype gives the underlying *type* (const Il2CppType*), as Mono's does.
uint64_t ClassEnumBasetype(const void* k) { return M(mono_class_enum_basetype, AsClass(k)); }
int32_t ClassInstanceSize(const void* k) { return static_cast<int32_t>(M(mono_class_instance_size, AsClass(k))); }
int32_t ClassValueSize(const void* k, uint32_t* align) { return static_cast<int32_t>(M(mono_class_value_size, AsClass(k), U(align))); }
int ClassArrayElementSize(const void* k) { return static_cast<int>(M(mono_class_array_element_size, AsClass(k))); }
bool ClassIsSubclassOf(const void* k, const void* c, bool interfaces) {
  return M(mono_class_is_subclass_of, AsClass(k), AsClass(c), interfaces ? 1u : 0u) & 0xff;
}
bool ClassHasParent(const void* k, const void* parent) { return ClassIsSubclassOf(k, parent, false); }
bool ClassIsAssignableFrom(const void* k, const void* o) { return M(mono_class_is_assignable_from, AsClass(k), AsClass(o)) & 0xff; }
uint64_t ClassGetFields(const void* k, void** iter) { return M(mono_class_get_fields, AsClass(k), U(iter)); }
uint64_t ClassGetMethods(const void* k, void** iter) { return M(mono_class_get_methods, AsClass(k), U(iter)); }
uint64_t ClassGetProperties(const void* k, void** iter) { return M(mono_class_get_properties, AsClass(k), U(iter)); }
uint64_t ClassGetEvents(const void* k, void** iter) { return M(mono_class_get_events, AsClass(k), U(iter)); }
uint64_t ClassGetInterfaces(const void* k, void** iter) { return M(mono_class_get_interfaces, AsClass(k), U(iter)); }
uint64_t ClassGetNestedTypes(const void* k, void** iter) { return M(mono_class_get_nested_types, AsClass(k), U(iter)); }
size_t ClassNumFields(const void* k) { return M(mono_class_num_fields, AsClass(k)); }
uint64_t ClassGetFieldFromName(const void* k, const char* n) { return M(mono_class_get_field_from_name, AsClass(k), U(n)); }
uint64_t ClassGetMethodFromName(const void* k, const char* n, int argc) {
  return M(mono_class_get_method_from_name, AsClass(k), U(n), static_cast<uint64_t>(static_cast<int64_t>(argc)));
}
uint64_t ClassGetPropertyFromName(const void* k, const char* n) { return M(mono_class_get_property_from_name, AsClass(k), U(n)); }
int ClassGetUserdataOffset() { return static_cast<int>(M(mono_class_get_userdata_offset)); }
void ClassSetUserdata(const void* k, void* data) { M(mono_class_set_userdata, AsClass(k), U(data)); }
// A reference type has references; a value type if one of its instance fields does.
bool ClassHasReferences(const void* k) {
  const uint64_t klass = AsClass(k);
  if (!(M(mono_class_is_valuetype, klass) & 0xff)) return true;
  void* iter = nullptr;
  while (const uint64_t f = M(mono_class_get_fields, klass, U(&iter))) {
    if (M(mono_field_get_flags, f) & 0x10 /* static */) continue;
    const uint64_t t = M(mono_field_get_type, f);
    const int kind = static_cast<int>(M(mono_type_get_type, t));
    switch (kind) {
    case 0x0e: case 0x12: case 0x14: case 0x1c: case 0x1d: case 0x15 /* generic inst: decided below */:
      if (kind != 0x15) return true;
      [[fallthrough]];
    case 0x11: {
      const uint64_t fc = M(mono_class_from_mono_type, t);
      if (!(M(mono_class_is_valuetype, fc) & 0xff)) return true;
      if (fc != klass && ClassHasReferences(P<void>(fc))) return true;
      break;
    }
    default: break;
    }
  }
  return false;
}
size_t ClassGetBitmapSize(const void* k) { (void)k; return 0; }
void ClassGetBitmap(const void* k, size_t* bitmap) { (void)k; (void)bitmap; }
bool ClassHasAttribute(const void* k, const void* attr) {
  const uint64_t info = M(mono_custom_attrs_from_class, AsClass(k));
  if (!info) return false;
  const bool has = M(mono_custom_attrs_has_attr, info, AsClass(attr)) & 0xff;
  M(mono_custom_attrs_free, info);
  return has;
}
void RuntimeClassInit(const void* k) { M(mono_runtime_class_init, Vtable(AsClass(k))); }

// ---- arrays -------------------------------------------------------------------------------------

uint64_t ArrayClassGet(const void* element, uint32_t rank) { return M(mono_array_class_get, AsClass(element), rank); }
uint64_t BoundedArrayClassGet(const void* element, uint32_t rank, bool bounded) {
  return M(mono_bounded_array_class_get, AsClass(element), rank, bounded ? 1u : 0u);
}
uint32_t ArrayLength(uint64_t array) { return static_cast<uint32_t>(M(mono_array_length, array)); }
uint32_t ArrayGetByteLength(uint64_t array) {
  const uint64_t klass = M(mono_object_get_class, array);
  return static_cast<uint32_t>(M(mono_array_length, array) * M(mono_array_element_size, klass));
}
uint64_t ArrayNew(const void* element, uint64_t length) { return M(mono_array_new, g_domain, AsClass(element), length); }
uint64_t ArrayNewSpecific(const void* arrayClass, uint64_t length) {
  return M(mono_array_new_specific, Vtable(AsClass(arrayClass)), length);
}
uint64_t ArrayNewFull(const void* arrayClass, uint64_t* lengths, uint64_t* lowerBounds) {
  return M(mono_array_new_full, g_domain, AsClass(arrayClass), U(lengths), U(lowerBounds));
}
int ArrayElementSize(const void* arrayClass) { return static_cast<int>(M(mono_array_element_size, AsClass(arrayClass))); }

// ---- objects, strings, boxing -------------------------------------------------------------------

uint64_t ObjectNew(const void* k) { return M(mono_object_new, g_domain, AsClass(k)); }
uint64_t ObjectGetClass(uint64_t obj) { return obj ? M(mono_object_get_class, obj) : 0; }
uint32_t ObjectGetSize(uint64_t obj) { return static_cast<uint32_t>(M(mono_object_get_size, obj)); }
uint64_t ObjectGetVirtualMethod(uint64_t obj, uint64_t method) { return M(mono_object_get_virtual_method, obj, method); }
void* ObjectUnbox(uint64_t obj) { return P<void>(M(mono_object_unbox, obj)); }
uint64_t ValueBox(const void* k, void* data) { return M(mono_value_box, g_domain, AsClass(k), U(data)); }
void RuntimeObjectInit(uint64_t obj) { M(mono_runtime_object_init, obj); }
void RuntimeObjectInitException(uint64_t obj, uint64_t* exc) {
  const uint64_t ctor = M(mono_class_get_method_from_name, M(mono_object_get_class, obj), U(".ctor"), 0);
  if (ctor) M(mono_runtime_invoke, ctor, obj, 0, U(exc));
  else if (exc) *exc = 0;
}

uint64_t StringNew(const char* s) { return M(mono_string_new, g_domain, U(s ? s : "")); }
uint64_t StringNewLen(const char* s, uint32_t len) { return M(mono_string_new_len, g_domain, U(s), len); }
uint64_t StringNewUtf16(const char16_t* s, int32_t len) { return M(mono_string_new_utf16, g_domain, U(s), static_cast<uint64_t>(len)); }
uint64_t StringNewWrapper(const char* s) { return M(mono_string_new_wrapper, U(s ? s : "")); }
int32_t StringLength(uint64_t s) { return s ? *P<int32_t>(s + 16) : 0; }
char16_t* StringChars(uint64_t s) { return s ? P<char16_t>(s + 20) : nullptr; }
uint64_t StringIntern(uint64_t s) { return M(mono_string_intern, s); }
uint64_t StringIsInterned(uint64_t s) { return M(mono_string_is_interned, s); }

// ---- fields, methods, properties, types ---------------------------------------------------------

int FieldGetFlags(uint64_t f) { return static_cast<int>(M(mono_field_get_flags, f)); }
const char* FieldGetName(uint64_t f) { return P<const char>(M(mono_field_get_name, f)); }
uint64_t FieldGetParent(uint64_t f) { return M(mono_field_get_parent, f); }
size_t FieldGetOffset(uint64_t f) { return M(mono_field_get_offset, f); }
uint64_t FieldGetType(uint64_t f) { return M(mono_field_get_type, f); }
void FieldGetValue(uint64_t obj, uint64_t f, void* value) { M(mono_field_get_value, obj, f, U(value)); }
void FieldSetValue(uint64_t obj, uint64_t f, void* value) { M(mono_field_set_value, obj, f, U(value)); }
uint64_t FieldGetValueObject(uint64_t f, uint64_t obj) { return M(mono_field_get_value_object, g_domain, f, obj); }
void FieldSetValueObject(uint64_t obj, uint64_t f, uint64_t value) {
  const uint64_t t = M(mono_field_get_type, f);
  const uint64_t fc = M(mono_class_from_mono_type, t);
  if (M(mono_class_is_valuetype, fc) & 0xff) M(mono_field_set_value, obj, f, M(mono_object_unbox, value));
  else M(mono_field_set_value, obj, f, U(&value));
}
void FieldStaticGetValue(uint64_t f, void* value) { M(mono_field_static_get_value, Vtable(M(mono_field_get_parent, f)), f, U(value)); }
void FieldStaticSetValue(uint64_t f, void* value) { M(mono_field_static_set_value, Vtable(M(mono_field_get_parent, f)), f, U(value)); }
bool FieldHasAttribute(uint64_t f, const void* attr) {
  const uint64_t info = M(mono_custom_attrs_from_field, M(mono_field_get_parent, f), f);
  if (!info) return false;
  const bool has = M(mono_custom_attrs_has_attr, info, AsClass(attr)) & 0xff;
  M(mono_custom_attrs_free, info);
  return has;
}

uint64_t MethodGetClass(uint64_t m) { return M(mono_method_get_class, m); }
const char* MethodGetName(uint64_t m) { return P<const char>(M(mono_method_get_name, m)); }
uint32_t MethodGetFlags(uint64_t m, uint32_t* iflags) { return static_cast<uint32_t>(M(mono_method_get_flags, m, U(iflags))); }
uint32_t MethodGetToken(uint64_t m) { return static_cast<uint32_t>(M(mono_method_get_token, m)); }
bool MethodIsInstance(uint64_t m) { return !(M(mono_method_get_flags, m, 0) & 0x10); }
bool MethodIsGeneric(uint64_t m) { (void)m; return false; }
bool MethodIsInflated(uint64_t m) { (void)m; return false; }
uint32_t MethodGetParamCount(uint64_t m) { return static_cast<uint32_t>(M(mono_signature_get_param_count, M(mono_method_signature, m))); }
uint64_t MethodGetReturnType(uint64_t m) { return M(mono_signature_get_return_type, M(mono_method_signature, m)); }
uint64_t MethodGetParam(uint64_t m, uint32_t index) {
  const uint64_t sig = M(mono_method_signature, m);
  void* iter = nullptr;
  uint64_t t = 0;
  for (uint32_t i = 0; i <= index; ++i) if (!(t = M(mono_signature_get_params, sig, U(&iter)))) return 0;
  return t;
}
const char* MethodGetParamName(uint64_t m, uint32_t index) {
  const uint32_t n = MethodGetParamCount(m);
  if (index >= n) return nullptr;
  std::vector<uint64_t> names(n + 1, 0);
  M(mono_method_get_param_names, m, U(names.data()));
  return P<const char>(names[index]);
}
uint64_t MethodGetObject(uint64_t m, const void* refclass) { return M(mono_method_get_object, g_domain, m, AsClass(refclass)); }
// A System.Reflection.MonoMethod: header, then its MonoMethod*.
uint64_t MethodGetFromReflection(uint64_t reflectionMethod) { return reflectionMethod ? *P<uint64_t>(reflectionMethod + 16) : 0; }
bool MethodHasAttribute(uint64_t m, const void* attr) {
  const uint64_t info = M(mono_custom_attrs_from_method, m);
  if (!info) return false;
  const bool has = M(mono_custom_attrs_has_attr, info, AsClass(attr)) & 0xff;
  M(mono_custom_attrs_free, info);
  return has;
}

uint32_t PropertyGetFlags(uint64_t p) { return static_cast<uint32_t>(M(mono_property_get_flags, p)); }
uint64_t PropertyGetGetMethod(uint64_t p) { return M(mono_property_get_get_method, p); }
uint64_t PropertyGetSetMethod(uint64_t p) { return M(mono_property_get_set_method, p); }
const char* PropertyGetName(uint64_t p) { return P<const char>(M(mono_property_get_name, p)); }
uint64_t PropertyGetParent(uint64_t p) { return M(mono_property_get_parent, p); }

int TypeGetType(uint64_t t) { return static_cast<int>(M(mono_type_get_type, t)); }
uint32_t TypeGetAttrs(uint64_t t) { return static_cast<uint32_t>(M(mono_type_get_attrs, t)); }
bool TypeIsByref(uint64_t t) { return M(mono_type_is_byref, t) & 0xff; }
bool TypeEquals(uint64_t a, uint64_t b) { return M(mono_metadata_type_equal, a, b) & 0xff; }
uint64_t TypeGetObject(uint64_t t) { return M(mono_type_get_object, g_domain, t); }
char* TypeGetName(uint64_t t) { return P<char>(M(mono_type_get_name, t)); }
char* TypeGetAssemblyQualifiedName(uint64_t t) { return P<char>(M(mono_type_get_name_full, t, 3 /* assembly qualified */)); }
uint64_t TypeGetClassOrElementClass(uint64_t t) {
  const int kind = TypeGetType(t);
  const uint64_t k = M(mono_class_from_mono_type, t);
  return (kind == 0x14 || kind == 0x1d) ? M(mono_class_get_element_class, k) : k;
}

// ---- invocation and exceptions ------------------------------------------------------------------

// ---- GPU load (M11) ------------------------------------------------------------------------------
// A PC game's graphics settings are a desktop GPU's: Town of Temptation renders through five HDR cameras
// with MSAA, one into a 2560x1600 render texture with 4x MSAA, and the iPhone's GPU was busy 100 % at
// 28-33 ms a frame, throttling (run 161). Every few seconds, on the engine's main thread (inside a
// runtime_invoke, where Unity's API may be called), Unity's own API turns those off: allowHDR and allowMSAA
// of every camera, antiAliasing of every render texture (released first, recreated without MSAA on its next
// use), and m_MSAA / m_SupportsHDR of the render pipeline asset (LWRP/URP). UB_GPU_DESKTOP keeps them.

thread_local bool t_inTweak = false;

uint64_t CoreImage() {
  static uint64_t core = 0;
  if (core) return core;
  std::vector<uint64_t> assemblies;
  {
    std::scoped_lock lock {g_mutex};
    assemblies = g_assemblies;
  }
  for (const uint64_t a : assemblies) {
    const uint64_t img = M(mono_assembly_get_image, a);
    const char* name = img ? P<const char>(M(mono_image_get_name, img)) : nullptr;
    if (name && std::strcmp(name, "UnityEngine.CoreModule") == 0) return core = img;
  }
  return 0;
}

uint64_t FieldInHierarchy(uint64_t klass, const char* name) {
  for (uint64_t k = klass; k; k = M(mono_class_get_parent, k))
    if (const uint64_t f = M(mono_class_get_field_from_name, k, U(name))) return f;
  return 0;
}

uint64_t InvokeQuiet(uint64_t method, uint64_t obj, void** args) {
  uint64_t exc = 0;
  const uint64_t r = method ? M(mono_runtime_invoke, method, obj, U(args), U(&exc)) : 0;
  return exc ? 0 : r;
}

void ReduceGpuLoad() {
  const uint64_t core = CoreImage();
  if (!core) return;
  static int logs = 0;
  // Cameras: allowHDR, allowMSAA.
  const uint64_t camera = M(mono_class_from_name, core, U("UnityEngine"), U("Camera"));
  const uint64_t allCameras = camera ? M(mono_class_get_method_from_name, camera, U("get_allCameras"), 0) : 0;
  const uint64_t getHdr = camera ? M(mono_class_get_method_from_name, camera, U("get_allowHDR"), 0) : 0;
  const uint64_t setHdr = camera ? M(mono_class_get_method_from_name, camera, U("set_allowHDR"), 1) : 0;
  const uint64_t getMsaa = camera ? M(mono_class_get_method_from_name, camera, U("get_allowMSAA"), 0) : 0;
  const uint64_t setMsaa = camera ? M(mono_class_get_method_from_name, camera, U("set_allowMSAA"), 1) : 0;
  int cameras = 0;
  if (const uint64_t array = InvokeQuiet(allCameras, 0, nullptr)) {
    const uint64_t n = M(mono_array_length, array);
    for (uint64_t i = 0; i < n; ++i) {
      const uint64_t cam = reinterpret_cast<const uint64_t*>(array + 32)[i];
      if (!cam) continue;
      const uint64_t hdr = InvokeQuiet(getHdr, cam, nullptr), msaa = InvokeQuiet(getMsaa, cam, nullptr);
      const bool on = (hdr && *P<uint8_t>(M(mono_object_unbox, hdr))) || (msaa && *P<uint8_t>(M(mono_object_unbox, msaa)));
      if (!on) continue;
      uint8_t off = 0;
      void* args[1] = {&off};
      InvokeQuiet(setHdr, cam, args);
      InvokeQuiet(setMsaa, cam, args);
      ++cameras;
    }
  }
  // Render textures with MSAA.
  int textures = 0;
  const uint64_t rt = M(mono_class_from_name, core, U("UnityEngine"), U("RenderTexture"));
  const uint64_t resources = M(mono_class_from_name, core, U("UnityEngine"), U("Resources"));
  const uint64_t findAll = resources ? M(mono_class_get_method_from_name, resources, U("FindObjectsOfTypeAll"), 1) : 0;
  if (rt && findAll) {
    uint64_t type = M(mono_type_get_object, g_domain, M(mono_class_get_type, rt));
    void* args[1] = {P<void>(type)};
    if (const uint64_t array = InvokeQuiet(findAll, 0, args)) {
      const uint64_t getAa = M(mono_class_get_method_from_name, rt, U("get_antiAliasing"), 0);
      const uint64_t setAa = M(mono_class_get_method_from_name, rt, U("set_antiAliasing"), 1);
      const uint64_t release = M(mono_class_get_method_from_name, rt, U("Release"), 0);
      const uint64_t n = M(mono_array_length, array);
      for (uint64_t i = 0; i < n; ++i) {
        const uint64_t tex = reinterpret_cast<const uint64_t*>(array + 32)[i];
        const uint64_t aa = tex ? InvokeQuiet(getAa, tex, nullptr) : 0;
        if (!aa || *P<int32_t>(M(mono_object_unbox, aa)) <= 1) continue;
        InvokeQuiet(release, tex, nullptr);
        int32_t one = 1;
        void* a1[1] = {&one};
        InvokeQuiet(setAa, tex, a1);
        ++textures;
      }
    }
  }
  // The render pipeline asset (LWRP/URP): MSAA and HDR.
  int pipeline = 0;
  const uint64_t gs = M(mono_class_from_name, core, U("UnityEngine.Rendering"), U("GraphicsSettings"));
  const uint64_t getAsset = gs ? M(mono_class_get_method_from_name, gs, U("get_renderPipelineAsset"), 0) : 0;
  if (const uint64_t asset = InvokeQuiet(getAsset, 0, nullptr)) {
    const uint64_t klass = M(mono_object_get_class, asset);
    if (const uint64_t f = FieldInHierarchy(klass, "m_MSAA")) {
      int32_t v = 0;
      M(mono_field_get_value, asset, f, U(&v));
      if (v > 1) { v = 1; M(mono_field_set_value, asset, f, U(&v)); ++pipeline; }
    }
    if (const uint64_t f = FieldInHierarchy(klass, "m_SupportsHDR")) {
      uint8_t v = 0;
      M(mono_field_get_value, asset, f, U(&v));
      if (v) { v = 0; M(mono_field_set_value, asset, f, U(&v)); ++pipeline; }
    }
  }
  if ((cameras || textures || pipeline) && logs++ < 20)
    Log("GPU load: HDR and MSAA off for %d camera(s), MSAA off for %d render texture(s), %d pipeline setting(s) off",
        cameras, textures, pipeline);
}

void MaybeReduceGpuLoad() {
  static const bool desktop = std::getenv("UB_GPU_DESKTOP") != nullptr;
  if (desktop || t_inTweak || !g_mainKnown || !pthread_equal(pthread_self(), g_mainThread)) return;
  static uint32_t calls = 0;
  if ((++calls & 1023) != 0) return;
  static std::chrono::steady_clock::time_point next {};
  const auto now = std::chrono::steady_clock::now();
  if (now < next) return;
  next = now + std::chrono::seconds(3);
  t_inTweak = true;
  ReduceGpuLoad();
  t_inTweak = false;
}

uint64_t RuntimeInvoke(uint64_t m, void* obj, void** params, uint64_t* exc) {
  MaybeReduceGpuLoad();
  return M(mono_runtime_invoke, m, U(obj), U(params), U(exc));
}
uint64_t RuntimeInvokeConvertArgs(uint64_t m, void* obj, uint64_t* args, int count, uint64_t* exc) {
  const uint64_t objectClass = M(mono_get_object_class);
  const uint64_t array = M(mono_array_new, g_domain, objectClass, static_cast<uint64_t>(count));
  for (int i = 0; i < count; ++i) M(mono_gc_wbarrier_set_arrayref, array, array + 32 + 8 * static_cast<uint64_t>(i), args[i]);
  return M(mono_runtime_invoke_array, m, U(obj), array, U(exc));
}
// Inside an InternalCall the raise goes back through the thunk (IcallBridge::RaiseFromIcall); elsewhere
// (no managed frame between) Mono raises it itself.
void RaiseException(uint64_t exc) {
  if (!IcallBridge::RaiseFromIcall(exc)) M(mono_raise_exception, exc);
}
uint64_t ExceptionFromNameMsg(uint64_t image, const char* ns, const char* name, const char* msg) {
  return M(mono_exception_from_name_msg, image, U(ns), U(name), U(msg));
}
uint64_t GetExceptionArgumentNull(const char* arg) { return M(mono_get_exception_argument_null, U(arg)); }
void CopyManaged(uint64_t str, char* out, int size) {
  if (!out || size <= 0) return;
  out[0] = 0;
  if (!str) return;
  char* utf8 = P<char>(M(mono_string_to_utf8, str));
  if (!utf8) return;
  std::snprintf(out, static_cast<size_t>(size), "%s", utf8);
  M(mono_free, U(utf8));
}
void FormatException(uint64_t ex, char* out, int size) {
  uint64_t exc = 0;
  CopyManaged(ex ? M(mono_object_to_string, ex, U(&exc)) : 0, out, size);
}
void FormatStackTrace(uint64_t ex, char* out, int size) {
  if (out && size > 0) out[0] = 0;
  if (!ex) return;
  const uint64_t prop = M(mono_class_get_property_from_name, M(mono_get_exception_class), U("StackTrace"));
  const uint64_t get = prop ? M(mono_property_get_get_method, prop) : 0;
  uint64_t exc = 0;
  CopyManaged(get ? M(mono_runtime_invoke, get, ex, 0, U(&exc)) : 0, out, size);
}
void UnhandledException(uint64_t ex) { M(mono_print_unhandled_exception, ex); }
void RuntimeUnhandledExceptionPolicySet(int policy) { M(mono_runtime_unhandled_exception_policy_set, static_cast<uint64_t>(policy)); }

// ---- icalls -------------------------------------------------------------------------------------
// libunity registers its InternalCalls as native functions. Mono calls them from JIT code with the
// Microsoft x64 convention, so each goes to Mono as a reverse thunk (IcallBridge) whose argument kinds come
// from the managed declaration, read through this layer's own il2cpp API (Il2cppIntercept::DeriveSignature).
// Registrations made before il2cpp_init wait for the assemblies.

std::vector<std::pair<std::string, void*>> g_pendingIcalls;
struct IcallStats { size_t registered = 0, absent = 0, failed = 0; } g_icallStats;

void RegisterIcallThunk(const char* name, void* fn) {
  // Unity's JNI PlayerPrefs leak under Husk (M8): the native ones take their place here too.
  if (void* native = PlayerPrefs::Replacement(name)) fn = native;
  if (g_config.native) {  // Mono calls the function directly
#if defined(__aarch64__)
    // libunity is an Android library: AAPCS64, not Apple's arm64 convention (scripts/mono-patches/0002;
    // on Linux the two are the same unless a test forces Apple's).
    // UB_MONO_NO_AAPCS (tests): register as an ordinary InternalCall.
    static const uintptr_t aapcs = std::getenv("UB_MONO_NO_AAPCS") ? 0 : Export("mono_add_internal_call_aapcs");
    if (aapcs) {
      Call(aapcs, {U(name), U(fn)});
      ++g_icallStats.registered;
      return;
    }
#endif
    M(mono_add_internal_call, U(name), U(fn));
    ++g_icallStats.registered;
    return;
  }
  std::string error;
  const auto sig = Il2cppIntercept::DeriveSignature(name, &error);
  if (!sig) {
    const bool absent = error.find("in the metadata") != std::string::npos;  // stripped or never declared
    if (absent) ++g_icallStats.absent;
    else {
      static const bool all = std::getenv("UB_MONO_ICALL_LOG") != nullptr;
      if (g_icallStats.failed++ < 20 || all) Log("icall %s not bridged: %s", name, error.c_str());
    }
    return;
  }
  const auto stub = IcallBridge::Make(reinterpret_cast<uintptr_t>(fn), *sig);
  if (!stub) { if (g_icallStats.failed++ < 20) Log("icall %s: no thunk slot", name); return; }
  M(mono_add_internal_call, U(name), *stub);
  ++g_icallStats.registered;
}

void AddInternalCall(const char* name, void* fn) {
  if (!name) return;
  {
    std::scoped_lock lock {g_mutex};
    g_icalls[name] = fn;
    if (g_domain == 0) { g_pendingIcalls.emplace_back(name, fn); return; }
  }
  if (g_icallRegistrar) g_icallRegistrar(name, fn);
}

void FlushPendingIcalls() {
  std::vector<std::pair<std::string, void*>> pending;
  {
    std::scoped_lock lock {g_mutex};
    pending.swap(g_pendingIcalls);
  }
  for (const auto& [name, fn] : pending) if (g_icallRegistrar) g_icallRegistrar(name.c_str(), fn);
  if (!pending.empty())
    Log("icalls: %zu registered with thunks, %zu not in the assemblies, %zu not bridgeable", g_icallStats.registered,
        g_icallStats.absent, g_icallStats.failed);
}
void* ResolveIcall(const char* name) {
  std::scoped_lock lock {g_mutex};
  const auto it = g_icalls.find(std::string_view(name ? name : ""));
  return it == g_icalls.end() ? nullptr : it->second;
}

// ---- GC, handles, monitors, threads -------------------------------------------------------------

void GcCollect(int gen) { M(mono_gc_collect, static_cast<uint64_t>(gen)); }
int32_t GcCollectALittle() { return static_cast<int32_t>(M(mono_gc_collect_a_little)); }
void GcDisable() { M(mono_unity_gc_disable); }
void GcEnable() { M(mono_unity_gc_enable); }
bool GcIsDisabled() { return M(mono_unity_gc_is_disabled) & 0xff; }
int64_t GcGetHeapSize() { return static_cast<int64_t>(M(mono_gc_get_heap_size)); }
int64_t GcGetUsedSize() { return static_cast<int64_t>(M(mono_gc_get_used_size)); }
bool GcIsIncremental() { return M(mono_gc_is_incremental) & 0xff; }
int64_t GcGetMaxTimeSliceNs() { return static_cast<int64_t>(M(mono_gc_get_max_time_slice_ns)); }
void GcSetMaxTimeSliceNs(int64_t ns) { M(mono_gc_set_max_time_slice_ns, static_cast<uint64_t>(ns)); }
bool GcHasStrictWbarriers() { return false; }
void GcSetExternalTracker(void* fn) { (void)fn; }
void GcWbarrierSetField(uint64_t obj, void** target, uint64_t value) { M(mono_gc_wbarrier_set_field, obj, U(target), value); }

uint32_t GchandleNew(uint64_t obj, bool pinned) { return static_cast<uint32_t>(M(mono_gchandle_new, obj, pinned ? 1u : 0u)); }
uint32_t GchandleNewWeakref(uint64_t obj, bool track) { return static_cast<uint32_t>(M(mono_gchandle_new_weakref, obj, track ? 1u : 0u)); }
uint64_t GchandleGetTarget(uint32_t h) { return M(mono_gchandle_get_target, h); }
void GchandleFree(uint32_t h) { M(mono_gchandle_free, h); }

void MonitorEnter(uint64_t obj) { M(mono_monitor_enter, obj); }
void MonitorExit(uint64_t obj) { M(mono_monitor_exit, obj); }
bool MonitorTryEnter(uint64_t obj, uint32_t timeout) { return M(mono_monitor_try_enter, obj, timeout) & 0xff; }
// Monitor.Wait/Pulse/PulseAll through managed code (Mono exports no C entry for them).
uint64_t MonitorMethod(const char* name, int argc) {
  const uint64_t klass = M(mono_class_from_name, M(mono_get_corlib), U("System.Threading"), U("Monitor"));
  return klass ? M(mono_class_get_method_from_name, klass, U(name), static_cast<uint64_t>(argc)) : 0;
}
void MonitorPulse(uint64_t obj) {
  static const uint64_t m = MonitorMethod("Pulse", 1);
  void* args[] = {P<void>(obj)};
  uint64_t exc = 0;
  M(mono_runtime_invoke, m, 0, U(args), U(&exc));
}
void MonitorPulseAll(uint64_t obj) {
  static const uint64_t m = MonitorMethod("PulseAll", 1);
  void* args[] = {P<void>(obj)};
  uint64_t exc = 0;
  M(mono_runtime_invoke, m, 0, U(args), U(&exc));
}
bool MonitorTryWait(uint64_t obj, uint32_t timeout) {
  static const uint64_t m = MonitorMethod("Wait", 2);
  int32_t ms = static_cast<int32_t>(timeout);
  void* args[] = {P<void>(obj), &ms};
  uint64_t exc = 0;
  const uint64_t r = M(mono_runtime_invoke, m, 0, U(args), U(&exc));
  return r && (*P<uint8_t>(M(mono_object_unbox, r)) != 0);
}
void MonitorWait(uint64_t obj) { MonitorTryWait(obj, 0xffffffffu); }

uint64_t ThreadAttach(uint64_t domain) { return M(mono_thread_attach, domain ? domain : g_domain); }
// il2cpp_thread_current is NULL on a thread not attached to the runtime (Unity asks before it attaches
// one); Mono's mono_thread_current asserts there instead (threads.c: `internal' not met, run 138). A thread
// Mono does not know has no current domain.
uint64_t ThreadCurrent() { return M(mono_domain_get) ? M(mono_thread_current) : 0; }
void ThreadDetach(uint64_t t) { M(mono_thread_detach, t); }
uint64_t* ThreadGetAllAttachedThreads(size_t* size) {
  static uint64_t none[1] = {0};
  if (size) *size = 0;
  return none;
}
bool IsVmThread(uint64_t t) { (void)t; return false; }
bool NoFrame(void* a = nullptr, void* b = nullptr) { (void)a; (void)b; return false; }
bool ThreadGetTopFrame(uint64_t t, void* frame) { (void)t; (void)frame; return false; }
bool ThreadGetFrameAt(uint64_t t, int32_t offset, void* frame) { (void)t; (void)offset; (void)frame; return false; }
int32_t ThreadGetStackDepth(uint64_t t) { (void)t; return 0; }
bool CurrentThreadGetTopFrame(void* frame) { (void)frame; return false; }
bool CurrentThreadGetFrameAt(int32_t offset, void* frame) { (void)offset; (void)frame; return false; }
int32_t CurrentThreadGetStackDepth() { return 0; }
void ThreadWalkFrameStack(uint64_t t, void* fn, void* user) { (void)t; (void)fn; (void)user; }
void CurrentThreadWalkFrameStack(void* fn, void* user) { (void)fn; (void)user; }

// ---- custom attributes --------------------------------------------------------------------------

uint64_t CustomAttrsFromClass(const void* k) { return M(mono_custom_attrs_from_class, AsClass(k)); }
uint64_t CustomAttrsFromMethod(uint64_t m) { return M(mono_custom_attrs_from_method, m); }
bool CustomAttrsHasAttr(uint64_t info, const void* k) { return M(mono_custom_attrs_has_attr, info, AsClass(k)) & 0xff; }
uint64_t CustomAttrsGetAttr(uint64_t info, const void* k) { return M(mono_custom_attrs_get_attr, info, AsClass(k)); }
uint64_t CustomAttrsConstruct(uint64_t info) { return M(mono_custom_attrs_construct, info); }
void CustomAttrsFree(uint64_t info) { M(mono_custom_attrs_free, info); }

// ---- statistics, snapshots, liveness ------------------------------------------------------------

uint64_t StatsGetValue(int stat) { (void)stat; return 0; }
bool StatsDumpToFile(const char* path) { (void)path; return false; }
void* CaptureMemorySnapshot() { return nullptr; }
void FreeCapturedMemorySnapshot(void* s) { (void)s; }

// Liveness (Resources.UnloadUnusedAssets finds the assets managed objects still reference): Mono's own
// implementation, its callbacks routed to libunity's through guest-callable stubs.
struct Liveness {
  void (*registerObjects)(uint64_t* objects, int count, void* user) = nullptr;
  void (*worldStop)() = nullptr;
  void (*worldStart)() = nullptr;
  void* user = nullptr;
} g_liveness;
uint64_t LivenessRegister(uint64_t objects, uint64_t count, uint64_t user, uint64_t) {
  (void)user;
  if (g_liveness.registerObjects) g_liveness.registerObjects(P<uint64_t>(objects), static_cast<int>(count), g_liveness.user);
  return 0;
}
uint64_t LivenessWorldStop(uint64_t, uint64_t, uint64_t, uint64_t) { if (g_liveness.worldStop) g_liveness.worldStop(); return 0; }
uint64_t LivenessWorldStart(uint64_t, uint64_t, uint64_t, uint64_t) { if (g_liveness.worldStart) g_liveness.worldStart(); return 0; }
uint64_t LivenessCalculationBegin(const void* filter, int maxCount, void (*reg)(uint64_t*, int, void*), void* user,
                                  void (*onWorldStarted)(), void (*onWorldStopped)()) {
  static const uintptr_t regStub = g_makeCallback ? g_makeCallback(&LivenessRegister, "liveness register") : 0;
  static const uintptr_t stopStub = g_makeCallback ? g_makeCallback(&LivenessWorldStop, "liveness world stop") : 0;
  static const uintptr_t startStub = g_makeCallback ? g_makeCallback(&LivenessWorldStart, "liveness world start") : 0;
  g_liveness = {reg, onWorldStopped, onWorldStarted, user};
  return M(mono_unity_liveness_calculation_begin, AsClass(filter), static_cast<uint64_t>(maxCount), regStub, 0, startStub, stopStub);
}
void LivenessCalculationEnd(uint64_t state) { M(mono_unity_liveness_calculation_end, state); }
void LivenessFromRoot(uint64_t root, uint64_t state) { M(mono_unity_liveness_calculation_from_root, root, state); }
void LivenessFromStatics(uint64_t state) { M(mono_unity_liveness_calculation_from_statics, state); }

// ---- the table ----------------------------------------------------------------------------------

struct Entry {
  const char* name;
  void* fn;
};
#define E(name, fn) {"il2cpp_" name, reinterpret_cast<void*>(&fn)}
const Entry kEntries[] = {
    E("init", Init), E("init_utf16", InitUtf16), E("shutdown", Shutdown),
    E("set_data_dir", SetDataDir), E("set_temp_dir", SetTempDir), E("set_config_dir", SetConfigDir),
    E("set_config", SetConfig), E("set_config_utf16", SetConfigUtf16),
    E("set_commandline_arguments", SetCommandline), E("set_commandline_arguments_utf16", SetCommandlineUtf16),
    E("set_memory_callbacks", SetMemoryCallbacks), E("register_log_callback", RegisterLogCallback),
    E("debugger_set_agent_options", DebuggerSetAgentOptions), E("is_debugger_attached", IsDebuggerAttached),
    E("set_find_plugin_callback", SetFindPluginCallback), E("unity_install_unitytls_interface", InstallUnityTls),
    E("alloc", Alloc), E("free", Free),
    E("domain_get", DomainGet), E("domain_assembly_open", DomainAssemblyOpen), E("domain_get_assemblies", DomainGetAssemblies),
    E("assembly_get_image", AssemblyGetImage), E("image_get_assembly", ImageGetAssembly), E("image_get_name", ImageGetName),
    E("image_get_filename", ImageGetFilename), E("image_get_class_count", ImageGetClassCount), E("image_get_class", ImageGetClass),
    E("image_get_entry_point", ImageGetEntryPoint), E("get_corlib", GetCorlib),
    E("class_from_name", ClassFromName), E("class_from_type", ClassFromType), E("class_from_il2cpp_type", ClassFromType),
    E("class_from_system_type", ClassFromSystemType), E("class_get_name", ClassGetName), E("class_get_namespace", ClassGetNamespace),
    E("class_get_image", ClassGetImage), E("class_get_assemblyname", ClassGetAssemblyName), E("class_get_parent", ClassGetParent),
    E("class_get_element_class", ClassGetElementClass), E("class_get_declaring_type", ClassGetDeclaringType),
    E("class_get_rank", ClassGetRank), E("class_get_type", ClassGetType), E("class_get_type_token", ClassGetTypeToken),
    E("class_get_flags", ClassGetFlags), E("class_is_valuetype", ClassIsValuetype), E("class_is_enum", ClassIsEnum),
    E("class_is_interface", ClassIsInterface), E("class_is_abstract", ClassIsAbstract), E("class_is_generic", ClassIsGeneric),
    E("class_is_inflated", ClassIsInflated), E("class_is_blittable", ClassIsBlittable), E("class_enum_basetype", ClassEnumBasetype),
    E("class_instance_size", ClassInstanceSize), E("class_value_size", ClassValueSize),
    E("class_array_element_size", ClassArrayElementSize), E("class_is_subclass_of", ClassIsSubclassOf),
    E("class_has_parent", ClassHasParent), E("class_is_assignable_from", ClassIsAssignableFrom),
    E("class_get_fields", ClassGetFields), E("class_get_methods", ClassGetMethods), E("class_get_properties", ClassGetProperties),
    E("class_get_events", ClassGetEvents), E("class_get_interfaces", ClassGetInterfaces), E("class_get_nested_types", ClassGetNestedTypes),
    E("class_num_fields", ClassNumFields), E("class_get_field_from_name", ClassGetFieldFromName),
    E("class_get_method_from_name", ClassGetMethodFromName), E("class_get_property_from_name", ClassGetPropertyFromName),
    E("class_get_userdata_offset", ClassGetUserdataOffset), E("class_set_userdata", ClassSetUserdata),
    E("class_has_references", ClassHasReferences), E("class_get_bitmap_size", ClassGetBitmapSize), E("class_get_bitmap", ClassGetBitmap),
    E("class_has_attribute", ClassHasAttribute), E("runtime_class_init", RuntimeClassInit),
    E("array_class_get", ArrayClassGet), E("bounded_array_class_get", BoundedArrayClassGet), E("array_length", ArrayLength),
    E("array_get_byte_length", ArrayGetByteLength), E("array_new", ArrayNew), E("array_new_specific", ArrayNewSpecific),
    E("array_new_full", ArrayNewFull), E("array_element_size", ArrayElementSize),
    E("object_new", ObjectNew), E("object_get_class", ObjectGetClass), E("object_get_size", ObjectGetSize),
    E("object_get_virtual_method", ObjectGetVirtualMethod), E("object_unbox", ObjectUnbox), E("value_box", ValueBox),
    E("runtime_object_init", RuntimeObjectInit), E("runtime_object_init_exception", RuntimeObjectInitException),
    E("string_new", StringNew), E("string_new_len", StringNewLen), E("string_new_utf16", StringNewUtf16),
    E("string_new_wrapper", StringNewWrapper), E("string_length", StringLength), E("string_chars", StringChars),
    E("string_intern", StringIntern), E("string_is_interned", StringIsInterned),
    E("field_get_flags", FieldGetFlags), E("field_get_name", FieldGetName), E("field_get_parent", FieldGetParent),
    E("field_get_offset", FieldGetOffset), E("field_get_type", FieldGetType), E("field_get_value", FieldGetValue),
    E("field_set_value", FieldSetValue), E("field_get_value_object", FieldGetValueObject),
    E("field_set_value_object", FieldSetValueObject), E("field_static_get_value", FieldStaticGetValue),
    E("field_static_set_value", FieldStaticSetValue), E("field_has_attribute", FieldHasAttribute),
    E("method_get_class", MethodGetClass), E("method_get_declaring_type", MethodGetClass), E("method_get_name", MethodGetName),
    E("method_get_flags", MethodGetFlags), E("method_get_token", MethodGetToken), E("method_is_instance", MethodIsInstance),
    E("method_is_generic", MethodIsGeneric), E("method_is_inflated", MethodIsInflated),
    E("method_get_param_count", MethodGetParamCount), E("method_get_return_type", MethodGetReturnType),
    E("method_get_param", MethodGetParam), E("method_get_param_name", MethodGetParamName), E("method_get_object", MethodGetObject),
    E("method_get_from_reflection", MethodGetFromReflection), E("method_has_attribute", MethodHasAttribute),
    E("property_get_flags", PropertyGetFlags), E("property_get_get_method", PropertyGetGetMethod),
    E("property_get_set_method", PropertyGetSetMethod), E("property_get_name", PropertyGetName),
    E("property_get_parent", PropertyGetParent),
    E("type_get_type", TypeGetType), E("type_get_attrs", TypeGetAttrs), E("type_is_byref", TypeIsByref),
    E("type_equals", TypeEquals), E("type_get_object", TypeGetObject), E("type_get_name", TypeGetName),
    E("type_get_assembly_qualified_name", TypeGetAssemblyQualifiedName),
    E("type_get_class_or_element_class", TypeGetClassOrElementClass),
    E("runtime_invoke", RuntimeInvoke), E("runtime_invoke_convert_args", RuntimeInvokeConvertArgs),
    E("raise_exception", RaiseException), E("exception_from_name_msg", ExceptionFromNameMsg),
    E("get_exception_argument_null", GetExceptionArgumentNull), E("format_exception", FormatException),
    E("format_stack_trace", FormatStackTrace), E("unhandled_exception", UnhandledException),
    E("runtime_unhandled_exception_policy_set", RuntimeUnhandledExceptionPolicySet),
    E("add_internal_call", AddInternalCall), E("resolve_icall", ResolveIcall),
    E("gc_collect", GcCollect), E("gc_collect_a_little", GcCollectALittle), E("gc_disable", GcDisable), E("gc_enable", GcEnable),
    E("gc_is_disabled", GcIsDisabled), E("gc_get_heap_size", GcGetHeapSize), E("gc_get_used_size", GcGetUsedSize),
    E("gc_is_incremental", GcIsIncremental), E("gc_get_max_time_slice_ns", GcGetMaxTimeSliceNs),
    E("gc_set_max_time_slice_ns", GcSetMaxTimeSliceNs), E("gc_has_strict_wbarriers", GcHasStrictWbarriers),
    E("gc_set_external_allocation_tracker", GcSetExternalTracker), E("gc_set_external_wbarrier_tracker", GcSetExternalTracker),
    E("gc_wbarrier_set_field", GcWbarrierSetField),
    E("gchandle_new", GchandleNew), E("gchandle_new_weakref", GchandleNewWeakref), E("gchandle_get_target", GchandleGetTarget),
    E("gchandle_free", GchandleFree),
    E("monitor_enter", MonitorEnter), E("monitor_exit", MonitorExit), E("monitor_try_enter", MonitorTryEnter),
    E("monitor_pulse", MonitorPulse), E("monitor_pulse_all", MonitorPulseAll), E("monitor_wait", MonitorWait),
    E("monitor_try_wait", MonitorTryWait),
    E("thread_attach", ThreadAttach), E("thread_current", ThreadCurrent), E("thread_detach", ThreadDetach),
    E("thread_get_all_attached_threads", ThreadGetAllAttachedThreads), E("is_vm_thread", IsVmThread),
    E("thread_get_top_frame", ThreadGetTopFrame), E("thread_get_frame_at", ThreadGetFrameAt),
    E("thread_get_stack_depth", ThreadGetStackDepth), E("current_thread_get_top_frame", CurrentThreadGetTopFrame),
    E("current_thread_get_frame_at", CurrentThreadGetFrameAt), E("current_thread_get_stack_depth", CurrentThreadGetStackDepth),
    E("thread_walk_frame_stack", ThreadWalkFrameStack), E("current_thread_walk_frame_stack", CurrentThreadWalkFrameStack),
    E("custom_attrs_from_class", CustomAttrsFromClass), E("custom_attrs_from_method", CustomAttrsFromMethod),
    E("custom_attrs_has_attr", CustomAttrsHasAttr), E("custom_attrs_get_attr", CustomAttrsGetAttr),
    E("custom_attrs_construct", CustomAttrsConstruct), E("custom_attrs_free", CustomAttrsFree),
    E("stats_get_value", StatsGetValue), E("stats_dump_to_file", StatsDumpToFile),
    E("capture_memory_snapshot", CaptureMemorySnapshot), E("free_captured_memory_snapshot", FreeCapturedMemorySnapshot),
    E("unity_liveness_calculation_begin", LivenessCalculationBegin), E("unity_liveness_calculation_end", LivenessCalculationEnd),
    E("unity_liveness_calculation_from_root", LivenessFromRoot),
    E("unity_liveness_calculation_from_statics", LivenessFromStatics),
};
#undef E

// Host callbacks behind Win32 stubs: a plain Handler cannot carry a pointer, so a fixed set of them each
// forwards to its own slot.
HostCallback g_slots[16];
std::atomic<int> g_usedSlots {0};
template <int N> uint64_t Slot(Win32::CallContext& c) { return g_slots[N](c.Arg(0), c.Arg(1), c.Arg(2), c.Arg(3)); }
const Win32::Handler kSlots[16] = {Slot<0>, Slot<1>, Slot<2>, Slot<3>, Slot<4>, Slot<5>, Slot<6>, Slot<7>,
                                   Slot<8>, Slot<9>, Slot<10>, Slot<11>, Slot<12>, Slot<13>, Slot<14>, Slot<15>};

} // namespace

MakeGuestCallback CallbacksFrom(void* win32Runtime) {
  auto* runtime = static_cast<Win32::Runtime*>(win32Runtime);
  return [runtime](HostCallback cb, const char* name) -> uintptr_t {
    const int i = g_usedSlots.fetch_add(1);
    if (i >= 16 || !runtime) return 0;
    g_slots[i] = cb;
    return runtime->BindCallback(kSlots[i], name ? name : "callback").value_or(0);
  };
}

MakeGuestCallback NativeCallbacks() {
  return [](HostCallback cb, const char*) { return reinterpret_cast<uintptr_t>(cb); };
}

uint64_t NativeCall(uintptr_t target, const uint64_t (&a)[8]) {
  using Fn = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
  return reinterpret_cast<Fn>(target)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
}

bool Active() { return g_call != nullptr; }

bool Init(ExportLookup lookup, GuestCall caller, MakeGuestCallback callbacks, Config config) {
  g_lookup = std::move(lookup);
  g_call = caller;
  g_makeCallback = std::move(callbacks);
  g_config = std::move(config);
  // InternalCall signatures are read through this layer's own il2cpp API.
  Il2cppIntercept::Init([](std::string_view n) { return Symbol(n); }, [](std::string_view n) { return Symbol(n); }, true);
  if (!g_icallRegistrar) g_icallRegistrar = &RegisterIcallThunk;
  PlayerPrefs::SetStringMaker(Symbol("il2cpp_string_new_utf16"));
  if (!g_config.native)
    if (const auto raiser = g_lookup("mono_raise_exception")) IcallBridge::SetExceptionRaiser(*raiser);
  const char* required[] = {"mono_jit_init_version", "mono_domain_assembly_open", "mono_runtime_invoke", "mono_class_get_userdata_offset"};
  bool ok = true;
  for (const char* r : required) if (!Export(r)) ok = false;
  return ok;
}

void* Symbol(std::string_view name) {
  for (const Entry& e : kEntries) if (name == e.name) return e.fn;
  return nullptr;
}

void* RegisteredIcall(std::string_view name) { return ResolveIcall(std::string(name).c_str()); }
void SetIcallRegistrar(IcallRegistrar registrar) { g_icallRegistrar = registrar; }

uint64_t CallMono(const char* name, std::initializer_list<uint64_t> args) { return Call(Export(name), args); }

} // namespace UnityBridge::MonoIl2cpp
