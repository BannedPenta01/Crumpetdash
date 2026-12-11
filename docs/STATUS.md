# SuperSlam recompilation status

## Verified

- Input: the user's `DreamWorks Shrek - SuperSlam (USA).rvz`, disc ID **G2RE52**, title
  `Shrek SuperSlam`. The uncompressed image size is 1,459,978,240 bytes.
- `main.dol` is at disc offset `0x20300`, is 4,132,160 bytes, and has SHA-1
  `635ca20e373084001c17f305e7cec10de19d7514`.
- The disc has no standalone REL modules in its 21-entry file table.
- `tools/prepare.py` performs random-access RVZ reads, extracts the exact DOL, writes disc
  metadata, and runs the two analysis passes. `tools/test_prepare.py` covers FST parsing.
- The Gekko-to-C translation produces 10,926 functions across 74 translation units, plus
  the 250 explicit entries in `recomp/entries.txt` (see "The orphan-function crash" below).
- **The recompiled game builds and links on this Android device**, with no host PC: all
  ~964,000 generated C lines plus the runtime compile to 189 objects and a 37 MB AArch64
  executable. `tools/build_host.py` is the build driver; see "Build" below for the three
  sandbox properties it works around.
- **The binary boots the game.** It opens the RVZ, verifies `G2RE52`, loads the DOL and
  IPC boot info, and executes recompiled guest code: it reaches real gameplay functions,
  takes an interrupt, and runs the SDK's context-save ISR through its quarter-megabyte
  register spill.
- **The phone frontend compiles and links.** `tools/build_android.py check` builds the
  runtime core, the GL ES renderer, the AAudio device and all of `android/` with the
  Android NDK and links them into a shared library, with `tools/android_game_stub.c` in
  place of the recompiled game, so this needs no disc image and no device. The result
  exports `ANativeActivity_onCreate` and `android_main`, and its only dependencies are
  system libraries (`libEGL`, `libGLESv3`, `libandroid`, `liblog`, `libaaudio`, `libz`,
  `libm`, `libdl`, `libc`); libc++ is static, so there is no `libc++_shared.so` to ship.

## The last boot failure, and its fix

The last confirmed boot failure was:

```
FATAL: call_indirect: no function at 80233268 (lr=80233268)
```

`80233268` is the instruction after a call that an interrupt interrupted, inside
`fn_80233224`: the address `OSLoadContext` resumes at. The dispatch had no way into it,
and the reason was the translator's list of call sites.

`bctrl` was not in it. The recompiler emits an indirect call as
`uint32_t t = c->ctr; c->lr = pc + 4; call_fn(c, t);` — exactly as a `bl` sets LR — so the
instruction after a `bctrl` is a return address the SDK stops a thread at and resumes
from. Both scans in `recomp/recomp.py` that register call-return sites listed only `b`,
`bc` and `blr`, so every virtual call's return site was undispatchable, and that is what
`80233268` was. Both lists now include `bctr` (which `blrl` with its link bit also
decodes to), and `tools/test_ret_sites.py` is a synthetic-DOL regression test for it: it
builds a two-function DOL with a `bl` and a `bctrl` and fails if either return site is
not a resume point. It passes.

Whether that was the whole of it has been observed once, on 2026-12-08: the retail RVZ
booted through this point and into the SDK's OS init (see "Not yet achieved" below), so
`80233268` is no longer a stopping point. Rendering, audio and input behaviour have still
not been seen.

### Translator changes made for resume points

- Every instruction of a function that contains `rfi` is a dispatch-table entry, with the
  matching `L_` label. The SDK's context save is an `rfi` to an interior address of the
  restore routine, which must be callable. There are 17 such functions here
  (`tools/rficount.py` counts them), so the cost is small.

- Every call's return site is an interior entry of the function that contains it: a case
  in that function's dispatcher, not a wrapper and not a table slot. Registering every
  return site as a full entry instead was measured at 46,656 entries and rejected — it
  triples translation for what the interior dispatcher covers at a fraction of the cost.
  Indirect calls (`bctrl`, `blrl`) are included as of the fix above.

## The orphan-function crash, and its fix (2026-12-10)

The first boot that got past the logos stopped in the intro movie with:

```
FATAL: call_indirect: no function at 80152780 (lr=80170694)
```

`80152780` is a real function start — `stwu r1,-8(r1)`, a small virtual-destructor-style
helper — but it is called only through a pointer the game builds at run time, so nothing
named it: no `bl`, no code pointer in data, no `lis`/`addi` pair. `find_functions.py` folded
it into `fn_80152658` (it begins right after that function's `blr` at `8015277C`); its gap
pass could not split it because another path in the containing function reaches past it.

The translator already has `recomp/entries.txt` for exactly this case (an explicit entry
that becomes a case in the containing function's dispatcher, plus a wrapper and a table
slot). `analysis/find_orphan_entries.py` now regenerates it from the final symbols, for
three shapes directly after a terminator that are not already function starts: a
`stwu`/`stdu r1,-N(r1)` or `mflr r0; stw r0,4(r1)` prologue, a lone `blr`/`bctr` (an
empty virtual function), and a bare unconditional `b` (a tail thunk). That finds **388**
entries, not just `80152780`: the intro next stopped at `801527A8` (an empty virtual
destructor called from `801706D4`), and the entries after it cover the same shapes.
`tools/prepare.py` runs the pass after `find_functions.py`/`find_sdk.py`.

The rebuilt probe (`--seconds=200`, retail RVZ) passes `80152780`, plays through the
publisher logos and into the intro movie, submits 1475 frames and exits with no fatal error. The probe now ends with `_exit` instead
of returning from `main`: the detached GX front end and guest threads are still running, and
running static destructors under them made bionic's FORTIFY print `pthread_mutex_lock called
on a destroyed mutex` after an otherwise clean run — the same line earlier logs had made
look like a crash.

## Not yet achieved

**The phone app has not yet been observed in gameplay.** Translation, native compilation,
APK packaging, a real device run, and now a headless run that submits frames all succeed;
what is still missing is seeing the phone's own window draw the game. The TLB fix below is
in a fresh APK, but no device run has been made since it was built.

## The early-boot heap/image corruption (fixed, 2026-12-11)

After the entry-table fix the intro was no longer where it stopped. The next failure was
in the game's own memory management, about 11-26 s into a phone run, and the probe
reached it too:

- A large copy (about 1.2 MB) moves data from main RAM into the page-mapped window at
  0x7E000000, over structures that live code then reads. The allocator walked a free
  list whose block contains text-like data (`vel`, 0xCDCDCDCD fill) and loaded from
  addresses such as `FD616000`, `76656C1E`, `BD656390` and `7C6802A6` - none mapped.
- The DSI handler for the window pages in ~500 pages first; only a fault outside its
  ARAM range sent it down the path that assumes r3 is an OSContext, where it faulted and
  recursed until the host stack died. That recursion, not the original pointer, is what
  killed the app.
- `mem_slow_*` no longer masks any address into the 24 MB host reservation: an address
  outside RAM and the locked cache goes through `vm_translate`, so it either maps or
  takes the game's DSI (this is what turned the native segfault into the recursion).

**Root cause: the runtime's software TLB was far larger than the 750's.** `vm_translate`
kept 4096 translations of the page window; the real Gekko TLB has 64 entries. This game's
OS remaps physical pages between guest pages and never executes `tlbie` (there are nine
tlbie instructions in the whole DOL and none runs), leaning on the hardware TLB being
small enough to forget the old translation. With 4096 entries the stale translation
survives, and a later access is served from a physical page that now belongs to another
guest page.

How it was pinned down:

- Instrumenting the loader's `memcpy` (`801CEBFC`) and comparing source and destination
  inside the guest after each copy: every small copy was exact, but the 1.17 MB module
  copy into the window differed in ~30% of its words (88762-109751, varying per run),
  and the source buffer did not change during the copy.
- Matching whole destination pages against source pages: the lost pages held another
  source page's data exactly, with a constant lag (39 and 78 pages) - the signature of
  physical pages being reused behind stale translations, not of a bad copy loop.
- `GCN_MMU_TRACE=1` (new, in `mmu.cpp`) logs the window's TLB traffic and checks each hit
  against the page table: the same physical page was mapped to several guest pages while
  old TLB entries stayed, and no `tlbie` ran at all.

With `TLB_ENTRIES` at the 750's 64 the big copy is exact (`diffs=0`) and the probe runs
its full 175 s without a bad DSI (about 1000-1200 frames, three runs). The DSI-side
hardening above stays: it is what turns a future bad pointer into the game's own fault
instead of a host segfault.

The phone build writes every runtime log line plus a per-second heartbeat, batch shapes
and a guest register dump to `Android/media/io.github.superslam.recomp/superslam.log`,
so a device run can be read back from this sandbox without adb.

- **The guest freezes in the background (2026-12-11).** `g_app_paused` (set from
  APP_CMD_PAUSE/LOST_FOCUS, cleared on focus gain/window init) gates both frame
  loops in phone_main.cpp: while set, the frontend only pumps the looper (50 ms)
  and feeds the watchdog -- no batch executes, nothing presents. Guest threads
  then block on the GX drain, virtual time stands still with them, and the game
  resumes mid-frame on return instead of running unseen and draining the battery
  (audio suspended and screen released by the previous entry on top of this).
  The cheat poller also idles while paused.

- **No audio leak in the background; screen stays awake only in the foreground
  (2026-12-11).** On focus loss the AAudio stream is request-paused and an atomic
  gate in the data callback feeds silence (`audio_set_suspended` in audio_aaudio.cpp,
  driven from APP_CMD_PAUSE/LOST_FOCUS and TERM_WINDOW) -- belt and braces, so even
  a stream restarted by the error path while suspended cannot leak game audio into
  another app; focus gain resumes both. The window flag FLAG_KEEP_SCREEN_ON
  (`set_keep_screen_on` in phone_main.cpp) is set on window bind and focus gain and
  cleared on pause/loss/term, so the display sleeps on its own once the app is
  behind another app or closed, with no wake-lock permission needed.

- **Stage-module crashes fixed by a PPC interpreter fallback; audio crackle reduced
  at the source (2026-12-11).** Happy Birthday Mongo and Kung Fu Dojo load PPC code
  modules into RAM at 0x8105xxxx and call into them (`FATAL: call_indirect: no
  function at 8105BBFC (lr=80302554)`); this build has no extracted modules
  (`g_recomp_modules = 0`), so dispatch fatals. `call_indirect` now falls back to
  `interp_call` (`vendor/gcn-recomp/runtime/interp.cpp`): a PowerPC interpreter
  mirroring `ppc.py` semantics instruction for instruction (CR/XER/FPRF, paired
  singles, the hle_* machine helpers), executing the module bytes where they lie
  and delegating branches/calls into recompiled functions back through
  call_indirect. Returns are tracked on a local stack (external calls may clobber
  LR); a 100M-instruction budget turns a wild pointer into a named fatal with the
  entry and pc. On audio: the log showed healthy ring/AX stats but recurring
  `[aid]` DMA-replay streaks, whose hard-silence substitution crackled at the
  edges. The DMA now first gives a late guest up to six rechecks (an eighth of a
  block apart) to queue its next buffer before starting a would-be repeat, and
  concealed repeats crossfade at the loop point and fade out, with the next real
  block faded in; streak lengths are logged. The mixer's 32->48 kHz linear
  interpolation became a 16-tap Blackman windowed-sinc (linear fallback when the
  ring is shallow), and the DTK path interpolates instead of sample-and-holding.
  The 440 Hz host test still measures 440 Hz at both AI rates.

- **Settings credits, immersive bars, remembered folder, music pause, and a Cheats
  page (2026-12-11).** The settings page foot now credits BannedPenta01 AKA Jan Michael
  (with a hand-drawn Puerto Rican flag, since the serif bakes ASCII only) and states
  the frontend was made with an AI agent entirely on a phone. The window runs in
  sticky-immersive mode (`hide_system_bars` in phone_main.cpp, re-applied on window
  bind and focus gain), so the status and three-button bars hide until swiped back.
  The image list's folder persists as `launcher.directory` in settings.ini and is
  restored on launch (validated as a directory first); the menu music pauses on
  background and resumes on return (`pause_music`/`resume_music`, driven from
  APP_CMD_PAUSE/GAINED_FOCUS) instead of playing unseen. Settings gained a **Cheats**
  page (`android/cheats.h`) holding the G2RE52 codes that can work in a recompilation,
  from the ShrekBoards/Dolphin set: Unlock Everything and Debug Camera are memory
  writes held by a poller in phone_main.cpp (`mem_w32` four times a second, since the
  game clears the word while booting); the competitive Disable Items / Triggers /
  Spitters codes nop out single `bl` instructions, which in translated C becomes a
  runtime skip at the callee's ENTER when LR is exactly the patched return site
  (`cheat_skip_call` in cpu.cpp, ids in recomp.h). Instruction-patch codes with no
  recompilation equivalent (stage replacements, Force PAL60, the 16:9 poke this
  frontend already does as a setting) are not listed rather than shown as dead
  toggles. Toggles persist as `[cheats]` keys in settings.ini.

- **NET panel: the overlap fixed, bigger targets, press feedback, BACK (2026-12-11).**
  A phone screenshot showed the hint line drawn across the HOST/JOIN row and Main-page
  buttons under Join-page status text. Both were anchoring mistakes: the hint was placed
  relative to the bottom button's y (which is the row *above* it on the main page), and
  reopening the panel forced the main page while a browse/host session -- and its status
  strings -- carried on. The hint now sits under the status lines on every page, status
  updates only speak for the page being shown, reopening returns to the page that was
  left, and Host/Join gained a BACK button that returns to the main page without ending
  the session. The panel and buttons grew (880x640 panel, 76 px buttons, 64 px close,
  larger NET plate), and the control under the finger now inverts on touch-down/move
  before lifting, so taps visibly land; actions still fire on touch-down. Host tests
  cover the new geometry (disjoint bottom-row halves, room rows clear of it) and page
  preservation. `.gitignore` now also excludes the root guest-RAM dumps, archives,
  packaged binaries and `saves/`, ahead of publishing the tree.

- **Audio freak-outs while moving: DMA replays silenced instead of buzzed; music at
  50% (2026-12-11).** The diagnostics added the round before earned their keep: a phone
  run logged the AX 2004+ layout, peaks of 10-21k with **zero clipped samples**, and a
  ring that underran once in the whole session at a steady ~110 ms fill -- so the
  freak-out was neither clipping nor the buffer running dry. What remains is the path
  the AI DMA code had documented but left open: when the guest does not queue a new
  buffer in time (it gets heavier exactly while the character is moving, on either
  stick), the DMA delivers the previous block again, and replaying a 5 ms frame many
  times a second is a loud buzz. A block whose address and content are byte-identical
  to the previous delivery, in a block where the guest wrote no new address, is now
  delivered as silence and counted (`[aid] guest did not queue...` in the log); a guest
  that refills the same buffer with new content, or re-queues the address, is
  unaffected. The log now also carries unknown AX commands (they were behind a disabled
  log category, and an aborted command list is how a stale frame happens), AAudio
  callback gaps over 50 ms, and the stream watcher lines (xruns/state) that previously
  went only to logcat. The launcher's menu music is now at 50% volume. If the freak-out
  still happens, the log will say which of the three it was; if it was the replay, the
  sound will have dropped out briefly instead of screeching.

- **Touch C-stick and analog L/R now reach the game; triggers and the app's name
  (2026-12-11).** The frame's pad merge copied only buttons and the main stick from the
  touch pad, so the secondary stick and the shoulder pressure were computed and then
  dropped -- the C-stick did nothing and L/R were digital-only. The merge is now one
  helper, `merge_touch_pad` in `touch_input.h`, which carries every field (buttons,
  both sticks, both triggers), and a host test feeds a touch pad through it. A held
  shoulder plate also sets the full analog value (255), not just its button bit, since
  games read L/R pressure for shielding. On a physical controller, a trigger axis that
  rests at -1 (the raw -1..1 range) is shifted to 0..1 instead of losing its first half,
  and the BRAKE/GAS fallback is per trigger rather than only when both primary axes are
  zero -- the old rule killed the second trigger as soon as the first moved. The L2/R2
  click also sets PAD_L/PAD_R, and an analog trigger past ~78% sets the same bits, as
  the real pad's end-of-travel click does. Separately, the launcher's menu music
  (`ui.mp3` through MediaPlayer) now plays at 70% volume, and the app's display name is
  **Crumpetdash** (after the game's crumpet-dash technique) in the manifest and the
  permission hints; the package id stays `io.github.superslam.recomp` so the installed
  app's storage grant is not lost.

- **A stage that crashed on load: a function the linker left in a data gap (2026-12-11).**
  The phone log of a run ended with `FATAL: call_indirect: no function at 800034A0
  (lr=80196EFC)`. `800034A0` is real code -- a small packing routine, `mflr r0` ...
  `blr` -- that the DOL's linker placed in the 0x80-byte data gap between `.init` and
  `.text` (the section table has it as data: `800034A0-80003520`). `fn_80196ED0` builds
  its address and calls it indirectly, but no seed can place it: it is inside no text
  section, so `find_functions.py` never makes it a start, and `recomp.py`'s indirect
  target scan drops pointers that land outside a function. It is now listed by hand in
  `analysis/extra_symbols.txt` (`800034A0 fn_800034A0`), which `tools/prepare.py` passes
  to `find_functions.py` as its extra-starts file; that file's data-section entries are
  placed after the reachability passes, sized to the next start with the trailing zero
  padding trimmed (0x68 here). The translator then emits `fn_800034A0` and a table slot,
  so the indirect call dispatches. This was one stage-load crash; other stages may hit
  other unseen entries, and the fatal now names the address.

- **The pad gained a secondary (C) stick and a Z button, and NET became three pages
  (2026-12-11).** The C-stick is a small, faint ring between the main stick and the face
  panel, with its own captured pointer (the main stick keeps its own); it feeds
  `PadState.cstick_x/y`, which the game reads for rolls and camera. It shrinks to fit on
  narrow screens rather than overlapping the main stick, and it is drawn at less than
  half the pad's alpha so it does not crowd the controls. Z is a thin plate above L/R,
  feeding `PAD_Z`; a physical pad's extra face/stick-click buttons already map to it.
  The NET panel's **Host** now opens a room screen (the room stays open with this phone's
  IPv4 address and port shown, and a Stop Hosting button) and **Join** opens a browser:
  hosts broadcast room announcements on UDP 47811, the Join page lists up to four fresh
  rooms (2.5 s expiry), and tapping one sends it a directed probe. Quick Match is
  unchanged. Host tests cover the layout (no overlap with the stick or face buttons), two
  simultaneous stick pointers, Z press/release, room discovery, quick-match linking and
  input in both directions.

- **Audio: signed mixer volumes, an adaptive cushion, and always-on diagnostics
  (2026-12-11).** The AX mixer multiplied samples by the unsigned halfword of a 1.15
  volume; a ramp through zero goes negative, and that turned a quiet inverted tail into
  a full-scale positive burst at the end of every ramped-out voice (a buzz), so both the
  per-voice mixer and the buffer download now multiply by the signed value. The ring's
  cushion now grows by 20 ms after each underrun (up to 300 ms), so a phone whose guest
  stalls longer than the initial 100 ms settles at a cushion that rides it out instead of
  repeating short gaps; the resampler's pitch is unchanged (the 440 Hz host test still
  measures 440 at both AI rates). Since the app cannot set environment variables, the
  log now always carries the DSP ucode fingerprint and AX layout version, the AX peak and
  clipped-sample count every 10 s, and the ring fill/underrun/minimum every 15 s; those
  three lines are what will identify a remaining buzz (wrong ucode layout, clipping, or
  the buffer running dry) from the next phone log.

- **Touch is no longer swallowed by a keyboard or remote (2026-12-11).** Android's input
  source constants share their low class bits: `SOURCE_KEYBOARD` is `0x101` and
  `SOURCE_DPAD` is `0x201`, so the controller test `source & SOURCE_DPAD` is nonzero for a
  plain keyboard. The first key event therefore set a "controller" connected, and the
  once-a-second `InputManager` scan agreed, which hid the touch overlay and returned every
  touch unhandled for the whole run - cutscene taps included. Sources are now compared as
  whole values; only `GAMEPAD`/`JOYSTICK` count as a controller being present (a `DPAD`
  event still maps buttons), device `-1` (Android's synthetic virtual device) is skipped,
  and the first scan writes each device's source mask to the log so a false positive can
  be identified. The movie path now logs when a tap is accepted as a skip and when a no-GX
  cutscene is detected or cleared.

- **The app now has the supplied onion art as its launcher icon (2026-12-11).** Five
  area-averaged mipmaps (48, 72, 96, 144 and 192 px, `android/res/mipmap-*dpi/
  ic_launcher.png`) are compiled by `tools/build_apk.py` with `aapt2 compile` and linked
  into the APK; `AndroidManifest.xml` points `android:icon` at `@mipmap/ic_launcher`.
  This is the first resource in the package — until now the build linked only the binary
  manifest — so the packaging step now compiles `android/res` when it exists and stays
  unchanged when it does not.

- **Vertical stick inversion, controller-driven overlay hiding, and a NET button
  (2026-12-11).** `stick_from_touch` now reports the pad's vertical axis up-positive, as
  the runtime's own input map does (`input_map.cpp` builds `stick_y` as up minus down),
  and `MenuGesture` follows the same sign. Android's screen-like `AXIS_Y`/`AXIS_RY` are
  negated for the physical sticks, and the drawn ogre knob uses the corrected sign. A
  host test now checks that a thumb above the centre reads >200, below it <56, and that a
  menu drag follows the same direction. Separately, a gamepad is detected from its input
  events and from a once-a-second `InputManager` JNI poll (a native activity gets no
  device-removed callback): while one is attached the touch pad and menu hints are not
  drawn or sampled, and they return when the poll stops finding it. A held button is
  reset on removal so nothing sticks.

- **A NET plate is drawn in every in-game scene, and opens a LAN session (2026-12-11).**
  The plate sits top right, clear of the pad and shoulders, and is drawn after the pad and
  menu whether or not the touch overlay is up. Its panel offers **Quick Match** (one
  tap: search for two seconds, then host if nobody answers), **Host**, **Join** and
  **Leave**. Discovery uses one fixed UDP port, 47811: while searching, a phone both
  broadcasts a nonce from an ephemeral probe socket and listens on 47811, so two phones
  that tap Quick Match at the same moment still find each other (the lower nonce becomes
  the host) instead of both becoming hosts. A host answers the probe, the joiner keeps its
  probe socket, and the two then exchange `PadState` packets at about 30 Hz. The host's
  pad is player one on both phones, so it also drives both menus; the joining phone's pad
  is player two, and goes neutral while a menu is up so it cannot walk the list away from
  the host. The panel auto-closes on connect and the plate shows a green dot while linked.
  This is delay-based LAN sync, **not rollback**: rollback needs a full guest snapshot
  (CPU, RAM, MMU and hardware counters, OS threads) taken every frame plus a resimulation
  path for GX and audio, neither of which this runtime exposes. The protocol keeps a
  sequence number and a latest-input slot for a future implementation. Host tests link a
  host and a joiner in one process (manual Join, and two simultaneous Quick Matches) and
  check discovery, both roles, and both input directions. Packaged as an APK; not yet
  phone-tested, and both phones must begin from the same screen (the panel says so) for
  the simulations to stay together.

- **The touch pad was reworked for comfort, and physical controllers are supported
  (2026-12-11).** The face cluster no longer overlaps: it is a 2x2 arcade block of equal
  66 px bulbs spaced 2.45 radii apart (the old diamond put the rims on top of each other
  and crowded the gesture edge). A is bottom-right under a resting thumb, B bottom-left,
  Y/X on top; the stick keeps its bottom-left well with an eight-notch arcade gate around
  the rim, and Start moved to top centre below the status bar. The layout clears a 140 px
  side strip and an 80 px bottom strip so the system gesture areas cannot eat a press.
  `TouchPad` now captures the stick pointer on touch-down anywhere within 1.35 radii and
  holds it until that pointer lifts, so dragging to or past the rim is full, steady
  deflection rather than a release; the final 5% snaps to 127 so a parked thumb does not
  jitter. A second thumb can still press face buttons, and a stick pointer crossing a
  button does not fire it. Android key/motion events from `AINPUT_SOURCE_GAMEPAD`,
  `JOYSTICK` and `DPAD` are mapped (A/B/X/Y, L/R, Z/thumbr, Start/Menu, d-pad either as
  keycodes or `AXIS_HAT_X/Y`, left and right sticks, analog triggers) into a controller
  `PadState` merged with the touch pad each frame; a deflected controller stick wins over
  the touch stick, buttons OR together, and a lost focus/window resets the controller so
  no button sticks. The first controller event is logged once. A host test of the layout
  checks every rim stays on screen and clear of its neighbours, and that a stick pulled
  three radii out still reads 255. Built and packaged as an APK; not yet phone-tested.

- **Menu navigation by touch is implemented (2026-12-11, revised after the first phone
  trial).** When the pad is not up (menus, dialogs, loading screens) dragging up or down
  anywhere walks the list: `MenuGesture` in `touch_input.cpp` takes the vector from where
  the finger went down to where it is now, with a 1.5% dead zone and full deflection at
  9% of the short screen edge. Only the vertical travel steers: a slanted thumb does not
  push the list sideways. The same vertical drag also drives the d-pad up/down bits past
  a short deflection, for menus that read the d-pad rather than the stick. A touch that
  never leaves the dead zone is a tap, and **where it lands chooses the button**: the
  right side and the middle are A, the left 30% is B, and the strip across the top 16% is
  START, each held 180 ms so the guest's once-per-frame poll samples it.
  `overlay_draw_menu` draws the three zone badges and a "Drag up / down to move" plate
  while a menu is up; a drag shows an arrowed vertical track at its anchor. The pad is
  unchanged in a match. Over a movie the tap still skips rather than pressing a button.
  Built and packaged as an APK; this revision has not yet been tried on the phone.

- **The pad and the hints were being drawn into the game's EFB, not the window.** The
  renderer rebinds its offscreen framebuffer after the Present command, so the overlay
  drawn after `render_execute` landed in a texture. It was only visible during a CPU-XFB
  movie, where the blit leaves the window bound -- hence "the controls show for a moment
  in a cutscene and then are gone". `flush()` in `overlay.cpp` now binds framebuffer 0
  and sets the full-window viewport before every overlay draw, and clears a colour mask a
  depth-only draw may have left off. Not yet confirmed on the phone.

- **Audio played at two thirds speed (low pitch) and crackled.** The AI DMA was
  delivering 48 kHz (AICR.AIDFR = 0, confirmed by `GCN_CLOCKLOG`: 48000 frames per
  virtual second), but the mix in `audio.cpp` assumed a fixed 32 kHz source. The ring
  resampled 48k content at 32k, stretching it a fifth down, overflowed, and dropped
  blocks. The ring is now sized for 48k and the resampling step follows
  `ai_dma_sample_rate()`, so 32k and 48k streams both play at their own rate. A host test
  pushes one second of a 440 Hz tone through the mix at each rate and measures 440 Hz out
  of both (a 1 kHz tone at 32k measures 999 Hz), where the old fixed-rate step gave 110 Hz
  and 165 Hz.

- **Tap-to-skip intro movies and publisher logos is implemented.** The on-screen Shrek-themed
  touchpad is hidden and a tap on the screen injects a simultaneous press of PAD_A | PAD_X | PAD_START
  for ~300 ms when a cinematic is detected. The cinematic detection uses a frame-count
  approach: 2 consecutive frames with no GX batch submitted (~250 ms at 8 fps). This is fast
  enough for movies/intro but not so aggressive as to false-trigger on occasional missing
  batches during gameplay. The 300 ms press window gives the guest time to sample the pad once
  per frame and observe the skip request. Three skip-button candidates were identified from the
  DOL: A (0x0100), X (0x0400), and START (0x1000). The GCN_PRESS probe found that X (0x0400)
  arrives consistently at the DVD-read boundaries during publisher logos and the intro movie,
  so it is the primary target; A and START are also injected to cover any game state where X
  might not be sampled.

- The pad's look was restyled to the Shrek theme: the stick knob is an ogre head with
  trumpet ears and a tusked grin over a swamp-green well, and the face buttons are onion
  bulbs (`kOnionFace` in `overlay.cpp` switches them to royal crowns). It has been checked
  with an offscreen geometry render, not yet on the phone.

- **Boot past `boot_load` was reached on 2026-12-08.** With the 763 MB retail RVZ placed
  at the app's `game.iso` (the loader sniffs the RVZ magic, not the extension), logcat
  shows `disc G2RE52 "Shrek SuperSlam" dol@20300`, `entry 80003100`, `game started`, and
  the Dolphin SDK banner through VI init (`EXI`, `SI`, `OS`, `DVD`, `AR`, `VI`). The
  address that used to stop the boot (`80233268`) now appears only as handled page
  faults. The window stayed foreground for about 34 s, but that was before the DSI
  resume fix. The headless run on 2026-12-10 plays through the publisher logos and the
  intro movie for 200 s (1475 frames, no fatal error), so the phone needs a re-run with
  the rebuilt library.

- The phone frontend **runs on a device as of 2026-12-08**: NativeActivity, the EGL
  window, GL ES 3.2 on an Adreno 840, the shader cache, AAudio at 48 kHz and the image
  picker all come up, and the process survives pause/resume. The picker draws the book
  page, lists `/storage/emulated/0`, enters a directory, comes back through `..`, and
  its settings page draws the values it loaded from `settings.ini`. The disc now boots
  through boot_load (above), but the touch pad, the match-only overlay rule and the
  serif text renderer have still drawn nothing in the phone's window: the guest submits
  frames headlessly (2026-12-10), but that has not been seen on the phone's surface yet.

- **Three defects blocked the first run** (all fixed the same day, all found from logcat
  on the device rather than by reading):
  1. `gl_load_with()` ran before any context was current on its thread, so
     `glGetString(GL_VERSION)` returned null, glad returned 0 and `run()` exited with
     `GL ES 0.0 too old` before drawing a frame. The headset shell does
     `eglMakeCurrent` before `gl_load_with` (`vendor/gcn-recomp/android/egl_main.cpp`);
     only this path had the order backwards.
  2. The surface was made current on **the wrong thread**. This glue has no command
     queue like the NDK's — `onNativeWindowCreated` is delivered straight to
     NativeActivity's main thread — so `eglMakeCurrent` there left the app thread with
     no context. `phone_main.cpp` now defers to `pump()`/`sync_window()`, which bind the
     window on the thread that draws.
  3. An early `return 1` violated `thread_main`'s assumption that `android_main` only
     returns once the activity is gone: `exit(0)` then tore the process down under
     the assumption that the NDK's glue had already exited cleanly.

## Build

- `tools/build_host.py`: three sandbox targets: `so_core` (only the runtime core, no renderer
  or android objects), `so_phone` (phone frontend only, reuses core objects), and `probe`
  (headless boot). Phone objects under `android/` are compiled first, then `so_link` reuses
  them under `android/phone_main.cpp` and `android/touch_input.*`. The `GCN_PRESS` env var
  can be set as `from:to:hexmask[,from:to:hexmask...]` to inject pad holds during probe
  runs, which was used to find that PAD_X (0x0400) is the practical skip button during
  movies.

- `analysis/find_orphan_entries.py`: writes `recomp/entries.txt`, the explicit entry table
  for prologue-shaped starts that no `bl`, data pointer, materialised address or gap
  reaches. `tools/prepare.py` runs it after the two function passes; re-run it by hand if
  `analysis/symbols.txt` is edited without prepare. It writes addresses only.

- Both build drivers use the newest `build/gen*` that has generated sources, so a
  regenerated translation needs no edit; `GCN_GEN=/path/to/gen` selects one explicitly to
  compare builds.

- `tools/build_apk.py`: packages the built `libsuperslam.so` into a signed APK at
  `build/android/SuperSlam-recomp.apk`; copy it to `/storage/emulated/0/Download/` for
  installation. JDK 17, `aapt2`, and `apksigner` must be on PATH (or installed via
  `pkg install aapt2 apksigner openjdk-17`).

- Probe: `tools/probe_boot --seconds=N --log=cat,cat /path/to/game.iso` writes a second-by-
  second log. `GCN_PRESS=from:to:mask` injects pad holds during the run, so the DVD read
  pattern when the skip fires can be observed. The GCN_BATCHLOG=1 env var adds per-batch
  command counts, draws, presents, copies.

## Latest APK

- `/storage/emulated/0/Download/SuperSlam-recomp-1796915104.apk` (built 2026-12-10)
  carries the 250 explicit entry points, so the intro's virtual call at `80152780` is
  dispatchable, plus the tap-to-skip and no-GX-batch cinematic detection, and a fixed
  All files access flow (below). Install and open it on the phone; the interesting
  question is whether its own window now draws the logos/intro instead of aborting. No
  adb/Shizuku was used for the build, so device-side verification is still the user's
  step; Shizuku logcat can confirm it.

  The copy inside the APK is the same `libsuperslam.so` built for the 2026-12-10 headless
  probe: APK SHA-256 `ea2b19d5…f5450f2`, library SHA-256 `e64d785c…5f56d1`. It exports
  `fn_80152780`.

## All files access on Android 13+ (the "Grant" row)

The phone is a **Samsung SM-S942U, Android 17 (API 37)**. On Android 13 and later a
sideloaded APK — one installed from a file manager or a download rather than an app store
that uses the session installer — starts with the `ACCESS_RESTRICTED_SETTINGS` appop set
to *deny*. That greys out sensitive special-access toggles, All files access included, so
the launcher's row could open the right screen and still not change anything.

Two things were wrong and both are fixed in the launcher:

- It opened `android.settings.MANAGE_ALL_FILES_ACCESS_PERMISSION` (the global list) with a
  `package:` URI. The app-specific toggle is `android.settings.MANAGE_APP_ALL_FILES_ACCESS_PERMISSION`,
  and the global one is now only the fallback (without data) for ROMs that do not export
  the app screen.
- After returning from Settings with the grant still off, the launcher now says
  `Still off: App info > menu > Allow restricted settings` instead of leaving the old
  hint. That is the Android 13+ sideload gate, not a SuperSlam bug.

To grant it on this phone, either:

1. **Let the app open it**: tap *Grant all files access*. If the toggle is greyed, open
   *Settings > Apps > SuperSlam > ⋮ > Allow restricted settings*, confirm, then tap the
   app's row again and turn on *Allow access to manage all files*. (The ⋮ item sometimes
   only appears after the toggle has been tried once.)
2. **From Shizuku/adb**, bypass the gate entirely with
   `appops set io.github.superslam.recomp MANAGE_EXTERNAL_STORAGE allow`.
   `pm grant` is not the right call: All files access is a special app access (an appop),
   not a runtime permission.

Without any grant the launcher cannot list shared storage. The no-permission fallback is
to put the image where `phone_main.cpp` already looks before showing the launcher:
`Android/data/io.github.superslam.recomp/files/game.iso` (or `game.ciso`). A normal file
manager cannot write under `Android/data` on Android 11+, but `rish`/adb can.

## Debugging on Device with Shizuku

Since Shizuku is now running, the user can:

1. **Install the APK**: `/storage/emulated/0/Download/SuperSlam-recomp-1796915104.apk`

2. **Capture logcat during the logos phase**:
   ```
   adb logcat -s "superslam":*:S
   # or
   adb logcat -B | head -N  (to get buffer start)
   ```
   Look for these messages:
   - `"cinematic after N no-GX frames, skip eligible"` - confirms the frame-count detection fired
   - `"superslam: on_input"` - confirms touch events are being received
   - Any `"superslam: hide"` - confirms touchpad was hidden

3. **Test the skip**: During the Activision/DreamWorks logos (and the intro cinematic),
   tap anywhere on the screen. The logos should advance/jump to the next scene.

4. **Verify the pad is hidden**: The Shrek-themed touchpad should disappear once the logos
   start playing (no GX batches).

5. **Test in gameplay**: During an actual match, the touchpad should appear and work normally.
   Tapping during gameplay should not skip the match.

## Known DVD Read Patterns (from probe)

The headless probe shows the DVD read sequence during the logos/intro:

- `04C0B6ACC` (activisn - Activision logo) first appears at ~48.3s into the run
- `04E2E2080` (drmwrks - DreamWorks logo) appears at ~68.4s
- Subsequent reads at `04E2E2080`, `04E302080`, `04E322080`, etc. indicate the movie player
  is reading through the logo assets

The skip eligibility timer starts after 2 consecutive no-GX frames. If the tap is received
but the logos don't skip, check logcat for the above messages to understand what the game
is doing internally.
