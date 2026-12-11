#!/usr/bin/env python3
"""Device build driver: compile the recompiled C and the gcn-recomp runtime with the
local Termux clang, and link the headless benchmark, on this Android device.

Three properties of this sandbox shape everything below:

- Binaries in app storage may not be execve'd. Every tool runs through Android's
  linker, /system/bin/linker64, which loads a PIE from any readable path and jumps to
  its entry -- that is how clang, llvm-ar and ld.lld are all driven here.
- Binaries may not be *mapped* from /storage/emulated (fuse denies PROT_EXEC), so
  objects, the archive and the executable live in the app's private data directory,
  the only place linker64 will run them from. llvm-ar also rejects /storage members
  with a spurious "file too small to be an archive".
- The Termux clang has no configured header search paths: the C++ standard library
  headers must be listed ahead of the clang resource directory with -nostdinc++
  (libc++'s <stddef.h> wrapper refuses to resolve to the compiler's), and the Android
  headers must be added by hand for both languages.

This is a compiler harness, not an SDK: it produces the headless benchmark
(superslam_bench) that an APK would wrap. No aapt2/d8/apksigner exist here and no
APK is built; see docs/STATUS.md and README.md.

Mirrors the gcn-recomp bench target: all CORE_SOURCES plus bench_main, render_stub and
the generated game code, with the same include paths and defines.
"""
import os
from pathlib import Path
import shlex
import subprocess
import sys


def _mkdir_ok(p):
    try:
        Path(p).mkdir(parents=True, exist_ok=True)
        (Path(p) / ".w").write_text("")
        (Path(p) / ".w").unlink()
        return True
    except OSError:
        return False


ROOT = Path(__file__).resolve().parent.parent
RT = ROOT / "vendor/gcn-recomp/runtime"
# The current translation output: the newest build/gen* that has generated sources, as
# tools/build_android.py also chooses. A regenerated tree is a new directory, so this
# follows it without an edit; GCN_GEN selects one explicitly for an A/B run.
def _newest_gen():
    dirs = [p for p in (ROOT / "build").glob("gen*")
            if p.is_dir() and list(p.glob("recomp_*.c"))]
    return max(dirs, key=lambda p: p.stat().st_mtime) if dirs else ROOT / "build/gen"
GEN = Path(os.environ.get("GCN_GEN") or _newest_gen())
LINK = "/system/bin/linker64"

# The toolchain is installed in this app's private data directory, which
# /storage/emulated cannot reach through a symlink (fuse denies them) and where
# binaries may not be execve'd directly, only through Android's linker. Resolve it
# from the known locations rather than a project-local link.
PREFIX_CANDIDATES = [
    os.environ.get("TERMUX_ROOT", ""),
    "/data/data/com.clozed.code/files/workspace/.tools/termux-root",
    str(ROOT / ".tools/termux-root"),
]
PREFIX = next((Path(p) for p in PREFIX_CANDIDATES if p and Path(p).is_dir()),
              ROOT / ".tools/termux-root")
CLANG = next((PREFIX / "bin" / n for n in ("clang-21", "clang")
              if (PREFIX / "bin" / n).exists()), PREFIX / "bin/clang-21")
RESOURCE = next((p for p in sorted(PREFIX.glob("lib/clang/*")) if p.is_dir()),
                PREFIX / "lib/clang/21")
AR = next((PREFIX / "bin" / n for n in ("llvm-ar", "ar")
           if (PREFIX / "bin" / n).exists()), PREFIX / "bin/llvm-ar")
LD = next((PREFIX / "bin" / n for n in ("ld.lld", "ld")
           if (PREFIX / "bin" / n).exists()), PREFIX / "bin/ld.lld")

# Where executables may actually be mapped and run. The workspace copy of the project
# (this app's private data) is preferred; /storage/emulated is not an option.
RUN_CANDIDATES = [
    os.environ.get("GCN_RUN_DIR", ""),
    "/data/data/com.clozed.code/files/workspace/build/run",
    str(ROOT / "build/run"),
]
RUN_DIR = Path(next(p for p in RUN_CANDIDATES if p and _mkdir_ok(p)))
OUT = RUN_DIR / "obj"

# The Android headers the compiler cannot find on its own, and the system libraries a
# device build links against (bionic, from /system; EGL and friends only when a target
# needs them -- the benchmark links none).
ANDROID_INC = str(PREFIX / "include")
SYS_LIB64 = "/system/lib64"

# The phone frontend: the Android shell (NativeActivity, EGL, touch) and its overlay.
# The renderer, the real audio mix and the AAudio device are the runtime's own, pulled in
# by the `so` target; the benchmark takes the stub audio and the stub renderer instead.
ANDROID_SRC = ROOT / "android"
# The upstream headset shell's Android sources (the AAudio device this library uses).
VENDOR_ANDROID = ROOT / "vendor/gcn-recomp/android"
PHONE_SOURCES = [
    ANDROID_SRC / "phone_main.cpp",
    ANDROID_SRC / "launcher.cpp",
    ANDROID_SRC / "overlay.cpp",
    ANDROID_SRC / "font.cpp",
    ANDROID_SRC / "touch_input.cpp",
    ANDROID_SRC / "netplay.cpp",
    ANDROID_SRC / "native_glue.cpp",
]
# What the shared library adds past the core: the real GL ES renderer and the real mix.
SO_RENDER = [
    "gx/render_gl.cpp", "gx/shadergen.cpp", "gx/gl_load.cpp", "png.cpp",
    "gx/glad_es/src/gles2.c",
]
SO_AUDIO = ["audio.cpp", VENDOR_ANDROID / "audio_aaudio.cpp"]
SO_LIBS = ["-lEGL", "-lGLESv3", "-landroid", "-llog", "-laaudio"]

EXCLUDED = {
    "main.cpp", "menu.cpp", "pad_bindings.cpp", "input_map.cpp", "ffb.cpp",
    "audio.cpp", "audio_sdl.cpp", "png.cpp", "record.cpp",
    "gx/render_gl.cpp", "gx/gl_load.cpp", "gx/shadergen.cpp",
    "bench_main.cpp", "audio_stub.cpp", "gx/render_stub.cpp",
}

# GCN_MEM_BASE applies to the runtime as well as the generated code: upstream makes it
# a PUBLIC define on game_recomp, which gcn_core links, and both sides must agree on
# where guest memory is (recomp.h GCN_MEM). Without it the runtime's reservation lands
# wherever mmap puts it while the generated code addresses 0x2000000000, and the first
# guest store faults on a page nothing mapped.
GAME_DEFS = ['GCN_GAME_TITLE="Shrek SuperSlam"', 'GCN_DISC_ID="G2RE52"',
             "GCN_MEM_BASE=0x2000000000ull"]
ENTRY_DEFS = ['GCN_DEFAULT_ISO="/storage/emulated/0/Games/GC/DreamWorks Shrek - SuperSlam (USA).rvz"',
              'GCN_IMAGE_DIR="rom"', 'GCN_APP_LABEL="SuperSlam Recomp (Experimental)"',
              "GCN_GAME_FPS=60"]

# The RVZ decoder (hw/rvz.cpp) is the one runtime user of zstd; -lz covers png_read's
# zlib use in gx/png_codec.cpp. zstd is linked as the static archive the NDK build also
# builds (tools/build_android.py, same pinned 1.5.6 sources): no Android device ships a
# public libzstd.so.1, and an APK's native libraries must be named lib*.so in any case.
ZSTD_A = ROOT / "build/zstd/libzstd.a"
LINK_LIBS = ["-lc++_shared", str(ZSTD_A), "-lz", "-lm", "-lc", "-ldl"]
# Outline atomics (__aarch64_ldadd* and friends) live in compiler-rt; the clang driver
# would add this library itself, but the hand-driven ld.lld link must list it.
BUILTINS = RESOURCE / "lib/linux" / "libclang_rt.builtins-aarch64-android.a"


def env():
    e = dict(os.environ)
    e["LD_LIBRARY_PATH"] = str(PREFIX / "lib")
    return e


def run(cmd, log=None):
    print(shlex.join(str(c) for c in cmd), flush=True)
    r = subprocess.run([LINK, str(cmd[0]), *cmd[1:]], env=env(), text=True,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if log is not None:
        log.write(r.stdout)
    if r.returncode:
        sys.exit(r.stdout or f"exit {r.returncode}: {shlex.join(str(c) for c in cmd)}")
    return r.stdout


def compile_c(src, *, std, cxx, includes, defines, warn=True):
    obj = OUT / (str(src).replace(str(ROOT) + "/", "").replace("/", "_") + ".o")
    return compile_c_to(src, obj, std=std, cxx=cxx, includes=includes, defines=defines, warn=warn)


def compile_c_to(src, obj, *, std, cxx, includes, defines, warn=True, target=None, pic=False):
    obj.parent.mkdir(parents=True, exist_ok=True)
    driver = CLANG
    cmd = [driver, f"--sysroot={PREFIX}", f"-resource-dir={RESOURCE}", f"-std={std}",
           "-O2", "-fno-strict-aliasing", "-fwrapv", "-ffp-contract=off",
           "-fno-signed-char", "-c", str(src), "-o", str(obj)]
    if pic:
        cmd.insert(2, "-fPIC")
    if target:
        cmd.insert(2, f"--target={target}")
    if cxx:
        # libc++ headers before the resource dir, or its <stddef.h> wrapper errors out;
        # -nostdinc++ drops the driver's own (here nonexistent) default paths.
        # -isystem takes its argument separately: clang ignores the -isystem= form.
        cmd.insert(2, "-nostdinc++")
        cmd.insert(3, "-isystem")
        cmd.insert(4, str(PREFIX / "include/c++/v1"))
        cmd.insert(5, "-isystem")
        cmd.insert(6, str(RESOURCE / "include"))
    cmd.insert(7, "-isystem")
    cmd.insert(8, ANDROID_INC)
    for d in defines:
        cmd.insert(6, f"-D{d}")
    for inc in includes:
        cmd.insert(6, f"-I{inc}")
    if warn:
        cmd.insert(6, "-Wno-unused-label")
        cmd.insert(6, "-Wno-unused-variable")
        cmd.insert(6, "-Wno-parentheses-equality")
    run(cmd)
    return obj


def link(out, objs, extra=(), shared=False):
    # The driver cannot execute ld.lld (execve block), so the link is driven by hand:
    # the same arguments clang++ would pass, with the CRT objects Termux ships.
    crt = PREFIX / "lib"
    cmd = [LD, "--sysroot=" + str(PREFIX), "-EL", "--fix-cortex-a53-843419",
           "-z", "now", "-z", "relro", "-z", "max-page-size=16384", "--no-rosegment",
           "--hash-style=gnu", "--eh-frame-hdr", "-m", "aarch64linux",
           *(["-shared", "-z", "defs", "-soname", Path(out).name,
              str(crt / "crtbegin_so.o"), *objs, str(crt / "crtend_so.o")]
             if shared else
             ["-pie", "-dynamic-linker", "/system/bin/linker64",
              str(crt / "crtbegin_dynamic.o"), *objs, str(crt / "crtend_android.o")]),
           *(["-rpath=$ORIGIN"] if shared else ["-rpath=" + str(PREFIX / "lib"), "-rpath=/system/lib64"]),
           *(["-L" + SYS_LIB64, "-L" + str(PREFIX / "lib")] if shared else ["-L" + str(PREFIX / "lib"), "-L" + SYS_LIB64]),
           "-o", str(out),
           *extra, *LINK_LIBS, "-lunwind", str(BUILTINS)]
    run(cmd)
    return out


def main():
    std_c, std_cxx = "c11", "c++20"
    includes = [RT, GEN]
    targets = sys.argv[1:]
    runtime_only = "runtime_only" in targets
    want_so = "so" in targets
    so_core_only = "so_core" in targets
    so_phone_only = "so_phone" in targets
    so_link_only = "so_link" in targets
    if so_core_only or so_phone_only or so_link_only:
        want_so = True

    OUT.mkdir(parents=True, exist_ok=True)
    objs = []

    # The shared library keeps its own objects: it compiles the renderer and the AAudio
    # device that the benchmark leaves out, and both must not end up in the bench link.
    so_objs = []
    so_out = OUT / "so"
    so_out.mkdir(parents=True, exist_ok=True)

    def compile_so(src, *, std=std_cxx, cxx=True, target="aarch64-linux-android29", pic=True):
        src = Path(src)
        if not src.is_absolute():
            src = RT / src
        tag = src.name + ("." + src.parent.name if src.parent.name in ("android", "glad_es", "src") else "")
        obj = so_out / (tag.replace("/", "_") + ".o")
        r = compile_c_to(src, obj, std=std, cxx=cxx,
                         includes=includes + [RT / "gx/glad_es/include", RT / "gx/glad/include",
                                              ANDROID_SRC, VENDOR_ANDROID],
                         defines=GAME_DEFS + ENTRY_DEFS + ["GCN_GL_ES", "__ANDROID_API__=29"],
                         target=target, pic=pic)
        so_objs.append(r)

    def reuse_so(src):
        # A targeted link must consume exactly the names a full build produces.
        src = Path(src)
        if not src.is_absolute():
            src = RT / src
        tag = src.name + ("." + src.parent.name if src.parent.name in ("android", "glad_es", "src") else "")
        obj = so_out / (tag.replace("/", "_") + ".o")
        if not obj.is_file():
            sys.exit(f"missing object for incremental .so build: {obj}")
        so_objs.append(obj)

    if want_so:
        # ---- the phone library ----
        # Core: everything the benchmark has, minus its stubs.
        for rel in sorted(p.relative_to(RT).as_posix() for p in RT.rglob("*.cpp")):
            if rel in EXCLUDED or rel.startswith(("gx/glad", "openxr")):
                continue
            if so_link_only or so_phone_only:
                reuse_so(rel)
            else:
                compile_so(rel)
        # The real renderer, mix and device.
        for rel in SO_RENDER:
            if so_core_only or so_link_only or so_phone_only:
                reuse_so(rel)
                continue
            is_c = str(rel).endswith(".c")
            compile_so(rel, std="c11" if is_c else std_cxx, cxx=not is_c, target="aarch64-linux-android29", pic=True)
        for rel in SO_AUDIO:
            if so_core_only or so_link_only or so_phone_only:
                reuse_so(rel)
            else:
                compile_so(rel, cxx=True, target="aarch64-linux-android29", pic=True)
        # The frontend.
        for src in PHONE_SOURCES:
            obj = so_out / (src.name + ".o")
            if so_core_only or so_link_only:
                if not obj.is_file():
                    sys.exit(f"missing object for incremental .so build: {obj}")
                so_objs.append(obj)
            else:
                so_objs.append(compile_c_to(src, obj, std=std_cxx, cxx=True,
                                            includes=includes + [ANDROID_SRC, ANDROID_SRC / "third_party", RT / "gx/glad_es/include"],
                                            defines=GAME_DEFS + ENTRY_DEFS + ["GCN_GL_ES", "__ANDROID_API__=29"],
                                            target="aarch64-linux-android29", pic=True))
        # The game. so_core/so_phone/so_link deliberately reuse these large, already-PIC objects.
        for src in sorted(GEN.glob("recomp_*.c")):
            obj = so_out / ("game_" + src.name + ".o")
            if so_core_only or so_link_only or so_phone_only:
                if not obj.is_file():
                    sys.exit(f"missing object for incremental .so build: {obj}")
                so_objs.append(obj)
            else:
                so_objs.append(compile_c_to(src, obj, std=std_c, cxx=False,
                                            includes=includes + [RT / "gx/glad_es/include"],
                                            defines=["GCN_MEM_BASE=0x2000000000ull"],
                                            target="aarch64-linux-android29", pic=True))

        lib = link(RUN_DIR / "libsuperslam.so", sorted(str(o) for o in so_objs),
                   extra=["-u", "ANativeActivity_onCreate"] + SO_LIBS, shared=True)
        print(f"linked {lib}")
        return

    if "probe" in targets:
        # The headless boot probe (tools/probe_boot.cpp): one small main() linked against
        # the phone library's own objects, so it needs no separate compile of the
        # generated game code. It answers, on this device and without a frontend, how far
        # the guest gets and where it stops; run it through linker64 like every binary
        # here. Expects a `so` build's objects in so_out (run `so` once first).
        so_out.mkdir(parents=True, exist_ok=True)
        probe_obj = compile_c_to(ROOT / "tools/probe_boot.cpp", so_out / "probe_boot.o",
                                 std=std_cxx, cxx=True,
                                 includes=includes + [ANDROID_SRC, ANDROID_SRC / "third_party", VENDOR_ANDROID],
                                 defines=GAME_DEFS + ENTRY_DEFS + ["__ANDROID_API__=29"],
                                 target="aarch64-linux-android29", pic=True)
        # Bionic on ARM64 rejects a main executable whose TLS segment is aligned to 8
        # (linker64: "executable's TLS segment is underaligned"); a 64-byte-aligned .tbss
        # section raises the PT_TLS alignment.
        tls_obj = so_out / "probe_tls_align.o"
        run([CLANG, f"--sysroot={PREFIX}", "--target=aarch64-linux-android29",
             "-c", str(ROOT / "tools/tls_align.s"), "-o", str(tls_obj)])
        # No Android UI, GL or AAudio in a headless boot: dropping them keeps the link to
        # system libraries every Android ships, and the audio HAL is replaced by the
        # benchmark's stub (only audio_push_dma is referenced, from the DSP).
        skip = {"phone_main.cpp.o", "native_glue.cpp.o", "launcher.cpp.o", "touch_input.cpp.o",
                "overlay.cpp.o", "netplay.cpp.o", "font.cpp.o", "audio.cpp.o", "audio_aaudio.cpp.android.o",
                "render_gl.cpp.o", "gl_load.cpp.o", "gles2.c.src.o", "shadergen.cpp.o",
                "probe_tls_align.o", "probe_boot.o", "audio_stub.o", "render_stub.o"}
        stub_incs = [RT]
        audio_stub = compile_c_to(RT / "audio_stub.cpp", so_out / "audio_stub.o",
                                  std=std_cxx, cxx=True, includes=stub_incs, defines=GAME_DEFS,
                                  target="aarch64-linux-android29", pic=True)
        render_stub = compile_c_to(RT / "gx/render_stub.cpp", so_out / "render_stub.o",
                                   std=std_cxx, cxx=True, includes=stub_incs, defines=GAME_DEFS,
                                   target="aarch64-linux-android29", pic=True)
        probe_objs = [probe_obj, tls_obj, audio_stub, render_stub] + sorted(
            p for p in so_out.glob("*.o") if p.name not in skip)
        exe = link(RUN_DIR / "probe_boot", probe_objs)
        print(f"linked {exe}")
        return

    # ---- runtime ----
    for rel in sorted(p.relative_to(RT).as_posix() for p in RT.rglob("*.cpp")):
        if rel in EXCLUDED or rel.startswith(("gx/glad", "openxr")):
            continue
        objs.append(compile_c(RT / rel, std=std_cxx, cxx=True, includes=includes,
                              defines=GAME_DEFS))

    # ---- bench entry + stubs ----
    if not runtime_only:
        for rel in ("bench_main.cpp", "gx/render_stub.cpp", "audio_stub.cpp"):
            objs.append(compile_c(RT / rel, std=std_cxx, cxx=True, includes=includes,
                                  defines=GAME_DEFS + ENTRY_DEFS))

    # ---- recompiled game code ----
    if not runtime_only:
        game_includes = includes + [RT / "gx/glad/include"]
        for src in sorted(GEN.glob("recomp_*.c")):
            objs.append(compile_c(src, std=std_c, cxx=False, includes=game_includes,
                                  defines=["GCN_MEM_BASE=0x2000000000ull"]))
    else:
        objs = []

    # ---- archive (objects stay app-private: llvm-ar cannot read /storage members) ----
    (OUT / "objs.txt").write_text("\n".join(sorted(str(o) for o in objs)) + "\n")
    archive = OUT / "superslam_bench.a"
    if archive.exists():
        archive.unlink()
    run([AR, "rcs", str(archive), *sorted(str(o) for o in objs)])
    print(f"archived {len(objs)} objects -> {archive}")

    if runtime_only:
        return

    # ---- executable, in the only directory this device will map ----
    exe = link(RUN_DIR / "superslam_bench", sorted(str(o) for o in objs))
    print(f"linked {exe}")


if __name__ == "__main__":
    main()
