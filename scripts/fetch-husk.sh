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

#  - husk-tl-ld.c, x18_rewrite, `br x18`: the stub jumped through x17, clobbering it. Android code keeps
#    values for the target in x17 across such a jump (libunity 2019.2's mecanim::CreateValueArrayMask:
#    `add x18, x17, x15; mov x17, x19; br x18`, run 140: the case then incremented a counter at the branch
#    target's address). The jump register is now one the instructions before the branch (back to the
#    previous branch, at most 16) did not write: x16 first, then x17, x15...
python3 - "$SRC/src/translation-layer-next/husk-tl-ld.c" <<'PY'
import sys
p = sys.argv[1]
s = open(p).read()
if "UnityBridge: br x18 scratch" not in s:
    old = """    } else if ((insn & 0xFFFFFC1Fu) == 0xD61F0000u) {                       /* br x18 */
        EMIT(e_stur(16, -16));
        EMIT_SLOT_ADDR(17, 16);
        EMIT(e_ldr0(17, 17));
        EMIT(e_ldur(16, -16));
        EMIT(0xD61F0000u | (17u << 5));
"""
    new = """    } else if ((insn & 0xFFFFFC1Fu) == 0xD61F0000u) {                       /* br x18 */
        /* UnityBridge: br x18 scratch. The jump goes through a register the code before the branch did not
         * just write (a value set for the target must survive): the destination fields of the instructions back
         * to the previous branch, at most 16, are taken as written. */
        uint32_t written = 0;
        for (int k = 1; k <= 16; k++) {
            const uint32_t *prev = site_rw - k;
            if ((const uint8_t *)prev < (const uint8_t *)site_rw - (pc - L->rx)) break;
            const uint32_t w = *prev;
            if ((w & 0x7C000000u) == 0x14000000u || (w & 0xFF000010u) == 0x54000000u || (w & 0x7E000000u) == 0x34000000u ||
                (w & 0x7E000000u) == 0x36000000u || (w & 0xFE1F0000u) == 0xD61F0000u) break;   /* b/bl, b.cond, cb(n)z, tb(n)z, br/blr/ret */
            written |= 1u << (w & 31u);
            if ((w & 0x3A000000u) == 0x28000000u && (w & (1u << 22))) written |= 1u << ((w >> 10) & 31u);  /* ldp: Rt2 too */
        }
        unsigned J = pick_scratch(written, 18);
        if (!J) J = 17;
        const unsigned U = J == 16 ? 17 : 16;
        EMIT(e_stur(U, -16));
        EMIT_SLOT_ADDR(J, U);
        EMIT(e_ldr0(J, J));
        EMIT(e_ldur(U, -16));
        EMIT(0xD61F0000u | (J << 5));
"""
    if s.count(old) != 1:
        sys.exit("husk-tl-ld.c: br x18 stub not found once; Husk changed")
    s = s.replace(old, new)
    open(p, "w").write(s)
    print("Husk patched: br x18 scratch")
PY
