#!/usr/bin/env python3
"""Cross-build the phone library with the Android NDK, on an ordinary Linux/macOS host.

This is the desktop counterpart of tools/build_host.py. That one drives a Termux clang
through Android's linker on the device itself, because nothing there may be execve'd;
this one uses the NDK's own clang driver, which links normally, so it needs no harness
beyond the source lists below.

Targets:
  check   compile the runtime core, the renderer, the AAudio device and the phone
          frontend, and link them into build/android/libsuperslam.so together with
          tools/android_game_stub.c in place of the recompiled game. This is the
          compile-and-link check for the frontend: it needs no disc image, and it is
          what proves the shell builds. The result cannot play anything -- the guest
          function table is empty -- and is not packaged.
  so      the real library: the same sources plus the generated game code
          (build/gen*/recomp_*.c, from tools/prepare.py and recomp.py). Fails with a
          message naming the missing step if they are not there.

The NDK is found from ANDROID_NDK_HOME / ANDROID_NDK_ROOT, or -Dndk=...; the API level
and ABI default to 29 / arm64-v8a (what AndroidManifest.xml's minSdk and the project's
GCN_MEM_BASE assume).
"""
import argparse
import hashlib
import os
import shlex
import subprocess
import sys
import tarfile
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RT = ROOT / "vendor/gcn-recomp/runtime"
ANDROID_SRC = ROOT / "android"
VENDOR_ANDROID = ROOT / "vendor/gcn-recomp/android"
OUT = ROOT / "build/android"

# The phone frontend, and the runtime pieces it is built on: the core (everything below
# the renderer and the SDL frontend), then the real GL ES renderer, the real mix and its
# AAudio device. The headset shell's sources and the desktop-only ones are not here.
EXCLUDED = {
    "main.cpp", "menu.cpp", "pad_bindings.cpp", "input_map.cpp", "ffb.cpp",
    "audio.cpp", "audio_sdl.cpp", "png.cpp", "record.cpp",
    "gx/render_gl.cpp", "gx/gl_load.cpp", "gx/shadergen.cpp",
    "bench_main.cpp", "audio_stub.cpp", "gx/render_stub.cpp",
}
RENDER = ["gx/render_gl.cpp", "gx/shadergen.cpp", "gx/gl_load.cpp", "png.cpp",
          "gx/glad_es/src/gles2.c"]
# The RVZ decoder is the runtime's one user of zstd; the NDK ships no zstd, so the
# library's decoder sources are built in here (see --zstd, default build/zstd).
ZSTD_SRC = ["common/*.c", "decompress/*.c"]
AUDIO = ["audio.cpp", VENDOR_ANDROID / "audio_aaudio.cpp"]
PHONE = ["phone_main.cpp", "launcher.cpp", "overlay.cpp", "font.cpp", "touch_input.cpp",
         "netplay.cpp", "native_glue.cpp"]
LIBS = ["-lEGL", "-lGLESv3", "-landroid", "-llog", "-laaudio", "-lz"]

GAME_DEFS = ['GCN_GAME_TITLE="Shrek SuperSlam"', 'GCN_DISC_ID="G2RE52"',
             "GCN_MEM_BASE=0x2000000000ull"]
ENTRY_DEFS = ['GCN_DEFAULT_ISO=""', 'GCN_IMAGE_DIR="rom"',
              'GCN_APP_LABEL="SuperSlam Recomp (Experimental)"', "GCN_GAME_FPS=60"]
WARN = ["-Wall", "-Wno-unused-function", "-Wno-unused-label", "-Wno-unused-variable",
        "-Wno-parentheses-equality"]
CXX = ["-std=c++20", "-O2", "-fPIC", "-fno-strict-aliasing", "-fwrapv", "-ffp-contract=off"]
C = ["-std=c11", "-O2", "-fPIC", "-fno-strict-aliasing", "-fwrapv", "-ffp-contract=off"]


def find_ndk(arg):
    for p in (arg, os.environ.get("ANDROID_NDK_HOME"), os.environ.get("ANDROID_NDK_ROOT")):
        if p and (Path(p) / "toolchains/llvm/prebuilt").is_dir():
            return Path(p)
    for base in (Path(os.environ.get("HOME", "/")), Path("/opt"), Path("/usr/local")):
        for cand in sorted(base.glob("android-ndk-*")) + sorted(base.glob("ndk/*")):
            if (cand / "toolchains/llvm/prebuilt").is_dir():
                return cand
    sys.exit("no Android NDK found: set ANDROID_NDK_HOME or pass -Dndk=<path>")


ZSTD_VERSION = "1.5.6"
ZSTD_URL = f"https://github.com/facebook/zstd/releases/download/v{ZSTD_VERSION}/zstd-{ZSTD_VERSION}.tar.gz"
ZSTD_SHA256 = "8c29e06cf42aacc1eafc4077ae2ec6c6fcb96a626157e0593d5e82a34fd403c1"


def zstd_dir():
    """zstd's decoder sources, fetched once into build/zstd (the vendor CMake fetches the
    same release; the NDK has no zstd of its own)."""
    root = ROOT / "build/zstd"
    lib = root / f"zstd-{ZSTD_VERSION}/lib"
    if (lib / "zstd.h").exists():
        return lib
    tgz = root / f"zstd-{ZSTD_VERSION}.tar.gz"
    root.mkdir(parents=True, exist_ok=True)
    print(f"fetching zstd {ZSTD_VERSION}", flush=True)
    with urllib.request.urlopen(ZSTD_URL) as r:
        data = r.read()
    if hashlib.sha256(data).hexdigest() != ZSTD_SHA256:
        sys.exit("zstd download did not match its pinned hash")
    tgz.write_bytes(data)
    with tarfile.open(tgz) as t:
        t.extractall(root)
    return lib


def gen_dir():
    # The newest translation output, as tools/build_host.py uses build/gen6.
    dirs = [p for p in (ROOT / "build").glob("gen*") if p.is_dir() and list(p.glob("recomp_*.c"))]
    return max(dirs, key=lambda p: p.stat().st_mtime) if dirs else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("target", nargs="?", default="check", choices=["check", "so"])
    ap.add_argument("-D", dest="defs", action="append", default=[])
    ap.add_argument("--api", default="29")
    ap.add_argument("--abi", default="arm64-v8a")
    ap.add_argument("--ndk", default=None)
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 1)
    a = ap.parse_args()
    for d in a.defs:
        k, _, v = d.partition("=")
        if k == "ndk":
            a.ndk = v
        else:
            sys.exit(f"unknown -D{k}")

    ndk = find_ndk(a.ndk)
    host = subprocess.run(["uname", "-s"], capture_output=True, text=True).stdout.strip()
    triple = {"Linux": "linux-x86_64", "Darwin": "darwin-x86_64"}.get(host, "linux-x86_64")
    bin_dir = ndk / "toolchains/llvm/prebuilt" / triple / "bin"
    tag = {"arm64-v8a": "aarch64", "armeabi-v7a": "armv7a", "x86_64": "x86_64"}[a.abi]
    target = f"{tag}-linux-android{a.api}"
    cc = bin_dir / "clang"
    cxx = bin_dir / "clang++"
    if not cxx.exists():
        sys.exit(f"{cxx} is missing from the NDK")
    print(f"NDK {ndk.name}, target {target}, {a.jobs} jobs", flush=True)

    gen = gen_dir()
    if a.target == "so" and not gen:
        sys.exit("no generated game code: run tools/prepare.py on your disc image, then\n"
                 "  vendor/gcn-recomp/recomp/recomp.py build/main.dol analysis/symbols.txt build/gen recomp\n"
                 "and run this again. (This host has no disc image, so only `check` can run here.)")

    zlib = zstd_dir()
    includes = [RT, ANDROID_SRC, ANDROID_SRC / "third_party", RT / "gx/glad_es/include"] + (
        [gen] if gen else [])
    common = [f"--target={target}", "-fPIC"] + WARN

    def compile_one(src, obj, *, pkgs):
        obj.parent.mkdir(parents=True, exist_ok=True)
        is_c = src.suffix == ".c"
        if src.name in PHONE:
            std, flags = CXX, CXX
            incs = [RT, RT / "gx/glad_es/include", ANDROID_SRC, ANDROID_SRC / "third_party"]
        else:
            std, flags = (C, C) if is_c else (CXX, CXX)
            incs = [RT, RT / "gx/glad_es/include", zlib] + ([gen] if gen else [])
        cmd = [str(cc if is_c else cxx), *flags, *common, *std, *[f"-I{i}" for i in incs],
               *[f"-D{d}" for d in GAME_DEFS + ENTRY_DEFS + ["GCN_GL_ES"]],
               "-c", str(src), "-o", str(obj)]
        pkgs.append((str(obj), cmd))

    objs = []
    pkgs = []
    for p in RT.rglob("*.cpp"):
        rel = p.relative_to(RT).as_posix()
        if rel in EXCLUDED or rel.startswith("openxr"):
            continue
        objs.append(OUT / ("rt_" + rel.replace("/", "_") + ".o"))
        compile_one(p, objs[-1], pkgs=pkgs)
    for rel in RENDER + AUDIO:
        p = RT / rel if not Path(rel).is_absolute() else Path(rel)
        objs.append(OUT / ("rt_" + p.name + ".o"))
        compile_one(p, objs[-1], pkgs=pkgs)
    for name in PHONE:
        objs.append(OUT / ("phone_" + name + ".o"))
        compile_one(ANDROID_SRC / name, objs[-1], pkgs=pkgs)
    zlib_dir = zstd_dir()
    for pat in ZSTD_SRC:
        for p in sorted(zlib_dir.glob(pat)):
            objs.append(OUT / ("zstd_" + p.name + ".o"))
            objs_path = objs[-1]
            objs_path.parent.mkdir(parents=True, exist_ok=True)
            pkgs.append((str(objs_path),
                         [str(cc), *C, *common, f"-I{zlib_dir}", "-DZSTD_DISABLE_ASM",
                          "-c", str(p), "-o", str(objs_path)]))
    if gen:
        for p in sorted(gen.glob("recomp_*.c")):
            objs.append(OUT / ("game_" + p.name + ".o"))
            obj = objs[-1]
            obj.parent.mkdir(parents=True, exist_ok=True)
            pkgs.append((str(obj), [str(cc), *C, *common, "-O2", "-fno-strict-aliasing",
                                    "-fwrapv", "-ffp-contract=off", "-Wno-unused-label",
                                    "-Wno-unused-variable", "-Wno-parentheses-equality",
                                    *[f"-I{i}" for i in (RT, gen)], "-DGCN_MEM_BASE=0x2000000000ull",
                                    "-c", str(p), "-o", str(obj)]))
    else:
        objs.append(OUT / "game_stub.o")
        pkgs.append((str(objs[-1]), [str(cc), *C, *common, *[f"-I{i}" for i in (RT,)],
                                     "-c", str(ROOT / "tools/android_game_stub.c"), "-o", str(objs[-1])]))

    # Compile in parallel; stop at the first failure and show its diagnostics whole.
    procs = []
    failed = []
    it = iter(pkgs)
    running = []

    def start():
        for obj, cmd in it:
            running.append((obj, subprocess.Popen(cmd, stdout=subprocess.PIPE,
                                                  stderr=subprocess.STDOUT, text=True)))
            return True
        return False

    for _ in range(a.jobs):
        if not start():
            break
    while running:
        obj, p = running.pop(0)
        out = p.communicate()[0]
        if p.returncode != 0:
            failed.append((obj, out))
            print(f"FAILED {obj}", flush=True)
        if not start() and failed:
            # Drain and stop: one broken source usually explains the rest.
            for o, q in running:
                q.communicate()
            break

    if failed:
        for obj, out in failed:
            print(f"\n=== {obj}\n{out}", file=sys.stderr)
        sys.exit(f"{len(failed)} source(s) failed to compile")

    lib = OUT / ("libsuperslam.so" if gen else "libsuperslam-stub.so")
    cmd = [str(cxx), f"--target={target}", "-shared", "-o", str(lib),
           *[str(o) for o in objs], *LIBS, "-u", "ANativeActivity_onCreate", "-lz",
           "-Wl,--no-undefined", "-static-libstdc++", "-Wl,-soname,libsuperslam.so"]
    print(shlex.join(cmd), flush=True)
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr, file=sys.stderr)
        sys.exit("link failed")
    print(f"built {lib} ({lib.stat().st_size // 1024} KiB)")
    if not gen:
        print("stub build: no game code in it. Run tools/prepare.py on your own disc image, then\n"
              "this script with `so`, for a library that can play.")


if __name__ == "__main__":
    main()
