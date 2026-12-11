// Headless boot probe: starts the guest exactly as a frontend does and reports, once a
// second, how far it has got. Where a frontend would sit on its loading screen because
// the guest never submits a frame, this prints the numbers that say which half is stuck:
// the guest's own time, the VI's retrace count, the next timed event, and the frames the
// GX FIFO has finished. On timeout it dumps every guest thread's registers, so the
// address each host thread stopped at can be named with nm.
//
// Built by tools/build_host.py's `probe` target against the same objects the phone
// library is built from, so it needs no separate compile of the generated game code:
//
//   python3 tools/build_host.py probe
//   /system/bin/linker64 $GCN_RUN_DIR/probe_boot --seconds=25 --log=os,dvd,vi,thr game.iso
//
// Exit status: 0 the guest submitted frames, 2 it never did (a load that hangs), 3 a
// fatal error inside the guest. stderr carries everything interesting; stdout the
// heartbeats and the guest's own OSReport output.
#include "runtime.h"
#include "platform.h"
#include "gx/render.h"
#include "input_script.h"
#include "hw/pad.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

uint32_t boot_load(const char* iso_path);
void debug_dump_threads();
void crash_dump_install();

// Diagnostics the headers do not declare: the VI's retrace counter (hw/vi.cpp), the
// event queue's next due time and the back-edge clock (cpu.cpp).
namespace gx { extern std::atomic<uint32_t> g_frames_submitted; }
extern std::atomic<uint32_t> g_vi_retrace_count;
extern std::atomic<uint64_t> g_next_event_at;
extern volatile uint64_t g_vcount;

int main(int argc, char** argv) {
    std::string iso;
    std::string log_list = "os,hw,dvd,vi,si,exi,dsp,ai,thr";
    int seconds = 25;
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "--seconds=", 10)) seconds = atoi(argv[i] + 10);
        else if (!strncmp(argv[i], "--log=", 6)) log_list = argv[i] + 6;
        else if (argv[i][0] != '-') iso = argv[i];
    }
    if (iso.empty() || !plat_readable(iso.c_str())) {
        fprintf(stderr, "usage: probe_boot [--seconds=N] [--log=cat,cat] /path/to/game.iso\n");
        return 1;
    }
    setvbuf(stdout, nullptr, _IOLBF, 0);
    crash_dump_install();
    if (!log_list.empty() && !log_enable_list(log_list.c_str()))
        fprintf(stderr, "probe: unknown category in --log=%s (continuing with defaults)\n", log_list.c_str());

    mem_init();
    timing_init();
    input_script_init();
    // Diagnose, don't benchmark: run the guest's virtual time flat out so a stall shows
    // up in seconds, and keep a controller connected as every frontend does.
    clock_set_scale(0);

    fprintf(stderr, "probe: booting %s\n", iso.c_str());
    uint32_t entry = boot_load(iso.c_str());
    threads_start_boot(entry);
    fprintf(stderr, "probe: guest started at %08X\n", entry);

    // GCN_PRESS=<from>:<to>:<hex mask>[,<from>:<to>:<mask>...] holds those pad bits for
    // each window of wall seconds, as a tap on a frontend would. It is how the skip
    // button of a cutscene is found: aim it at a window where the movie is plainly
    // streaming and watch the DVD reads for the jump to the next file.
    struct Press { double from; double to; uint32_t mask; };
    Press presses[8]{};
    int press_count = 0;
    if (const char* spec = getenv("GCN_PRESS")) {
        const char* q = spec;
        while (*q && press_count < 8) {
            double a = 0, b = 0;
            unsigned long m = 0;
            if (sscanf(q, "%lf:%lf:%lx", &a, &b, &m) != 3) break;
            presses[press_count++] = {a, b, (uint32_t)m};
            q = strchr(q, ',');
            if (!q) break;
            q++;
        }
        if (!press_count)
            fprintf(stderr, "probe: GCN_PRESS wants from:to:hexmask, not \"%s\"\n", spec);
    }

    const auto t0 = std::chrono::steady_clock::now();
    uint32_t frames = 0, retraces = 0;
    bool ever_frames = false;
    const bool batchlog = getenv("GCN_BATCHLOG") != nullptr;
    for (;;) {
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (t >= seconds) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        // Drain whatever the guest finished, as a frontend would (bench_main does the same).
        while (auto b = gx::take_batch(0)) {
            if (batchlog) {
                int draws = 0, presents = 0, copies = 0;
                for (const gx::Cmd& c : b->cmds) {
                    if (c.type == gx::CmdType::Draw) draws++;
                    else if (c.type == gx::CmdType::Present) presents++;
                    else if (c.type == gx::CmdType::EfbCopy) copies++;
                }
                fprintf(stderr, "probe: %5.1fs  batch %zu cmds, draws %d presents %d copies %d\n",
                        t, b->cmds.size(), draws, presents, copies);
            }
            b.reset();
        }
        PadState p{};
        p.connected = true;
        input_script_apply(p);
        for (int i = 0; i < press_count; i++) {
            if (t < presses[i].from || t >= presses[i].to) continue;
            if (!(p.buttons & presses[i].mask)) {
                fprintf(stderr, "probe: %5.1fs  holding pad %04X\n", t, presses[i].mask);
                p.buttons |= presses[i].mask;
            }
        }
        pad_set_state(0, p);

        const uint32_t f = gx::g_frames_submitted.load();
        const uint32_t r = g_vi_retrace_count.load();
        if (f != frames || r != retraces) {
            ever_frames = ever_frames || f > frames;
            fprintf(stderr, "probe: %5.1fs  frames %u  retraces %u  edges %.1fM  next event in %.3f s\n",
                    t, f, r, (double)g_vcount / 1e6,
                    g_next_event_at.load() == UINT64_MAX ? -1.0
                        : (double)(int64_t)(g_next_event_at.load() - now_ticks()) / TB_FREQ);
            frames = f;
            retraces = r;
        }
    }

    fprintf(stderr, "probe: timeout after %ds: %u frames submitted, %u VI retraces\n",
            seconds, gx::g_frames_submitted.load(), g_vi_retrace_count.load());
    if (!ever_frames && gx::g_frames_submitted.load() == 0) {
        fprintf(stderr, "probe: the guest never submitted a frame; dumping its threads\n");
        debug_dump_threads();
        fflush(nullptr);
        plat_exit_now(2);
    }
    // Leave without running static destructors: the guest's host threads and the detached
    // GX front end are still running, and tearing their globals down under them makes
    // bionic's FORTIFY report a lock on a destroyed mutex after a perfectly good run --
    // the same line that looked like a crash in earlier logcat. _exit also makes the
    // probe's status the guest's, not a destructor's.
    fflush(nullptr);
    plat_exit_now(gx::g_frames_submitted.load() ? 0 : 2);
}
