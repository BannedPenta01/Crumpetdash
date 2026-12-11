# AGENTS.md — handoff notes for a local coding agent

Read this before changing anything. It is the state of the project as handed over, not a
wishlist.

## What this project is

A GameCube → native recompilation of **Shrek SuperSlam (USA)**, disc ID `G2RE52`. The
translator (`vendor/gcn-recomp/recomp/`) turns the game's PowerPC `main.dol` into C; the
runtime (`vendor/gcn-recomp/runtime/`) executes that C with a Gekko MMU, GX renderer, HLE
OS layer and audio. `android/` is a phone frontend (NativeActivity + EGL + AAudio +
on-screen pad), `recomp/` is the SuperSlam-specific metadata (names, HLE, patches), and
`tools/` holds preparation, analysis and build drivers.

Nothing here is an emulator and **no game code, assets or binaries are in the tree**: the
DOL is extracted from the user's own image into ignored `build/` at build time.

## Hard rules

- Never commit, zip or share `build/`, `rom/`, `.tools/`, the extracted `main.dol`,
  `build/gen*/recomp_*.c`, decoded textures/audio, memory dumps or any native binary
  derived from them. They are third-party game data. Only source, scripts, address
  metadata and original integration code are distributable.
- Do not add a disc image, keys, or a downloader for one.
- Keep `python3` invocations portable: the tools are plain scripts, no packages beyond the
  standard library (the NDK build fetches zstd sources itself, once, pinned by SHA-256).

## Requirements

- Python 3.10+ (any recent `python3` works; no pip installs needed).
- For the native build: an Android NDK, r27 or newer, `ANDROID_NDK_HOME` set or passed as
  `--ndk=`. Network access for the one-time zstd 1.5.6 source download into `build/zstd`.
- A host with CMake 3.20+/Ninja/C++20 is optional, only for the desktop targets.

## Checks that need no game data — run these first

```sh
python3 tools/test_prepare.py        # FST parser unit tests
python3 tools/test_ret_sites.py      # synthetic-DOL test: every call return site is a resume point
python3 tools/test_orphan_entries.py # synthetic-DOL test: a prologue only a runtime pointer reaches
ANDROID_NDK_HOME=/path/to/android-ndk python3 tools/build_android.py check
```

All four should exit 0. The last one compiles the whole phone frontend, runtime core,
GL ES renderer and AAudio device for arm64-v8a API 29, and links them against
`tools/android_game_stub.c` (an empty guest function table) into
`build/android/libsuperslam-stub.so` (about 2.9 MB). It proves the frontend builds and
needs no disc image. It cannot play anything.

## Full build — needs the user's own `DreamWorks Shrek - SuperSlam (USA).rvz`

Ask the user for the path; never fetch it. The DOL SHA-1 is pinned, so a wrong or
modified image is rejected rather than mis-translated.

```sh
python3 tools/prepare.py "/path/to/DreamWorks Shrek - SuperSlam (USA).rvz"
GEN=build/gen$(date +%s)   # a fresh directory: the build drivers use the newest build/gen*
python3 vendor/gcn-recomp/recomp/recomp.py build/main.dol analysis/symbols.txt "$GEN" recomp
ANDROID_NDK_HOME=/path/to/android-ndk python3 tools/build_android.py so
```

- `prepare.py` does random-access RVZ reads, verifies disc ID `G2RE52` and DOL SHA-1
  `635ca20e373084001c17f305e7cec10de19d7514`, writes `build/main.dol`, disc metadata and
  the three analysis passes. `--skip-recomp` refreshes only the DOL and metadata.
- The analysis writes `recomp/entries.txt` as well as `analysis/symbols.txt`: function
  starts that only run-time-built pointers reach (a prologue after a terminator), added as
  explicit translator entries so they are dispatchable without splitting the containing
  symbol. It is address metadata and belongs in the tree.
- `recomp.py` emits ~10,900 functions across 74 translation units into `build/gen*`.
  **Re-run it after any translator change** — generated C is not in the tree. Both build
  drivers pick the newest `build/gen*`; `GCN_GEN` overrides the choice.
- `build_android.py so` produces `build/android/libsuperslam.so`, exporting
  `ANativeActivity_onCreate` and `android_main`, linking only system libraries (libc++
  is static).
- The device-side (Termux/linker64) equivalent is `tools/build_host.py`; it exists for the
  author's phone sandbox, where binaries in app storage cannot be `execve`d. On a normal
  host use `build_android.py`.

## What is done, what is not

Done and verified:

- Translation produces 10,926 functions; the recompiled game compiles and links.
- The binary boots: it opens the RVZ, verifies `G2RE52`, loads the DOL and IPC boot info,
  runs recompiled guest code, reaches gameplay functions and runs the SDK context-save ISR.
- The phone frontend compiles and links with the NDK (see the `check` target above).
- `bctrl`/`blrl` call return sites are registered as resume points in `recomp.py`
  (`tools/test_ret_sites.py` covers it). Before that fix the boot stopped at
  `FATAL: call_indirect: no function at 80233268 (lr=80233268)`.
- `recomp/entries.txt` now covers 388 callable starts that only virtual calls reach
  (prologues, lone `blr`/`bctr` empty functions, bare `b` thunks), generated by
  `analysis/find_orphan_entries.py`. Before it, the intro movie stopped at
  `FATAL: call_indirect: no function at 80152780` and then `801527A8`.
- The early-boot memory corruption is **fixed** (2026-12-11): the runtime's software TLB
  for the page window had 4096 entries where the Gekko has 64, and this game remaps
  physical pages without ever executing `tlbie`, so stale translations served another
  page's data during a 1.2 MB module copy. With `TLB_ENTRIES` at 64 the copy is exact and
  the probe runs 175 s with no bad DSI; `docs/STATUS.md` has the evidence. `mem_slow_*`
  still routes addresses outside RAM through `vm_translate` instead of blindly masking
  them, so a bad pointer takes the game's DSI instead of a native segfault.

Not done — do not claim otherwise:

- **No playable game has been observed.** The retail RVZ boots past `boot_load` into the
  SDK's VI init (2026-12-08, from logcat) and the headless probe plays the logos and intro
  movie (2026-12-10), but the phone's own window has not been seen drawing a gameplay
  frame, and no input or audio behaviour has been checked in a match.
- The phone frontend **does run on a device** (2026-12-08): NativeActivity, the EGL
  window, GL ES 3.2, the shader cache and AAudio come up; the launcher's page draws, its
  rows hit-test, and its settings page reads and applies `settings.ini`. Untested on
  device: a settings row actually changing the picture (its write-back path), the touch
  pad, the match-only overlay rule, the text renderer's appearance, and anything the
  guest does after the SDK's VI init.
- An APK **is** produced and installed, as of 2026-12-08: `python3 tools/build_apk.py`
  links `android/AndroidManifest.xml` with `aapt2`, appends `lib/arm64-v8a/{libsuperslam.so,
  libc++_shared.so}` and signs with a local debug keystore through `apksigner` (v3 —
  `targetSdkVersion` 34 will not install a v1-only signature). `aapt2`, `apksigner` and
  a JDK are installed in this sandbox but deliberately not vendored; `zipalign` has no
  Termux package and is skipped, which is harmless with `extractNativeLibs="true"`.
  No Gradle project. Installing needs a shell uid: `pm install` refuses the APK under
  `/storage/emulated` (system_server cannot read the FUSE context), so copy it to
  `/data/local/tmp` first — reachable through Shizuku's `rish`. The storage grant for the
  picker is `appops set io.github.superslam.recomp MANAGE_EXTERNAL_STORAGE allow`; `pm
  grant` does not work for it (special app access, not a runtime permission).
- The launcher's Grant row **must** open
  `android.settings.MANAGE_APP_ALL_FILES_ACCESS_PERMISSION` with a `package:` URI, not the
  global `MANAGE_ALL_FILES_ACCESS_PERMISSION` list: the phone is a Samsung SM-S942U on
  Android 17 (API 37), and only the app-specific screen binds the toggle to this package.
  Android 13+ also sets `ACCESS_RESTRICTED_SETTINGS` to deny for a sideloaded APK, which
  greys that toggle until *App info > ⋮ > Allow restricted settings*; `on_focus` now says
  so when returning from Settings with the grant still off. Both are launcher-side only —
  the native picker cannot use SAF because the APK has no dex to receive an activity
  result.
- Three boot blockers were fixed on 2026-12-08, all diagnosed from logcat: GL was read
  before a context was current on its thread (`GL ES 0.0 too old`), the surface was bound
  on NativeActivity's thread instead of the drawing thread (this glue has no command
  queue), and an early `return 1` made `thread_main`'s `exit(0)` abort the still-running
  activity thread. See `docs/STATUS.md` before touching `phone_main.cpp`'s loops.
- Three more left the launcher invisible after that: no `eglSwapBuffers` in the launcher
  loop, `gx::render_init` leaving the EFB framebuffer bound so the page was drawn into the
  game's texture, and the overlay trusting the renderer's leftover blend/depth/scissor
  state. If the screen is ever black again, check those three first.
- The desktop CMake targets (`superslam_bench`, `runtime_check`) have never been built
  here; they also need SDL2/OpenGL and `-DGAME_ISO=`.

## Where things are

- `tools/prepare.py` — RVZ/DOL/FST reader and analysis driver.
- `tools/build_android.py` — NDK cross-build driver (`check`, `so`; `--api`, `--abi`,
  `--ndk`, `--jobs`, `-D` definitions).
- `tools/build_apk.py` — package `build/android/libsuperslam.so` into a signed APK
  (`aapt2 link`, native libs appended, `apksigner` v3). Needs `aapt2`, `apksigner`,
  a JDK and an `android.jar`; fetches only the platform jar, never game data.
- `tools/build_host.py` — on-device (Termux) build driver. Two changes since the
  handoff: `GEN` follows the newest `build/gen*` with generated sources (`GCN_GEN`
  overrides it for an A/B run), and zstd is linked as the static
  `build/zstd/libzstd.a` instead of `-lzstd`, because no Android device ships a public
  `libzstd.so.1` and an APK's native libraries must be named `lib*.so`. It needs
  `TERMUX_ROOT`, `GCN_RUN_DIR` and `CPATH` set in this sandbox — see README.
- `analysis/find_orphan_entries.py` — writes `recomp/entries.txt` (callable starts no
  static seed reaches: prologues, empty `blr`/`bctr` functions, `b` thunks); run by
  `tools/prepare.py`, safe to re-run alone.
- `analysis/extra_symbols.txt` — function starts to add to `analysis/symbols.txt` by hand,
  as `ADDR [name]` lines; `prepare.py` passes it to `find_functions.py` as its optional
  extra-starts file. It holds starts the static seeds cannot see, including functions the
  DOL linker left outside every text section (in a data gap), which the tool places and
  sizes itself.
- `tools/dis.py`, `tools/ctx.py`, `tools/rficount.py`, `tools/validate.py`,
  `tools/probe_map.c` — disassembly, OSContext decoding, rfi census, validation, fixed
  memory reservation probe.
- **`tools/dis.py` shadows the stdlib module `dis`** (it is `sys.path[0]` when a script
  in `tools/` runs), so any `tools/*.py` that reaches `import dis` — through Python
  3.14's `argparse` → `dataclasses` → `inspect` — dies with `AttributeError:
  COMPILER_FLAG_NAMES`. That is why `tools/build_android.py --help` fails here while
  `build_host.py` (no argparse) does not; `build_apk.py` drops its own directory from
  `sys.path` before importing argparse. Rename `dis.py` if more argparse tools appear.
- `recomp/recomp.py` — the translator; `recomp/` metadata files are read by it.
- `android/` — phone shell: `phone_main.cpp` (the frame loop), `launcher.cpp` (the
  pick-an-image screen; shares its list geometry between drawing and hit testing in
  `overlay.*`, and opens the system's All files access toggle through JNI because
  `hasCode="false"` rules out SAF's Activity picker); `vendor/gcn-recomp/android/` — the
  upstream headset shell (AAudio device is the only file reused).
- `docs/STATUS.md` — the long-form status, boot-failure analysis and build notes.
- `README.md` — user-facing overview and commands.

## Conventions

- `-Wall` with a small, deliberate warning suppression set in `tools/build_android.py`;
  do not widen it to hide real warnings.
- Fixed guest memory base is `0x2000000000` (`GCN_MEM_BASE`); API 29 / arm64-v8a are the
  project defaults.
- Keep analysis metadata in `analysis/` and `recomp/` as plain text, one address or
  `addr=name` pair per line; the translator and validator both parse them.
