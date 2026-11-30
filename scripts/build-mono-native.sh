#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# M11: Unity's Mono fork (MonoBleedingEdge of Unity 2019.2: Unity-Technologies/mono, unity-2019.2-mbe,
# Boehm GC as libmonobdwgc-2.0) built for this machine, so the il2cpp-over-Mono layer can call it
# directly instead of running the game's Windows mono-2.0-bdwgc.dll under FEX.
#
# usage: scripts/build-mono-native.sh <work dir>
#   -> <work dir>/x64/mono/mini/.libs/libmonobdwgc-2.0.so
# Only the runtime is built (no class libraries: the game ships its own MonoBleedingEdge/lib/mono).
# Nothing of it goes into the repository.
set -euo pipefail

WORK=${1:?work dir}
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

if [ ! -f src/configure ]; then
  (cd src && NOCONFIGURE=1 ./autogen.sh > ../autogen.log 2>&1)
fi

mkdir -p x64
cd x64
# Today's compilers make old C's lax conversions errors; Unity's own flags are kept otherwise.
CFLAGS_COMMON="-O2 -g -fPIC -fcommon -Wno-error=implicit-function-declaration -Wno-error=int-conversion -Wno-error=incompatible-pointer-types"
if [ ! -f config.status ]; then
  CFLAGS="$CFLAGS_COMMON" ../src/configure --disable-mcs-build --with-glib=embedded --disable-nls --disable-btls \
    --with-mcs-docs=no --prefix="$WORK/x64/inst" --disable-parallel-mark --with-sigaltstack=no \
    --enable-minimal=shared_perfcounters > ../configure.log 2>&1
fi
make -j"$(nproc)" -C libgc > ../libgc.log 2>&1
make -j"$(nproc)" -C external/bdwgc CFLAGS="$CFLAGS_COMMON" > ../bdwgc.log 2>&1
make -j"$(nproc)" -C mono > ../mono.log 2>&1
ls -la mono/mini/.libs/libmonobdwgc-2.0.so*
