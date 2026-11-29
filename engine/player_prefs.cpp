// SPDX-License-Identifier: GPL-3.0-or-later
// PlayerPrefs without Java: see player_prefs.h.
#include "engine/player_prefs.h"

#include "engine/il2cpp_bridge.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

namespace UnityBridge::PlayerPrefs {
namespace {

struct Value {
  char type = 'S';  // 'I' int, 'F' float, 'S' string
  int32_t i = 0;
  float f = 0;
  std::string s;
};

std::mutex g_mutex;
std::map<std::string, Value> g_prefs;
std::string g_file;
bool g_loaded = false, g_dirty = false;
std::chrono::steady_clock::time_point g_lastWrite {};

// An Il2CppString on 64-bit il2cpp: object header (klass, monitor), int32 length at +16, UTF-16 at +20.
std::string FromManaged(const void* str) {
  if (str == nullptr) return {};
  const auto* p = static_cast<const uint8_t*>(str);
  int32_t len = 0;
  std::memcpy(&len, p + 16, 4);
  if (len < 0 || len > (1 << 20)) return {};
  const auto* chars = reinterpret_cast<const uint16_t*>(p + 20);
  std::string out;
  out.reserve(static_cast<size_t>(len));
  for (int32_t k = 0; k < len; ++k) {
    uint32_t c = chars[k];
    if (c >= 0xd800 && c < 0xdc00 && k + 1 < len && chars[k + 1] >= 0xdc00 && chars[k + 1] < 0xe000)
      c = 0x10000 + ((c - 0xd800) << 10) + (chars[++k] - 0xdc00);
    if (c < 0x80) out += static_cast<char>(c);
    else if (c < 0x800) { out += static_cast<char>(0xc0 | (c >> 6)); out += static_cast<char>(0x80 | (c & 0x3f)); }
    else if (c < 0x10000) {
      out += static_cast<char>(0xe0 | (c >> 12)); out += static_cast<char>(0x80 | ((c >> 6) & 0x3f));
      out += static_cast<char>(0x80 | (c & 0x3f));
    } else {
      out += static_cast<char>(0xf0 | (c >> 18)); out += static_cast<char>(0x80 | ((c >> 12) & 0x3f));
      out += static_cast<char>(0x80 | ((c >> 6) & 0x3f)); out += static_cast<char>(0x80 | (c & 0x3f));
    }
  }
  return out;
}

// A managed string from UTF-8, made by il2cpp itself (il2cpp_string_new_utf16 through the bridge).
void* g_stringMaker = nullptr;

void* ToManaged(const std::string& s) {
  using NewUtf16 = void* (*)(const uint16_t*, int32_t);
  static auto* bridged = reinterpret_cast<NewUtf16>(Il2cppBridge::Symbol("il2cpp_string_new_utf16"));
  auto* make = g_stringMaker ? reinterpret_cast<NewUtf16>(g_stringMaker) : bridged;
  if (make == nullptr) return nullptr;
  std::u16string u;
  for (size_t k = 0; k < s.size();) {
    const auto b = static_cast<uint8_t>(s[k]);
    uint32_t c = b;
    int extra = 0;
    if (b >= 0xf0) { c = b & 0x07; extra = 3; }
    else if (b >= 0xe0) { c = b & 0x0f; extra = 2; }
    else if (b >= 0xc0) { c = b & 0x1f; extra = 1; }
    ++k;
    for (int e = 0; e < extra && k < s.size(); ++e, ++k) c = (c << 6) | (static_cast<uint8_t>(s[k]) & 0x3f);
    if (c >= 0x10000) {
      c -= 0x10000;
      u += static_cast<char16_t>(0xd800 + (c >> 10));
      u += static_cast<char16_t>(0xdc00 + (c & 0x3ff));
    } else {
      u += static_cast<char16_t>(c);
    }
  }
  return make(reinterpret_cast<const uint16_t*>(u.data()), static_cast<int32_t>(u.size()));
}

// The file: one entry a line, "<type>\t<key>\t<value>", key and string values with \\, \t and \n escaped.
std::string Escape(const std::string& s) {
  std::string out;
  for (const char c : s) {
    if (c == '\\') out += "\\\\";
    else if (c == '\t') out += "\\t";
    else if (c == '\n') out += "\\n";
    else out += c;
  }
  return out;
}

std::string Unescape(const std::string& s) {
  std::string out;
  for (size_t k = 0; k < s.size(); ++k) {
    if (s[k] == '\\' && k + 1 < s.size()) {
      const char n = s[++k];
      out += n == 't' ? '\t' : n == 'n' ? '\n' : n;
    } else {
      out += s[k];
    }
  }
  return out;
}

void LoadLocked() {
  if (g_loaded) return;
  g_loaded = true;
  if (g_file.empty()) return;
  FILE* f = std::fopen(g_file.c_str(), "rb");
  if (f == nullptr) return;
  char line[8192];
  int count = 0;
  while (std::fgets(line, sizeof(line), f)) {
    std::string l(line);
    while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
    const size_t a = l.find('\t'), b = a == std::string::npos ? a : l.find('\t', a + 1);
    if (a != 1 || b == std::string::npos) continue;
    Value v;
    v.type = l[0];
    const std::string key = Unescape(l.substr(a + 1, b - a - 1)), val = l.substr(b + 1);
    if (v.type == 'I') v.i = static_cast<int32_t>(std::strtol(val.c_str(), nullptr, 10));
    else if (v.type == 'F') v.f = std::strtof(val.c_str(), nullptr);
    else v.s = Unescape(val);
    g_prefs[key] = v;
    ++count;
  }
  std::fclose(f);
  std::fprintf(stderr, "UB_PREFS %d PlayerPrefs entries read from %s\n", count, g_file.c_str());
}

void WriteLocked() {
  if (g_file.empty()) return;
  const std::string tmp = g_file + ".tmp";
  FILE* f = std::fopen(tmp.c_str(), "wb");
  if (f == nullptr) return;
  for (const auto& [key, v] : g_prefs) {
    if (v.type == 'I') std::fprintf(f, "I\t%s\t%d\n", Escape(key).c_str(), v.i);
    else if (v.type == 'F') std::fprintf(f, "F\t%s\t%.9g\n", Escape(key).c_str(), static_cast<double>(v.f));
    else std::fprintf(f, "S\t%s\t%s\n", Escape(key).c_str(), Escape(v.s).c_str());
  }
  const bool ok = std::fclose(f) == 0;
  if (ok) std::rename(tmp.c_str(), g_file.c_str());
  else std::remove(tmp.c_str());
  g_dirty = false;
  g_lastWrite = std::chrono::steady_clock::now();
}

// After a change: written at most every 2 s (a game may set a value every frame), and on Save().
void ChangedLocked() {
  g_dirty = true;
  if (std::chrono::steady_clock::now() - g_lastWrite > std::chrono::seconds(2)) WriteLocked();
}

const Value* FindLocked(const std::string& key, char type) {
  LoadLocked();
  const auto it = g_prefs.find(key);
  return it != g_prefs.end() && it->second.type == type ? &it->second : nullptr;
}

// The icalls, with the signatures Unity 2022.3 registers them under.
int32_t GetInt(void* key, int32_t fallback) {
  std::scoped_lock lock {g_mutex};
  const Value* v = FindLocked(FromManaged(key), 'I');
  return v ? v->i : fallback;
}

float GetFloat(void* key, float fallback) {
  std::scoped_lock lock {g_mutex};
  const Value* v = FindLocked(FromManaged(key), 'F');
  return v ? v->f : fallback;
}

void* GetString(void* key, void* fallback) {
  std::string value;
  {
    std::scoped_lock lock {g_mutex};
    const Value* v = FindLocked(FromManaged(key), 'S');
    if (v == nullptr) return fallback;
    value = v->s;
  }
  return ToManaged(value);
}

bool TrySetInt(void* key, int32_t value) {
  std::scoped_lock lock {g_mutex};
  LoadLocked();
  Value& v = g_prefs[FromManaged(key)];
  if (v.type == 'I' && v.i == value) return true;
  v = Value {'I', value, 0, {}};
  ChangedLocked();
  return true;
}

bool TrySetFloat(void* key, float value) {
  std::scoped_lock lock {g_mutex};
  LoadLocked();
  Value& v = g_prefs[FromManaged(key)];
  if (v.type == 'F' && v.f == value) return true;
  v = Value {'F', 0, value, {}};
  ChangedLocked();
  return true;
}

bool TrySetString(void* key, void* value) {
  const std::string k = FromManaged(key), s = FromManaged(value);
  std::scoped_lock lock {g_mutex};
  LoadLocked();
  Value& v = g_prefs[k];
  if (v.type == 'S' && v.s == s) return true;
  v = Value {'S', 0, 0, s};
  ChangedLocked();
  return true;
}

bool HasKey(void* key) {
  std::scoped_lock lock {g_mutex};
  LoadLocked();
  return g_prefs.count(FromManaged(key)) != 0;
}

void DeleteKey(void* key) {
  std::scoped_lock lock {g_mutex};
  LoadLocked();
  if (g_prefs.erase(FromManaged(key))) ChangedLocked();
}

void DeleteAll() {
  std::scoped_lock lock {g_mutex};
  LoadLocked();
  g_prefs.clear();
  ChangedLocked();
}

void Save() {
  std::scoped_lock lock {g_mutex};
  LoadLocked();
  if (g_dirty) WriteLocked();
}

} // namespace

void SetStringMaker(void* stringNewUtf16) { g_stringMaker = stringNewUtf16; }

void SetFile(std::string path) {
  std::scoped_lock lock {g_mutex};
  g_file = std::move(path);
}

void* Replacement(std::string_view name) {
  static const std::map<std::string_view, void*> table = {
      {"UnityEngine.PlayerPrefs::GetInt", reinterpret_cast<void*>(&GetInt)},
      {"UnityEngine.PlayerPrefs::GetFloat", reinterpret_cast<void*>(&GetFloat)},
      {"UnityEngine.PlayerPrefs::GetString", reinterpret_cast<void*>(&GetString)},
      {"UnityEngine.PlayerPrefs::TrySetInt", reinterpret_cast<void*>(&TrySetInt)},
      {"UnityEngine.PlayerPrefs::TrySetFloat", reinterpret_cast<void*>(&TrySetFloat)},
      {"UnityEngine.PlayerPrefs::TrySetSetString", reinterpret_cast<void*>(&TrySetString)},
      {"UnityEngine.PlayerPrefs::HasKey", reinterpret_cast<void*>(&HasKey)},
      {"UnityEngine.PlayerPrefs::DeleteKey", reinterpret_cast<void*>(&DeleteKey)},
      {"UnityEngine.PlayerPrefs::DeleteAll", reinterpret_cast<void*>(&DeleteAll)},
      {"UnityEngine.PlayerPrefs::Save", reinterpret_cast<void*>(&Save)},
  };
  const auto it = table.find(name);
  return it == table.end() ? nullptr : it->second;
}

} // namespace UnityBridge::PlayerPrefs

extern "C" void ub_player_prefs_set_file(const char* path) { UnityBridge::PlayerPrefs::SetFile(path ? path : ""); }
