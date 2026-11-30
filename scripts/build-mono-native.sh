#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# M11: Unity's Mono fork (MonoBleedingEdge of Unity 2019.2: Unity-Technologies/mono, unity-2019.2-mbe,
# Boehm GC as libmonobdwgc-2.0) built for this machine, so the il2cpp-over-Mono layer can call it
# directly instead of running the game's Windows mono-2.0-bdwgc.dll under FEX.
#
# usage: scripts/build-mono-native.sh <work dir> [x64 | aarch64-linux | ios]
#   -> <work dir>/<target>/mono/mini/.libs/libmonobdwgc-2.0.so (ios: .dylib, install name
#      @rpath/libmonobdwgc-2.0.dylib, copied to <work dir>/libmonobdwgc-2.0.dylib)
# aarch64-linux: cross-built with aarch64-linux-gnu-gcc, run under qemu-user (the device's arm64 JIT).
# ios: arm64 iPhoneOS with Xcode's clang (macOS; CI "Probe IPA"), for the app's Frameworks.
# The patches in scripts/mono-patches are applied (JIT code through a writable alias, as iOS needs).
# Only the runtime is built (no class libraries: the game ships its own MonoBleedingEdge/lib/mono).
# Nothing of it goes into the repository.
set -Eeuo pipefail
JOBS=$(nproc 2>/dev/null || sysctl -n hw.ncpu)
# On a failure: the end of the newest log, so that CI shows why.
on_error() {
  local log
  log=$(ls -t "$WORK"/*.log "$WORK"/*/*.log 2>/dev/null | head -1 || true)
  echo "build-mono-native.sh failed at line $1${log:+; the end of $log:}" >&2
  [ -n "$log" ] && tail -n 60 "$log" >&2
  if [ -f "$WORK/${TARGET:-}/configure.log" ]; then
    echo "--- the end of configure.log:" >&2
    tail -n 8 "$WORK/$TARGET/configure.log" >&2
  fi
  return 0
}
trap 'on_error $LINENO' ERR

WORK=${1:?work dir}
TARGET=${2:-x64}
PATCHES=$(cd "$(dirname "$0")/mono-patches" && pwd)
MONO_COMMIT=001418717a16496df8bdb60748c3f221da563da1   # unity-2019.2-mbe, 2020-03-04
mkdir -p "$WORK"
cd "$WORK"

if [ ! -d src/.git ]; then
  git init -q src
  git -C src remote add origin https://github.com/Unity-Technologies/mono.git
fi
if [ "$(git -C src rev-parse HEAD 2>/dev/null || true)" != "$MONO_COMMIT" ]; then
  git -C src fetch -q --depth 1 origin "$MONO_COMMIT"
  git -C src checkout -q FETCH_HEAD
fi
# Submodules the runtime needs: Unity's bdwgc and its libatomic_ops, at the commits the tree pins.
sub() {  # <dir> <url> <path in parent>
  local parent=$1 url=$2 path=$3
  local want
  want=$(git -C "$parent" ls-tree HEAD "$path" | awk '{print $3}')
  if [ "$(git -C "$parent/$path" rev-parse HEAD 2>/dev/null || true)" != "$want" ]; then
    rm -rf "${parent:?}/$path"
    git init -q "$parent/$path"
    git -C "$parent/$path" remote add origin "$url"
    git -C "$parent/$path" fetch -q --depth 1 origin "$want"
    git -C "$parent/$path" checkout -q FETCH_HEAD
  fi
}
sub src https://github.com/Unity-Technologies/bdwgc.git external/bdwgc
sub src/external/bdwgc https://github.com/Unity-Technologies/libatomic_ops.git libatomic_ops

for p in "$PATCHES"/*.patch; do
  if ! git -C src apply --reverse --check "$p" 2>/dev/null; then
    git -C src apply "$p"
  fi
done

if [ ! -f src/configure ]; then
  (cd src && NOCONFIGURE=1 ./autogen.sh > ../autogen.log 2>&1)
fi

HOST=()
EXTRA_CFLAGS=""
case "$TARGET" in
  x64) ;;
  aarch64-linux) HOST=(--host=aarch64-linux-gnu) ;;
  ios)
    SDK=$(xcrun -sdk iphoneos --show-sdk-path)
    export CC="$(xcrun -sdk iphoneos -f clang) -arch arm64 -isysroot $SDK -miphoneos-version-min=17.0"
    export CXX="$(xcrun -sdk iphoneos -f clang++) -arch arm64 -isysroot $SDK -miphoneos-version-min=17.0"
    export CPP="$CC -E" CXXCPP="$CXX -E"
    # As Unity's iOS flags (build.pl), without MONOTOUCH (Xamarin's AOT-only runtime): Mono's own iOS
    # paths (net/route.h from support/ios, no process handling).
    EXTRA_CFLAGS="-DHOST_IOS -DDISABLE_POLICY_EVIDENCE=1 -DDISABLE_PROCESS_HANDLING=1"
    # As Unity's own iOS runtime: TLS through pthread keys, no sigaltstack, no shared handles, no
    # executables (only the library), no COM.
    # The answers to configure's run tests, which cannot run when cross compiling (Unity's build.pl).
    HOST=(--host=aarch64-apple-darwin --with-tls=pthread --disable-shared-handles --disable-executables
          --with-lazy-gc-thread-creation=yes --enable-dtrace=no --enable-minimal=shared_perfcounters,com
          mono_cv_uscore=yes cv_mono_sizeof_sunpath=104 ac_cv_func_posix_getpwuid_r=yes
          ac_cv_func_backtrace_symbols=no ac_cv_func_finite=no ac_cv_header_curses_h=no
          # iOS: getentropy has no declaration (Mono then reads /dev/urandom); processes cannot be
          # started (fork, exec, system are unavailable).
          ac_cv_func_getentropy=no ac_cv_func_fork=no ac_cv_func_vfork=no ac_cv_func_execv=no
          ac_cv_func_execve=no ac_cv_func_execvp=no ac_cv_func_system=no)
    ;;
  *) echo "unknown target $TARGET" >&2; exit 2 ;;
esac
mkdir -p "$TARGET"
cd "$TARGET"
# Today's compilers make old C's lax conversions errors, and Xcode 26's clang (C23) rejects the old K&R
# definitions of the in-tree libgc: C99 with those errors as warnings.
CFLAGS_COMMON="-std=gnu99 -O2 -g -fPIC -fcommon -Wno-error=implicit-function-declaration -Wno-error=int-conversion -Wno-error=incompatible-pointer-types"
if [ ! -f config.status ]; then
  CFLAGS="$CFLAGS_COMMON $EXTRA_CFLAGS" ../src/configure "${HOST[@]}" --disable-mcs-build --with-glib=embedded --disable-nls --disable-btls \
    --with-mcs-docs=no --prefix="$WORK/$TARGET/inst" --disable-parallel-mark --with-sigaltstack=no \
    $([ "$TARGET" = ios ] || echo --enable-minimal=shared_perfcounters) > configure.log 2>&1
fi
# Mono's old in-tree libgc (mono-boehm) is not configured for aarch64, and Xcode 26's clang rejects it;
# libmonobdwgc uses external/bdwgc.
if [ -d libgc ] && [ "$TARGET" != ios ]; then make -j"$JOBS" -C libgc > libgc.log 2>&1; fi
make -j"$JOBS" -C external/bdwgc CFLAGS="$CFLAGS_COMMON $EXTRA_CFLAGS" > bdwgc.log 2>&1
# Logs: <work dir>/<target>/*.log.
: > mono.log
for d in eglib arch utils; do make -j"$JOBS" -C mono/$d >> mono.log 2>&1; done
# metadata: only the bdwgc runtime (the variant for Mono's old libgc does not compile for iOS).
make -j"$JOBS" -C mono/metadata libmonoruntimebdwgc.la >> mono.log 2>&1
# Only the Boehm (bdwgc) runtime library: its generated headers first, then the library.
make -C mono/mini version.h "$(sed -n 's/^arch_built = //p' mono/mini/Makefile)" >> mono.log 2>&1
make -j"$JOBS" -C mono/mini libmonobdwgc-2.0.la >> mono.log 2>&1
if [ "$TARGET" = ios ]; then
  cp mono/mini/.libs/libmonobdwgc-2.0.1.dylib "$WORK/libmonobdwgc-2.0.dylib" 2>/dev/null ||
    cp "$(ls mono/mini/.libs/libmonobdwgc-2.0*.dylib | head -1)" "$WORK/libmonobdwgc-2.0.dylib"
  install_name_tool -id @rpath/libmonobdwgc-2.0.dylib "$WORK/libmonobdwgc-2.0.dylib"
  ls -la "$WORK/libmonobdwgc-2.0.dylib"
  xcrun nm -gU "$WORK/libmonobdwgc-2.0.dylib" | grep -c " _mono_" || true
else
  ls -la mono/mini/.libs/libmonobdwgc-2.0.so*
fi
