# Shrek SuperSlam — experimental native recompilation

Created by **BannedPenta01 AKA Jan Michael** 🇵🇷 — built with an AI agent, entirely on a phone, no PC.

Game-specific static PowerPC/Gekko-to-C scaffolding for the user's **USA GameCube** disc,
using the pinned `gcn-recomp` runtime in `vendor/gcn-recomp`. This is not an emulator
frontend and does not contain game code, assets or binaries.

**Current status: an APK builds, is signed, and boots the retail disc on a device. The
headless probe now plays through the publisher logos and into the intro movie (with the
250 explicit entries in `recomp/entries.txt`), but the phone's own window has not yet been
observed drawing the game.**
See [docs/STATUS.md](docs/STATUS.md) for verified results, warnings and the remaining
reverse-engineering work.

## Supported input

Only the exact `G2RE52` image is configured:

- `DreamWorks Shrek - SuperSlam (USA).rvz`
- expected DOL SHA-1 `635ca20e373084001c17f305e7cec10de19d7514`

Use your own legally obtained image. Never share `build/`, the extracted DOL, generated C,
assets or resulting native binaries.

## Analysis on this Android workspace

Everything runs with the sandbox's own `python3` (3.14, in `$PREFIX/bin`), directly:

```sh
python3 tools/test_prepare.py        # FST parser unit tests, no game data
python3 tools/test_ret_sites.py      # synthetic-DOL test: every call return site is a resume point
python3 tools/test_orphan_entries.py # synthetic-DOL test: an unseedable prologue becomes an entry

python3 tools/prepare.py \
  "/storage/emulated/0/Games/GC/DreamWorks Shrek - SuperSlam (USA).rvz"
GEN=build/gen$(date +%s)   # a fresh directory: the build drivers use the newest build/gen*
python3 vendor/gcn-recomp/recomp/recomp.py \
  build/main.dol analysis/symbols.txt "$GEN" recomp
```

The `linker64` wrapper the original notes describe was only needed for a Python copied
into app-private storage; that copy is gone and the wrapper is no longer required.

The preparation step reads required RVZ ranges directly and writes only local analysis
outputs under ignored `build/` and `analysis/`. Use `--skip-recomp` to refresh just the DOL
and disc metadata without regenerating function analysis. Besides `analysis/symbols.txt` it
writes `recomp/entries.txt`: function entries the static analysis cannot prove (a prologue
after a terminator that only a run-time-built pointer reaches), which the translator makes
dispatchable without changing the original symbol sizes. Keep it under version control with
the other `recomp/` metadata, and re-run `analysis/find_orphan_entries.py` if you change the
function analysis by hand.

## Native build

On a normal desktop host with CMake, Ninja, Python and a C++20 compiler:

```sh
cmake -S . -B build/native -G Ninja \
  -DGAME_ISO="/path/to/DreamWorks Shrek - SuperSlam (USA).rvz"
cmake --build build/native --target superslam_bench runtime_check
```

The upstream runtime needs SDL2/OpenGL for the desktop executable. `superslam_bench` is the
headless starting point; neither target has yet been proven to compile or boot this game.
There is no Gradle and no Android SDK here; the APK pipeline below is `aapt2` + `apksigner`
driven by a script.

## Android build, on a host with the NDK

```sh
ANDROID_NDK_HOME=/path/to/android-ndk python3 tools/build_android.py check
ANDROID_NDK_HOME=/path/to/android-ndk python3 tools/build_android.py so
```

`check` compiles the phone frontend (`android/`), the runtime core, the GL ES renderer and
the AAudio device for arm64-v8a API 29 and links them into a shared library with an empty
guest in place of the game: it needs no disc image and is the compile-and-link check for
the frontend. `so` builds the real `libsuperslam.so`, which also needs the generated game
code, so run `tools/prepare.py` on your own image and `recomp.py` first. Neither
packages an APK: that is `tools/build_apk.py`, below.

For a real phone port, adapt the runtime to a conventional Android frontend (touch and
Bluetooth controls, lifecycle, storage access and rendering), then build/package it yourself
with Android Studio or CI. The bundled Android code is primarily an OpenXR headset shell.

## Android build, on this device

No NDK is available in this sandbox; the Termux clang in `$PREFIX` is the toolchain and
`tools/build_host.py` drives it:

```sh
TERMUX_ROOT=$PREFIX GCN_RUN_DIR=$HOME/.cache/gcnrun \
CPATH=$PREFIX/include/aarch64-linux-android \
python3 tools/build_host.py so              # -> $GCN_RUN_DIR/libsuperslam.so
cp $GCN_RUN_DIR/libsuperslam.so build/android/
```

`CPATH` is required here: the prefix has `linux/` and `asm-generic/` headers but no `asm/`,
and this clang does not add `$PREFIX/include/aarch64-linux-android` to its search path
itself. `GCN_RUN_DIR` must be app-private storage, because `/storage/emulated` will not
map an executable.

## APK

`aapt2`, `apksigner` and a JDK must be on PATH (`pkg install aapt2 apksigner openjdk-17`);
`android.jar` is fetched once from dl.google.com into `$TMPDIR/apktool` unless `ANDROID_JAR`
points at one. There is no Gradle and no dex step: the manifest is `hasCode="false"`.

```sh
python3 tools/build_apk.py                 # -> build/android/SuperSlam-recomp.apk
```

The APK is signed with a local debug keystore (v3), is about 15 MB, and runs on a device as of
2026-12-08: GL ES 3.2, audio and the picker all come up, and it waits on the picker
screen. The installed app is labelled **Crumpetdash** (after the game's crumpet-dash
technique); the package id stays `io.github.superslam.recomp`.
A tapped `.rvz`/`.iso`/`.ciso` boots the retail disc into the SDK's OS init
(`game started`, then the Dolphin banner through VI). The headless probe plays on into the
intro movie; the phone's window has not yet been seen drawing it.
On first launch that native picker (`android/launcher.cpp`) asks for a disc
image: it lists shared storage, which needs the one-time **All files access** grant (its
first row opens the app-specific system toggle — or, from adb/Shizuku,
`appops set io.github.superslam.recomp MANAGE_EXTERNAL_STORAGE allow`), and a tapped
`.rvz`/`.iso`/`.ciso`/... goes straight to boot — no copy into the app directory.
The picker remembers the last folder it was in, and its settings page has a **Cheats**
page: Unlock Everything and Debug Camera (memory codes), plus the competitive
Disable Items / Triggers / Spitters codes from the ShrekBoards Dolphin set, which
skip their call sites at runtime.
On Android 13+ a sideloaded APK's toggle is greyed until *Settings > Apps > SuperSlam >
⋮ > Allow restricted settings* is used first; the launcher's status line says that when
you come back with the grant still off. Putting the image at
`Android/data/io.github.superslam.recomp/files/game.iso` (or `game.ciso`) skips the
picker and every permission.

The row above the list, **Settings: picture, frame rate, resolution**, opens the phone
version of the desktop menu's display settings: performance mode (120 Hz, 2x, FXAA),
low-end mode (60 Hz, 1x, no AA), and aspect ratio, frame rate (60–144 Hz or unlimited),
internal resolution (1x–4x), anti-aliasing (FXAA or MSAA 2/4/8x) and emulated CPU speed
(1x–8x) individually. Changes apply immediately and are saved to `settings.ini` in the
app's files directory, in the same key spelling the desktop frontend uses, so a file
copied from a PC is read and the other keys in it are preserved.

Installing needs a shell uid: `pm install` will not read an APK from `/storage/emulated`,
so copy it to `/data/local/tmp` first.

## Phone controls

In a match the touch pad is the lower-left stick, a 2x2 onion-button panel on the right,
L/R above it, Z over them, and Start at the top centre. A held L/R plate sends the full
analog trigger as well as its button bit. Between the stick and the buttons a small,
faint secondary (C) stick sits: it feeds the pad's C-stick axes, which the game reads for
rolls and camera, and it is deliberately quiet so it does not crowd the screen.
Outside a match the whole screen is a vertical drag stick, with A on the right, B on the
left and START across the top. A Bluetooth or USB gamepad (XInput/DInput/HID) drives the
same pad; while one is attached the touch pad and menu hints hide, and they return when
it is unplugged.

The **NET** plate top right is always drawn. Its **Quick Match** button listens for
another phone on the same Wi-Fi for two seconds and then hosts if nobody answers. **Host**
opens a room screen (the room stays open, with this phone's address on it) and **Join**
opens a browser that lists the rooms found on the Wi-Fi; tap one to join it. The host's
pad is player one and drives both menus, the other phone's pad is player two, and pads are
exchanged over UDP at about 30 Hz. This is delay-based LAN sync, not rollback: the runtime
has no per-frame guest snapshot to resimulate from, so both phones must start from the
same screen (the panel says so).


## Source map

- `tools/prepare.py` — direct RVZ/DOL/FST reader and analysis driver.
- `tools/test_prepare.py` — synthetic FST regression tests, no game data needed.
- `tools/build_apk.py` — package `libsuperslam.so` into a signed APK (aapt2 + apksigner).
- `analysis/` — heuristic function and SDK analysis; symbols are not recovered originals.
  `find_orphan_entries.py` separately writes the prologue entries that only run-time-built
  pointers reach (the intro-movie `80152780` class of crash).
- `recomp/` — SuperSlam-specific translator names, HLE, special calls and conservative tables.
- `vendor/gcn-recomp/` — original recompiler/runtime at the revision in `vendor/UPSTREAM_REVISION`.
- `docs/STATUS.md` — exact progress and blockers.
