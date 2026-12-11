#!/usr/bin/env python3
"""Package the phone library into an installable APK.

    python3 tools/build_apk.py                 # build/android/libsuperslam.so -> APK
    python3 tools/build_apk.py --so /path/to/libsuperslam.so --out /path/to/app.apk

What it does, and why each step is here:

  1. aapt2 link compiles android/AndroidManifest.xml against an android.jar, and packages
     android/res (the launcher icon) when that directory exists. The manifest is written
     by hand (hasCode="false", NativeActivity), so there is no Gradle, no resource merging
     and no dex step -- only the binary manifest and its resources.
  2. The arm64-v8a native libraries are appended as lib/<abi>/*.so: libsuperslam.so
     itself, plus libc++_shared.so, which it links dynamically (its only dependency
     that is not a system library -- zstd is linked statically, see build_host.py).
  3. zipalign, if one is on PATH, then apksigner signs with a local debug keystore.
     targetSdkVersion is 34, so Android will not install a v1-only signature: signing
     is not optional.

aapt2, apksigner and a JDK (keytool) are not vendored; install them (`pkg install
aapt2 apksigner openjdk-17`) or put them on PATH. android.jar is the platform jar; it
is fetched once from dl.google.com into $TMPDIR/apktool when --android-jar is not given
and ANDROID_JAR is unset. Nothing here fetches game data.
"""
import os
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

# This script's own directory is sys.path[0], and tools/dis.py shadows the standard
# library module of that name. Python 3.14's argparse reaches `dis` through
# dataclasses -> inspect, so importing it from here explodes (the same trap catches
# tools/build_android.py --help). Drop our directory from the path first: nothing in
# this file imports from tools/.
sys.path = [p for p in sys.path
            if Path(p or ".").resolve() != Path(__file__).resolve().parent]

import argparse  # noqa: E402  (after the sys.path guard above)

ROOT = Path(__file__).resolve().parent.parent
MANIFEST = ROOT / "android/AndroidManifest.xml"
RES = ROOT / "android/res"
DEFAULT_SO = ROOT / "build/android/libsuperslam.so"
DEFAULT_OUT = ROOT / "build/android/SuperSlam-recomp.apk"
DEFAULT_ABI = "arm64-v8a"
ANDROID_JAR_URL = "https://dl.google.com/android/repository/platform-35_r02.zip"


def tool(name):
    """The tool's path, or None. On this device binaries may not be execve'd directly,
    so a tool that exists but cannot run is reported as missing and found again through
    Android's linker by run()."""
    p = shutil.which(name)
    return Path(p) if p else None


def run(cmd, *, allow_linker=True):
    """Run cmd directly; if the sandbox refuses to exec it, retry through linker64
    (the property build_host.py documents: a PIE in app storage only runs that way)."""
    cmd = [str(c) for c in cmd]
    print("+", " ".join(cmd), flush=True)
    try:
        r = subprocess.run(cmd, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    except OSError as e:
        # The sandbox refuses to exec this binary directly; Android's linker will load
        # it from any readable path (the property build_host.py is built around).
        linker = "/system/bin/linker64"
        if allow_linker and Path(linker).is_file() and isinstance(e, OSError):
            return run([linker, *cmd], allow_linker=False)
        sys.exit(f"{cmd[0]}: {e}")
    if r.returncode and allow_linker:
        if isinstance(r.stdout, str) and ("exec" in r.stdout.lower()
                                          or "permission denied" in r.stdout.lower()):
            linker = "/system/bin/linker64"
            if Path(linker).is_file():
                return run([linker, *cmd], allow_linker=False)
    if r.stdout:
        sys.stdout.write(r.stdout)
    if r.returncode:
        sys.exit(f"exit {r.returncode}: {' '.join(cmd)}")
    return r.stdout


def find_android_jar(arg):
    if arg:
        p = Path(arg)
        if not p.is_file():
            sys.exit(f"--android-jar: no such file: {p}")
        return p
    if os.environ.get("ANDROID_JAR"):
        p = Path(os.environ["ANDROID_JAR"])
        if p.is_file():
            return p
    jar = Path(tempfile.gettempdir()) / "apktool/android.jar"
    if jar.is_file():
        return jar
    # The one download this script makes: a platform zip containing android.jar.
    import urllib.request
    jar.parent.mkdir(parents=True, exist_ok=True)
    zip_path = jar.parent / "platform.zip"
    print(f"fetching android.jar from {ANDROID_JAR_URL}", flush=True)
    with urllib.request.urlopen(ANDROID_JAR_URL) as r:
        data = r.read()
    zip_path.write_bytes(data)
    with zipfile.ZipFile(zip_path) as z:
        names = [n for n in z.namelist() if n.endswith("/android.jar") or n == "android.jar"]
        if not names:
            sys.exit("the platform zip contains no android.jar")
        with z.open(names[0]) as src, open(jar, "wb") as dst:
            shutil.copyfileobj(src, dst)
    zip_path.unlink()
    print(f"android.jar -> {jar} ({jar.stat().st_size} bytes)", flush=True)
    return jar


def make_keystore(path):
    keytool = tool("keytool")
    if not keytool:
        sys.exit("keytool not found: install a JDK (pkg install openjdk-17) or put one on PATH")
    if path.is_file():
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    run([keytool, "-genkeypair", "-keystore", path, "-storepass", "android",
         "-keypass", "android", "-alias", "androiddebugkey", "-keyalg", "RSA",
         "-keysize", "2048", "-validity", "10000",
         "-dname", "CN=Android Debug,O=Android,C=US"])
    print(f"keystore -> {path}", flush=True)


def main():
    ap = argparse.ArgumentParser(description="package libsuperslam.so into an APK")
    ap.add_argument("--so", default=str(DEFAULT_SO), help="the phone library to package")
    ap.add_argument("--out", default=str(DEFAULT_OUT), help="APK to write")
    ap.add_argument("--abi", default=DEFAULT_ABI)
    ap.add_argument("--android-jar", default=None)
    ap.add_argument("--ks", default=str(ROOT / "build/android/debug.jks"))
    ap.add_argument("--manifest", default=str(MANIFEST))
    a = ap.parse_args()

    so = Path(a.so)
    if not so.is_file():
        sys.exit(f"no library at {so}: run tools/build_host.py so (or build_android.py so) first")
    manifest = Path(a.manifest)
    if not manifest.is_file():
        sys.exit(f"no manifest at {manifest}")

    aapt2 = tool("aapt2")
    if not aapt2:
        sys.exit("aapt2 not found: pkg install aapt2, or put one on PATH")
    jar = find_android_jar(a.android_jar)
    out = Path(a.out)
    out.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(dir=out.parent) as td:
        td = Path(td)
        unsigned = td / "unsigned.apk"
        aligned = td / "aligned.apk"

        # 1. binary manifest, with the launcher icon if android/res is present
        res_zip = None
        if RES.is_dir():
            res_zip = td / "resources.zip"
            run([aapt2, "compile", "--dir", RES, "-o", res_zip])
        link = [aapt2, "link", "-o", unsigned, "-I", jar, "--manifest", manifest,
                "--min-sdk-version", "29", "--target-sdk-version", "34"]
        if res_zip:
            link.append(res_zip)
        run(link)

        # 2. native libraries, under the name Android's installer looks for
        libdir = td / "lib" / a.abi
        libdir.mkdir(parents=True)
        shipped = [so]
        # The one non-system dependency of libsuperslam.so. It is found next to it in
        # the APK, which is where the installer extracts lib/<abi>/.
        cxx_env = os.environ.get("CXX_SHARED")
        cxx = Path(cxx_env) if cxx_env else Path(os.environ.get("PREFIX", "")) / "lib/libc++_shared.so"
        if cxx.is_file():
            shipped.append(cxx)
        else:
            print(f"warning: {cxx} not found; the APK will lack libc++_shared.so", flush=True)
        for src in shipped:
            (libdir / src.name).write_bytes(src.read_bytes())
        with zipfile.ZipFile(unsigned, "a", zipfile.ZIP_DEFLATED) as z:
            for f in sorted(libdir.iterdir()):
                z.write(f, f"lib/{a.abi}/{f.name}")

        # 3. alignment (optional), then a v2/v3 signature
        to_sign = unsigned
        align = tool("zipalign")
        if align:
            run([align, "-f", "-p", "4", unsigned, aligned])
            to_sign = aligned
        else:
            print("zipalign not found: signing without it (fine with extractNativeLibs=true)",
                  flush=True)

        ks = Path(a.ks)
        make_keystore(ks)
        apksigner = tool("apksigner")
        if not apksigner:
            sys.exit("apksigner not found: pkg install apksigner, or put one on PATH")
        run([apksigner, "sign", "--ks", ks, "--ks-pass", "pass:android",
             "--key-pass", "pass:android", "--out", out, to_sign])
        run([apksigner, "verify", "--verbose", out])

    print(f"APK -> {out} ({out.stat().st_size} bytes)", flush=True)


if __name__ == "__main__":
    main()
