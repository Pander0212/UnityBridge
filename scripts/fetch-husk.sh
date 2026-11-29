#!/usr/bin/env bash
# Fetches Husk's Android runtime (its "translation layer": ELF loader, bionic, JNI, Unity driver)
# at a pinned commit into build/husk. Husk is GPL-2.0-or-later, compatible with UnityBridge's
# GPL-3.0-or-later; it is compiled into the probe app with the small changes below (each marked
# "UnityBridge:" in the source), and never committed here (see third_party/husk/PROVENANCE.md).
# Only src/translation-layer{,-next} and the license.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
HUSK_URL="https://github.com/Leviidev/Husk.git"
HUSK_REV="4ac655293f970e706af65dea013799ee11dfcd9d"
SRC="$ROOT/build/husk"

if [[ ! -d "$SRC/src/translation-layer-next" ]]; then
    rm -rf "$SRC"
    git init -q "$SRC"
    git -C "$SRC" remote add origin "$HUSK_URL"
    git -C "$SRC" config core.sparseCheckout true
    git -C "$SRC" sparse-checkout set --no-cone /LICENSE /src/translation-layer/ /src/translation-layer-next/
    git -C "$SRC" fetch -q --depth 1 --filter=blob:none origin "$HUSK_REV"
    git -C "$SRC" checkout -q FETCH_HEAD
fi
[[ "$(git -C "$SRC" rev-parse HEAD)" == "$HUSK_REV" ]] || { echo "Husk checkout is not $HUSK_REV" >&2; exit 1; }
echo "Husk $HUSK_REV: $(ls "$SRC"/src/translation-layer*/*.[cm] | wc -l) sources"

# UnityBridge's changes, applied once (each leaves a marker the next run finds):
#  - husk-tl-egl.c, eglCreateContext: with TL_EGL_NO_ERROR set, the context is asked for with
#    EGL_CONTEXT_OPENGL_NO_ERROR_KHR, so ANGLE skips its per-call validation (M8: Snapshot!'s GL worker
#    spends a third of its time in ANGLE). If ANGLE refuses such a context, the original request is made.
python3 - "$SRC/src/translation-layer-next/husk-tl-egl.c" <<'PY'
import sys
p = sys.argv[1]
s = open(p).read()
if "UnityBridge: TL_EGL_NO_ERROR" not in s:
    old = "    EGLContext ctx = a_eglCreateContext(d, cfg_real(c), share, at);\n"
    new = (
        "    /* UnityBridge: TL_EGL_NO_ERROR asks for a context without GL error checking (EGL_KHR_create_context_no_error);\n"
        "     * ANGLE then skips its per-call validation. Refused, the request is made as it was. */\n"
        "    EGLint noerr[44];\n"
        "    const EGLint *asked = at;\n"
        "    if (getenv(\"TL_EGL_NO_ERROR\")) {\n"
        "        int n = 0;\n"
        "        for (; at && at[n] != EGL_NONE && n < 40; n += 2) { noerr[n] = at[n]; noerr[n + 1] = at[n + 1]; }\n"
        "        noerr[n] = 0x31B3; noerr[n + 1] = 1; noerr[n + 2] = EGL_NONE;\n"
        "        at = noerr;\n"
        "    }\n"
        "    EGLContext ctx = a_eglCreateContext(d, cfg_real(c), share, at);\n"
        "    if (!ctx && at != asked) { tl_log_line(\"egl: no-error context refused; an ordinary one\"); at = asked; ctx = a_eglCreateContext(d, cfg_real(c), share, at); }\n"
        "    else if (at != asked) tl_log_line(\"egl: context %p without GL error checking (TL_EGL_NO_ERROR)\", ctx);\n"
    )
    if s.count(old) != 1:
        sys.exit("husk-tl-egl.c: eglCreateContext call not found once; Husk changed")
    s = s.replace(old, new)
    open(p, "w").write(s)
    print("Husk patched: TL_EGL_NO_ERROR")
PY

#  - husk-tl-ld.c, MAX_INTERPOSE: 8 -> 128. UnityBridge interposes the NDK media API (M9: Unity's
#    VideoPlayer, engine/android_media) beside its eight other functions; Husk drops names past its limit.
python3 - "$SRC/src/translation-layer-next/husk-tl-ld.c" <<'PY'
import sys
p = sys.argv[1]
s = open(p).read()
if "UnityBridge: MAX_INTERPOSE" not in s:
    old = "#define MAX_INTERPOSE 8\n"
    new = "#define MAX_INTERPOSE 128 /* UnityBridge: MAX_INTERPOSE was 8; the NDK media API is interposed too */\n"
    if s.count(old) != 1:
        sys.exit("husk-tl-ld.c: MAX_INTERPOSE 8 not found once; Husk changed")
    s = s.replace(old, new)
    open(p, "w").write(s)
    print("Husk patched: MAX_INTERPOSE 128")
PY
