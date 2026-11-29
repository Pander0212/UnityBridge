// SPDX-License-Identifier: GPL-3.0-or-later
// Unity's PlayerPrefs, kept natively in a file instead of through Java (M8).
//
// Unity's Android player implements PlayerPrefs over JNI: every PlayerPrefs.Get*/Set* makes Java strings
// (the key URI-encoded through android.net.Uri.encode, the value through new String(byte[])) and byte
// arrays. Husk never frees a Java object while its Java runtime runs, and its SharedPreferences are
// stand-ins that keep nothing. Snapshot! reads about twenty PlayerPrefs a frame: ~50 MiB a minute that
// were never freed, until iOS ended the app after ~20 minutes (runs 119-127). These replacements take the
// icalls' place when the engine registers them (Il2cppIntercept), keep the values in a map, and write them
// to a file at most every 2 seconds after a change and on PlayerPrefs.Save.
#pragma once
#include <string>
#include <string_view>

namespace UnityBridge::PlayerPrefs {

// The file the values are read from (on first use) and written to.
void SetFile(std::string path);

// The native function to register for icall `name` instead of the engine's, or nullptr if it is not
// one of PlayerPrefs' icalls.
void* Replacement(std::string_view name);

// How managed strings are made (il2cpp_string_new_utf16). Default: the il2cpp bridge's; Mono mode (M10)
// sets the il2cpp-over-Mono layer's.
void SetStringMaker(void* stringNewUtf16);

} // namespace UnityBridge::PlayerPrefs
