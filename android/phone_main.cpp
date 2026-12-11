// The phone (2D screen, touch) Android frontend for the recompiled game.
//
// The headset build's frontend is openxr_main.cpp, which drives an immersive OpenXR
// session and a stereo swapchain. A phone has neither: it has a single 2D surface, a
// single EGL window, and a touchscreen. What both need from below -- the guest, the
// hardware, the GX pipeline, the real renderer -- is gcn_core and libsuperslam, so this
// file replaces only the shell: the window, the loop, the pad, the overlay and the
// lifecycle.
//
// The overlay is drawn by the frontend itself, on top of the game's finished frame, in
// a small shader; it is not part of the game's draw list, so nothing about the guest's
// rendering changes. In a match it is the touch pad; outside one it is the menu's three
// tap zones and its drag instruction, so a touch-only phone can drive both.
#include "runtime.h"
#include "platform.h"
#include "gx/render.h"
#include "gx/render_gl.h"
#include "gx/gl.h"
#include "gx/gl_msrtt.h"
#include "hw/pad.h"
#include "input_script.h"
#include "input_log.h"

#include "touch_input.h"
#include "ui_layout.h"
#include "overlay.h"
#include "launcher.h"
#include "netplay.h"

#include <android/log.h>
#include <android_native_app_glue.h>
#include <EGL/egl.h>
#include <dlfcn.h>
#include <jni.h>
#include <pthread.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define TAG "superslam"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

uint32_t boot_load(const char* iso_path);
bool audio_open();
void audio_set_suspended(bool suspended);  // audio_aaudio.cpp: silence while backgrounded
void debug_dump_threads();
void crash_dump_install();
extern std::atomic<uint32_t> g_vi_retrace_count;

namespace {

// GL proc resolver
static void* lib = [] {
    void* h = dlopen("libGLESv3.so", RTLD_NOW | RTLD_LOCAL);
    if (!h) h = dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
    return h;
}();

void* android_gl_proc(const char* name) {
    if (lib)
        if (void* p = dlsym(lib, name)) return p;
    return (void*)eglGetProcAddress(name);
}

// ---------------------------------------------------------------------------
// printf/fprintf to logcat: an app has no stdout. The same lines are mirrored to
// Android/media/<pkg>/superslam.log, which this build's developer can read back from
// another app (a diagnostic log the phone's owner can also open with any file manager).
// ---------------------------------------------------------------------------
FILE* g_diag_file = nullptr;
std::mutex g_diag_mutex;

void diag(const char* fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_diag_mutex);
    if (g_diag_file) {
        fprintf(g_diag_file, "[diag] %s\n", msg);
        fflush(g_diag_file);
    } else {
        fprintf(stderr, "[diag] %s\n", msg);
    }
}

// externalDataPath is <root>/Android/data/<pkg>/files; the matching media directory
// <root>/Android/media/<pkg> is writable with no permission at all, which is what makes
// this log reachable when the launcher's storage grant is not.
void diag_open(const std::string& ext_dir) {
    std::string base;
    const std::string marker = "/Android/data/";
    const size_t at = ext_dir.find(marker);
    if (at != std::string::npos) {
        std::string rest = ext_dir.substr(at + marker.size());
        const size_t slash = rest.find('/');
        if (slash != std::string::npos) rest.resize(slash);
        base = ext_dir.substr(0, at) + "/Android/media/" + rest;
    } else if (!ext_dir.empty()) {
        base = ext_dir;
    }
    if (base.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(base, ec);
    std::string path = base + "/superslam.log";
    g_diag_file = fopen(path.c_str(), "w");
    if (!g_diag_file) {
        // The media directory should always be writable; if it is not, the app's own
        // files directory still is (reachable over `rish` for whoever collects the log).
        path = ext_dir + "/superslam.log";
        g_diag_file = fopen(path.c_str(), "w");
    }
    if (!g_diag_file) return;
    setvbuf(g_diag_file, nullptr, _IOLBF, 0);
    fprintf(g_diag_file, "# SuperSlam diagnostic log\n");
    fflush(g_diag_file);
    diag("log file %s", path.c_str());
}

std::atomic<long long> g_loop_tick{0};
// The app is in the background (APP_CMD_PAUSE seen, not yet APP_CMD_GAINED_FOCUS):
// the frame loops freeze -- no batches executed or presented, so guest threads
// block on the GX drain instead of burning CPU, and virtual time stands still
// with them. Set in on_cmd, read at the top of both loops in run().
std::atomic<bool> g_app_paused{false};

// The drawing thread can block on the guest's baton (a stuck guest thread keeps it), and
// then nothing in the main loop runs to write a heartbeat. This thread ticks on its own
// and reports how old the loop's last tick is, dumping the guest threads if it stopped.
void* watchdog(void*) {
    auto last_dump = std::chrono::steady_clock::time_point{};
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(5));
        const auto now = std::chrono::steady_clock::now();
        const auto last = std::chrono::steady_clock::time_point(
            std::chrono::steady_clock::duration(g_loop_tick.load()));
        const double age = std::chrono::duration<double>(now - last).count();
        diag("watch: loop age %.1fs frames=%u retraces=%u", age,
             gx::g_frames_submitted.load(), g_vi_retrace_count.load());
        if (age > 20.0 && now - last_dump > std::chrono::seconds(60)) {
            last_dump = now;
            diag("watch: loop blocked for %.1fs; dumping guest threads", age);
            debug_dump_threads();
        }
    }
    return nullptr;
}

void* log_pump(void*) {
    int fds[2];
    if (pipe(fds) != 0) return nullptr;
    dup2(fds[1], STDOUT_FILENO);
    dup2(fds[1], STDERR_FILENO);
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    char buf[512];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof(buf) - 1)) > 0) {
        while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) n--;
        buf[n] = 0;
        __android_log_write(ANDROID_LOG_INFO, TAG, buf);
        std::lock_guard<std::mutex> lk(g_diag_mutex);
        if (g_diag_file) {
            fwrite(buf, 1, (size_t)n, g_diag_file);
            fputc('\n', g_diag_file);
            fflush(g_diag_file);
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Environment file, as the headset frontend has: an APK launched from the launcher has
// no shell environment, so KEY=VALUE lines in files/gcn_env.txt stand in for it.
// ---------------------------------------------------------------------------
void apply_env_file(const std::string& dir) {
    FILE* f = fopen((dir + "/gcn_env.txt").c_str(), "rb");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        std::string l(line);
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r' || l.back() == ' ')) l.pop_back();
        const size_t eq = l.find('=');
        if (l.empty() || l[0] == '#' || eq == std::string::npos || eq == 0) continue;
        setenv(l.substr(0, eq).c_str(), l.substr(eq + 1).c_str(), 1);
        LOGI("env: %s", l.c_str());
    }
    fclose(f);
}

}  // namespace

namespace {

android_app* g_app;
EGLDisplay g_dpy = EGL_NO_DISPLAY;
EGLSurface g_surf = EGL_NO_SURFACE;
EGLContext g_ctx = EGL_NO_CONTEXT;
EGLConfig g_cfg;
int g_w = 0, g_h = 0;
ANativeWindow* g_bound = nullptr;  // the window egl_window() has consumed
bool g_ready = false;      // the surface is current and the game has started
ui::TouchPad g_touch;
ui::MenuGesture g_menu;  // the whole-screen drag stick, used when the pad is not up
ui::SceneWatch g_scene;
Launcher g_launcher;  // the pick-an-image phase before the guest starts
ui::OverlayLayout g_layout;
std::chrono::steady_clock::time_point g_menu_press_until{};  // a tapped button's hold
uint16_t g_menu_press_mask = 0;  // A, B or START from the last tap
float g_menu_alpha = 0.0f;       // the menu controls' drawn opacity

// A physical controller -- an Xbox/XInput pad, a DualShock/DInput pad, or any HID
// gamepad -- arrives as Android key and motion events from a gamepad or joystick
// source. Its state is kept here and merged into the one pad the guest samples, so a
// controller and the touch overlay can both drive player one. Only channel 0 is fed;
// this is the single-player frontend.
PadState g_ext;
uint16_t g_ext_hat = 0;   // the d-pad when it arrives as AXIS_HAT_X/Y, not keycodes
bool g_ext_seen = false;  // a controller event has arrived
bool g_ext_logged = false;  // the first controller event has been reported
bool g_l2_down = false, g_r2_down = false;  // trigger buttons, which some pads send as keys

// Controller presence, for hiding the touch overlay. An event proves a controller is
// there; Android's input service is polled once a second to notice an unplug, because a
// native activity is never told about a device removal directly.
std::atomic<bool> g_pad_event{false};
bool g_controller_connected = false;
bool g_input_devices_logged = false;  // the input-device list is written to the log once
std::chrono::steady_clock::time_point g_controller_scan{};
std::chrono::steady_clock::time_point g_last_pad_event{};

// The NET session. Its button is drawn in every scene; it is the one control that does
// not go away with the touch pad.
ui::NetPlay g_net;

// Movies -- the publisher logos, the intro, the credits -- are drawn by the CPU into
// the framebuffer the VI scans out; the guest submits no GX frame while one plays. The
// pad is meaningless there and a tap should skip the scene, so the loop watches for
// that gap and on_input turns a tap into a short press of the skip buttons.
std::chrono::steady_clock::time_point g_last_gx_present{};
bool g_skip_scene = false;       // no GX frame for a while: a movie, or a load
bool g_skip_tapped = false;      // a tap arrived while one was showing
std::chrono::steady_clock::time_point g_skip_until{};
int g_no_gx_frames = 0;          // consecutive frames with no GX batch
bool g_seen_perspective = false; // have we seen a perspective (3D) frame? Once true, cinematic detection OFF forever

bool egl_setup() {
    g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(g_dpy, nullptr, nullptr)) return false;
    const EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 24,
        EGL_NONE,
    };
    EGLint n = 0;
    if (!eglChooseConfig(g_dpy, cfg_attr, &g_cfg, 1, &n) || n < 1) {
        LOGE("no ES3 window config");
        return false;
    }
    g_ctx = eglCreateContext(g_dpy, g_cfg, EGL_NO_CONTEXT,
                             (const EGLint[]){EGL_CONTEXT_MAJOR_VERSION, 3,
                                              EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE});
    if (g_ctx == EGL_NO_CONTEXT) return false;
    return true;
}

void egl_window(ANativeWindow* win) {
    if (g_surf != EGL_NO_SURFACE) {
        eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroySurface(g_dpy, g_surf);
        g_surf = EGL_NO_SURFACE;
    }
    if (!win) return;
    g_surf = eglCreateWindowSurface(g_dpy, g_cfg, win, nullptr);
    if (g_surf == EGL_NO_SURFACE) { LOGE("eglCreateWindowSurface failed"); return; }
    eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx);
    // Present at the display's own rate: the launcher redraws its page and the game's
    // frames are drawn once, so an unthrottled swap would burn the phone for nothing.
    eglSwapInterval(g_dpy, 1);
    eglQuerySurface(g_dpy, g_surf, EGL_WIDTH, &g_w);
    eglQuerySurface(g_dpy, g_surf, EGL_HEIGHT, &g_h);
    g_layout = ui::OverlayLayout::for_screen((float)g_w, (float)g_h);
    gx::render_set_window_size(g_w, g_h);
    LOGI("surface %dx%d", g_w, g_h);
}

// A context is only current on the thread that made it current, and this app draws on
// the thread android_main runs on. The glue has no command queue like the NDK's: it
// hands onNativeWindowCreated/Destroyed straight to NativeActivity's own thread, so
// calling egl_window() from the callback made the surface on the wrong thread and
// left glGetString() on this one reading a context that did not exist here -- which
// showed up as "GL ES 0.0 too old" a few microseconds later. The callback therefore
// only changes app->window; pump() applies it, here.
// Sticky immersive mode: the status bar and the three-button navigation bar hide,
// and a swipe from the edge brings them back for a few seconds, as they do in any
// fullscreen game. Re-applied on window bind and on focus gain (system dialogs and
// trips to Settings can bring the bars back). Legacy decor flags: no AndroidX in a
// dex-less APK, and they still work at targetSdk 34.
static void hide_system_bars(android_app* app) {
    if (!app || !app->activity || !app->activity->vm || !app->activity->clazz) return;
    JavaVM* vm = app->activity->vm;
    JNIEnv* env = nullptr;
    bool attached = false;
    if (vm->GetEnv((void**)&env, JNI_VERSION_1_6) != JNI_OK) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        attached = true;
    }
    auto clear = [&] {
        if (env->ExceptionCheck()) env->ExceptionClear();
    };
    jobject activity = app->activity->clazz;
    jclass act_cls = env->GetObjectClass(activity);
    clear();
    jmethodID get_window = act_cls ? env->GetMethodID(act_cls, "getWindow", "()Landroid/view/Window;") : nullptr;
    clear();
    jobject window = (act_cls && get_window) ? env->CallObjectMethod(activity, get_window) : nullptr;
    clear();
    jclass win_cls = window ? env->GetObjectClass(window) : nullptr;
    clear();
    jmethodID get_decor = win_cls ? env->GetMethodID(win_cls, "getDecorView", "()Landroid/view/View;") : nullptr;
    clear();
    jobject decor = (window && get_decor) ? env->CallObjectMethod(window, get_decor) : nullptr;
    clear();
    jclass view_cls = decor ? env->GetObjectClass(decor) : nullptr;
    clear();
    jmethodID set_vis = view_cls ? env->GetMethodID(view_cls, "setSystemUiVisibility", "(I)V") : nullptr;
    clear();
    if (decor && set_vis) {
        // IMMERSIVE_STICKY | LAYOUT_FULLSCREEN | LAYOUT_HIDE_NAVIGATION |
        // LAYOUT_STABLE | FULLSCREEN | HIDE_NAVIGATION
        const jint flags = 0x1000 | 0x400 | 0x200 | 0x100 | 0x4 | 0x2;
        env->CallVoidMethod(decor, set_vis, flags);
        clear();
    }
    if (view_cls) env->DeleteLocalRef(view_cls);
    if (decor) env->DeleteLocalRef(decor);
    if (win_cls) env->DeleteLocalRef(win_cls);
    if (window) env->DeleteLocalRef(window);
    if (act_cls) env->DeleteLocalRef(act_cls);
    if (attached) vm->DetachCurrentThread();
}

// Keep the screen on while the game window is up (FLAG_KEEP_SCREEN_ON on the
// activity window); released the moment the app leaves the foreground or the
// window goes away, so a backgrounded app never holds the display awake. No
// wake-lock permission is needed for the window flag. Same JNI walk as
// hide_system_bars above.
static void set_keep_screen_on(android_app* app, bool on) {
    if (!app || !app->activity || !app->activity->vm || !app->activity->clazz) return;
    JavaVM* vm = app->activity->vm;
    JNIEnv* env = nullptr;
    bool attached = false;
    if (vm->GetEnv((void**)&env, JNI_VERSION_1_6) != JNI_OK) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        attached = true;
    }
    auto clear = [&] {
        if (env->ExceptionCheck()) env->ExceptionClear();
    };
    jobject activity = app->activity->clazz;
    jclass act_cls = env->GetObjectClass(activity);
    clear();
    jmethodID get_window = act_cls ? env->GetMethodID(act_cls, "getWindow", "()Landroid/view/Window;") : nullptr;
    clear();
    jobject window = (act_cls && get_window) ? env->CallObjectMethod(activity, get_window) : nullptr;
    clear();
    jclass win_cls = window ? env->GetObjectClass(window) : nullptr;
    clear();
    jmethodID m = win_cls ? env->GetMethodID(win_cls, on ? "addFlags" : "clearFlags", "(I)V") : nullptr;
    clear();
    if (window && m) {
        env->CallVoidMethod(window, m, (jint)0x80);  // FLAG_KEEP_SCREEN_ON
        clear();
    }
    if (win_cls) env->DeleteLocalRef(win_cls);
    if (window) env->DeleteLocalRef(window);
    if (act_cls) env->DeleteLocalRef(act_cls);
    if (attached) vm->DetachCurrentThread();
}

void sync_window(android_app* app) {
    ANativeWindow* want = app->window;
    if (want == g_bound) return;
    if (!want) g_touch.release_all();  // the window is gone; no gesture survives it
    g_bound = want;
    egl_window(want);
    if (want) {
        hide_system_bars(app);
        set_keep_screen_on(app, true);
    }
}

// Drain this thread's looper, then apply whatever window change arrived with it.
bool pump(android_app* app, int timeout_ms) {
    int events;
    android_poll_source* src;
    while (ALooper_pollOnce(timeout_ms, nullptr, &events, (void**)&src) >= 0)
        if (src) src->process(app, src);
    sync_window(app);
    return !app->destroyRequested;
}

// ---------------------------------------------------------------------------
// Physical controller. Android normalises XInput, DInput and most Bluetooth pads to
// the same gamepad keycodes and joystick axes, so one mapping covers them. The D-pad
// may come either as keycodes or as AXIS_HAT_X/Y; both are merged.
// ---------------------------------------------------------------------------
static uint8_t pad_axis(float v) {
    const float dead = 0.18f;
    if (v > -dead && v < dead) return 0x80;
    if (v > 1.0f) v = 1.0f;
    if (v < -1.0f) v = -1.0f;
    const float n = (v - (v < 0 ? -dead : dead)) / (1.0f - dead);
    int q = (int)(128.0f + n * 127.0f + (n < 0 ? -0.5f : 0.5f));
    if (q < 0) q = 0; else if (q > 255) q = 255;
    return (uint8_t)q;
}

static uint8_t pad_trigger(float v) {
    if (v <= 0.0f) return 0;
    if (v >= 1.0f) return 255;
    return (uint8_t)(v * 255.0f + 0.5f);
}

// One trigger axis as 0..1. Android's gamepad profile says triggers are 0..1, but a pad
// that reports the raw range rests at -1; shift that convention to 0..1 so the first
// half of the travel is not dead (which is what made triggers feel unresponsive).
static float trigger_axis(float v) {
    if (v < 0.0f) v = (v + 1.0f) * 0.5f;
    return v > 1.0f ? 1.0f : v;
}

static uint16_t pad_key_mask(int32_t key) {
    switch (key) {
    case AKEYCODE_BUTTON_A:
    case AKEYCODE_DPAD_CENTER: return PAD_A;
    case AKEYCODE_BUTTON_B: return PAD_B;
    case AKEYCODE_BUTTON_X: return PAD_X;
    case AKEYCODE_BUTTON_Y: return PAD_Y;
    case AKEYCODE_BUTTON_L1: return PAD_L;
    case AKEYCODE_BUTTON_R1: return PAD_R;
    // The GameCube Z has no Xbox equivalent; the extra face/stick-click buttons are
    // where pads that have one usually put it.
    case AKEYCODE_BUTTON_Z:
    case AKEYCODE_BUTTON_C:
    case AKEYCODE_BUTTON_THUMBR: return PAD_Z;
    case AKEYCODE_BUTTON_START:
    case AKEYCODE_MENU: return PAD_START;
    case AKEYCODE_DPAD_UP: return PAD_UP;
    case AKEYCODE_DPAD_DOWN: return PAD_DOWN;
    case AKEYCODE_DPAD_LEFT: return PAD_LEFT;
    case AKEYCODE_DPAD_RIGHT: return PAD_RIGHT;
    default: return 0;
    }
}

static void ext_reset() {
    g_ext = PadState{};
    g_ext_hat = 0;
    g_ext_seen = false;
    g_l2_down = g_r2_down = false;
}

// Android's input sources are complete values that share their low class bits: a
// keyboard is 0x101 and AINPUT_SOURCE_DPAD is 0x201, so a plain `src & DPAD` test is
// nonzero for a keyboard. That made a key or a remote look like a gamepad: the overlay
// went away and every touch was swallowed with it. Compare the whole value instead (a
// device may report more than one source), and only count real pad/joystick sources as
// proof a controller is present.
static bool has_source(int32_t src, int32_t which) { return (src & which) == which; }
static bool is_pad_source(int32_t src) {
    return has_source(src, AINPUT_SOURCE_GAMEPAD) ||
           has_source(src, AINPUT_SOURCE_JOYSTICK);
}
static bool is_pad_event(int32_t src) {
    return is_pad_source(src) || has_source(src, AINPUT_SOURCE_DPAD);
}

// Ask Android's InputManager whether any gamepad or joystick is currently attached. A
// native activity gets key and motion events but no add/remove callback, so an
// occasional poll is what notices a controller going away. JNI is only touched from the
// frontend thread, once a second.
static bool scan_gamepads(android_app* app) {
    if (!app || !app->activity || !app->activity->vm) return false;
    JavaVM* vm = app->activity->vm;
    JNIEnv* env = nullptr;
    bool attached = false;
    if (vm->GetEnv((void**)&env, JNI_VERSION_1_6) != JNI_OK) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return false;
        attached = true;
    }

    bool found = false;
    jobject activity = app->activity->clazz;
    jclass ctx_cls = env->FindClass("android/content/Context");
    jfieldID svc_f = ctx_cls ? env->GetStaticFieldID(ctx_cls, "INPUT_SERVICE", "Ljava/lang/String;") : nullptr;
    jstring svc = svc_f ? (jstring)env->GetStaticObjectField(ctx_cls, svc_f) : nullptr;
    jclass act_cls = activity ? env->GetObjectClass(activity) : nullptr;
    jmethodID get_svc = act_cls ? env->GetMethodID(act_cls, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;") : nullptr;
    jobject im = (get_svc && svc) ? env->CallObjectMethod(activity, get_svc, svc) : nullptr;
    if (env->ExceptionCheck()) env->ExceptionClear();

    jclass im_cls = im ? env->GetObjectClass(im) : nullptr;
    jmethodID ids_m = im_cls ? env->GetMethodID(im_cls, "getInputDeviceIds", "()[I") : nullptr;
    jintArray ids = ids_m ? (jintArray)env->CallObjectMethod(im, ids_m) : nullptr;
    if (env->ExceptionCheck()) env->ExceptionClear();
    const jsize n = ids ? env->GetArrayLength(ids) : 0;
    jmethodID dev_m = im_cls ? env->GetMethodID(im_cls, "getInputDevice", "(I)Landroid/view/InputDevice;") : nullptr;
    jclass dev_cls = env->FindClass("android/view/InputDevice");
    jmethodID src_m = dev_cls ? env->GetMethodID(dev_cls, "getSources", "()I") : nullptr;
    jint* vals = n > 0 ? env->GetIntArrayElements(ids, nullptr) : nullptr;
    for (jsize i = 0; vals && i < n; i++) {
        if (vals[i] < 0) continue;  // Android's synthetic "Virtual" input device
        jobject dev = dev_m ? env->CallObjectMethod(im, dev_m, vals[i]) : nullptr;
        jint sources = 0;
        if (dev && src_m) sources = env->CallIntMethod(dev, src_m);
        if (!g_input_devices_logged)
            diag("input device %d sources %08X%s", (int)vals[i], (unsigned)sources,
                 is_pad_source(sources) ? " pad" : "");
        if (is_pad_source(sources)) found = true;
        if (env->ExceptionCheck()) env->ExceptionClear();
        if (dev) env->DeleteLocalRef(dev);
    }
    if (vals) g_input_devices_logged = true;
    if (vals) env->ReleaseIntArrayElements(ids, vals, JNI_ABORT);
    if (ids) env->DeleteLocalRef(ids);
    if (dev_cls) env->DeleteLocalRef(dev_cls);
    if (im_cls) env->DeleteLocalRef(im_cls);
    if (im) env->DeleteLocalRef(im);
    if (svc) env->DeleteLocalRef(svc);
    if (ctx_cls) env->DeleteLocalRef(ctx_cls);
    if (act_cls) env->DeleteLocalRef(act_cls);
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (attached) vm->DetachCurrentThread();
    return found;
}

static bool gamepad_key(AInputEvent* ev) {
    const int32_t key = AKeyEvent_getKeyCode(ev);
    if (key == AKEYCODE_BUTTON_L2 || key == AKEYCODE_BUTTON_R2) {
        const bool down = AKeyEvent_getAction(ev) == AKEY_EVENT_ACTION_DOWN;
        const uint16_t bit = key == AKEYCODE_BUTTON_L2 ? PAD_L : PAD_R;
        if (key == AKEYCODE_BUTTON_L2) g_l2_down = down;
        else g_r2_down = down;
        // The click at the end of a GameCube trigger is the L/R button itself, so a pad
        // that only has L2/R2 still presses it.
        if (down) g_ext.buttons |= bit;
        else g_ext.buttons &= (uint16_t)~bit;
        g_ext_seen = true;
        return true;
    }
    const uint16_t mask = pad_key_mask(key);
    if (!mask) return false;  // Back, volume and so on stay with the system
    const int32_t act = AKeyEvent_getAction(ev);
    if (act == AKEY_EVENT_ACTION_DOWN) {
        g_ext.buttons |= mask;
        g_ext_seen = true;
    } else if (act == AKEY_EVENT_ACTION_UP) {
        g_ext.buttons &= (uint16_t)~mask;
        g_ext_seen = true;
    }
    return true;
}

static bool gamepad_motion(AInputEvent* ev) {
    const int32_t act = AMotionEvent_getAction(ev) & AMOTION_EVENT_ACTION_MASK;
    if (act == AMOTION_EVENT_ACTION_CANCEL) {
        ext_reset();
        return true;
    }
    if (act == AMOTION_EVENT_ACTION_UP || act == AMOTION_EVENT_ACTION_OUTSIDE) {
        g_ext.stick_x = g_ext.stick_y = 0x80;
        g_ext.cstick_x = g_ext.cstick_y = 0x80;
        g_ext.trig_l = g_ext.trig_r = 0;
        g_ext_hat = 0;
        return true;
    }
    if (AMotionEvent_getPointerCount(ev) < 1) return true;

    g_ext.stick_x = pad_axis(AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_X, 0));
    // Android's joystick Y is screen-like (-1 up), while the pad's axis is up-positive.
    g_ext.stick_y = pad_axis(-AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_Y, 0));

    // The right stick is Z/RZ on Android's standard gamepad mapping; RX/RY are the
    // fallback on pads that report it there instead.
    float rx = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_Z, 0);
    float ry = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_RZ, 0);
    if (rx == 0.0f && ry == 0.0f) {
        rx = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_RX, 0);
        ry = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_RY, 0);
    }
    // Android's joystick Y is screen-like (-1 up), while the pad's axis is up-positive.
    g_ext.cstick_x = pad_axis(rx);
    g_ext.cstick_y = pad_axis(-ry);

    float lt = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_LTRIGGER, 0);
    float rt = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_RTRIGGER, 0);
    // Some pads put the triggers on the racing axes instead (BRAKE/GAS), and a pad can
    // report one trigger on each convention: take the stronger of the two per trigger.
    // The old fallback (both primary axes zero) made the second trigger dead as soon as
    // the first one moved.
    lt = std::max(trigger_axis(lt), trigger_axis(AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_BRAKE, 0)));
    rt = std::max(trigger_axis(rt), trigger_axis(AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_GAS, 0)));
    g_ext.trig_l = g_l2_down ? 255 : pad_trigger(lt);
    g_ext.trig_r = g_r2_down ? 255 : pad_trigger(rt);

    g_ext_hat = 0;
    const float hx = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_HAT_X, 0);
    const float hy = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_HAT_Y, 0);
    if (hx < -0.5f) g_ext_hat |= PAD_LEFT; else if (hx > 0.5f) g_ext_hat |= PAD_RIGHT;
    if (hy < -0.5f) g_ext_hat |= PAD_UP; else if (hy > 0.5f) g_ext_hat |= PAD_DOWN;

    g_ext_seen = true;
    return true;
}

// Merge the controller into the pad the guest is about to sample. Buttons OR together;
// a deflected stick wins over a touch stick (an idle stick is exactly centred); analog
// triggers take the stronger of the two.
static void merge_controller(PadState& p) {
    if (!g_ext_seen) return;
    p.buttons |= g_ext.buttons | g_ext_hat;
    if (g_ext.stick_x != 0x80 || g_ext.stick_y != 0x80) {
        p.stick_x = g_ext.stick_x;
        p.stick_y = g_ext.stick_y;
    }
    if (g_ext.cstick_x != 0x80 || g_ext.cstick_y != 0x80) {
        p.cstick_x = g_ext.cstick_x;
        p.cstick_y = g_ext.cstick_y;
    }
    if (g_ext.trig_l > p.trig_l) p.trig_l = g_ext.trig_l;
    if (g_ext.trig_r > p.trig_r) p.trig_r = g_ext.trig_r;
    // The analog trigger's click at the end of travel is the L/R button on the real
    // pad; a controller that reports only the analog axis still registers it.
    if (p.trig_l >= 200) p.buttons |= PAD_L;
    if (p.trig_r >= 200) p.buttons |= PAD_R;
}

// ---------------------------------------------------------------------------
// Touch: the overlay's controls when it is up and a match is running; anything else is
// the game's own business, and the pad stays centred so a tap never moves the character.
// ---------------------------------------------------------------------------
int32_t on_input(android_app* app, AInputEvent* ev) {
    (void)app;
    const int32_t type = AInputEvent_getType(ev);
    const int32_t src = AInputEvent_getSource(ev);
    const bool pad_src = is_pad_event(src);

    if (type == AINPUT_EVENT_TYPE_KEY) {
        if (pad_src) {
            if (is_pad_source(src)) g_pad_event.store(true, std::memory_order_relaxed);
            if (!g_ext_logged) {
                g_ext_logged = true;
                diag("controller: key source %08X device %d", src, AInputEvent_getDeviceId(ev));
            }
            return gamepad_key(ev) ? 1 : 0;
        }
        return 0;
    }
    if (type != AINPUT_EVENT_TYPE_MOTION) return 0;
    if (pad_src) {
        if (is_pad_source(src)) g_pad_event.store(true, std::memory_order_relaxed);
        if (!g_ext_logged) {
            g_ext_logged = true;
            diag("controller: motion source %08X device %d", src, AInputEvent_getDeviceId(ev));
        }
        return gamepad_motion(ev) ? 1 : 0;
    }
    if (src == AINPUT_SOURCE_MOUSE) return 0;

    // Before the guest starts the screen belongs to the launcher, which takes the touch
    // events outright; g_ready and the scene watch only mean anything once it is gone.
    if (g_launcher.active())
        return g_launcher.feed(ev, (float)g_w, (float)g_h) ? 1 : 0;

    if (!g_ready) return 0;

    const int32_t action = AMotionEvent_getAction(ev);
    const int32_t masked = action & AMOTION_EVENT_ACTION_MASK;

    // NET is the one control that is present in every scene. It is checked before the
    // pad and the menu so a tap on it can never also press a game button.
    {
        const int32_t nidx = (action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
                             AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
        const float nx = AMotionEvent_getX(ev, nidx), ny = AMotionEvent_getY(ev, nidx);
        if (g_net.is_open()) {
            const ui::NetPage page = g_net.page();
            const ui::NetPanelLayout N = ui::net_panel_for((float)g_w, (float)g_h, page);
            // Which control is under (x, y) on this page, in the pressed codes the
            // overlay draws: 1 Quick, 2 Host, 3 Join, 4 Leave, 5 Close, 6 Refresh,
            // 7 Back, 10+i a room row; 0 is panel background, -1 outside the panel.
            auto net_code = [&](float px, float py) -> int {
                if (ui::hit_rect(px, py, N.close)) return 5;
                if (page == ui::NetPage::Main) {
                    if (ui::hit_rect(px, py, N.quick)) return 1;
                    if (ui::hit_rect(px, py, N.host)) return 2;
                    if (ui::hit_rect(px, py, N.join)) return 3;
                    if (ui::hit_rect(px, py, N.leave_wide)) return 4;
                } else if (page == ui::NetPage::Host) {
                    if (ui::hit_rect(px, py, N.back)) return 7;
                    if (ui::hit_rect(px, py, N.leave)) return 4;
                } else {
                    for (int i = 0; i < ui::kNetRooms; i++)
                        if (ui::hit_rect(px, py, N.room[i])) return 10 + i;
                    if (ui::hit_rect(px, py, N.back)) return 7;
                    if (ui::hit_rect(px, py, N.refresh)) return 6;
                }
                return ui::hit_rect(px, py, N.panel) ? 0 : -1;
            };
            if (masked == AMOTION_EVENT_ACTION_DOWN || masked == AMOTION_EVENT_ACTION_POINTER_DOWN) {
                const int code = net_code(nx, ny);
                g_net.set_pressed(code > 0 ? code : 0);
                switch (code) {
                case 1: g_net.quick_match(); break;
                case 2: g_net.open_host_page(); break;
                case 3: g_net.open_join_page(); break;
                case 4: g_net.leave(); break;
                case 5: g_net.close_panel(); break;
                case 6: g_net.refresh_rooms(); break;
                case 7: g_net.show_main_page(); break;
                default:
                    if (code >= 10) g_net.select_room(code - 10);
                    else if (code < 0) g_net.close_panel();
                    break;
                }
            } else if (masked == AMOTION_EVENT_ACTION_MOVE) {
                const int code = net_code(nx, ny);
                g_net.set_pressed(code > 0 ? code : 0);
            } else if (masked == AMOTION_EVENT_ACTION_UP || masked == AMOTION_EVENT_ACTION_POINTER_UP ||
                       masked == AMOTION_EVENT_ACTION_CANCEL) {
                g_net.set_pressed(0);
            }
            return 1;  // the panel owns every touch while it is up
        }
        if (masked == AMOTION_EVENT_ACTION_DOWN && ui::hit_rect(nx, ny, g_layout.net)) {
            // The panel takes every touch from here; a finger that was on the stick must
            // not stay captured and steer the character underneath the panel.
            g_touch.release_all();
            g_menu.release_all();
            g_net.open_panel();
            return 1;
        }
    }

    // With a controller attached the touch pad is hidden, so a stray finger must not
    // steer a character that is being driven by the stick. NET was handled above.
    if (g_controller_connected) return 1;

    // No pad on screen means a menu, a movie, the publisher logos or the guest loading.
    // There the whole screen is one floating stick -- drag up or down anywhere to walk a
    // list -- and where a tap lands is the button: the right side (and the middle) is A,
    // the left column is B, the strip across the top is START. Over a movie the same
    // touch is the skip request instead. In gameplay the pad is up and the touch belongs
    // to it, so this cannot press A mid-fight.
    if (!g_scene.touchable()) {
        const int32_t idx = (action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
                            AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
        const int32_t id = AMotionEvent_getPointerId(ev, idx);
        const float x = AMotionEvent_getX(ev, idx), y = AMotionEvent_getY(ev, idx);
        switch (masked) {
        case AMOTION_EVENT_ACTION_DOWN:
        case AMOTION_EVENT_ACTION_POINTER_DOWN:
            g_menu.begin(id, x, y, (float)g_w, (float)g_h);
            if (g_skip_scene && masked == AMOTION_EVENT_ACTION_DOWN) {
                g_skip_tapped = true;
                diag("movie: tap accepted as skip at %.0f,%.0f", x, y);
            }
            break;
        case AMOTION_EVENT_ACTION_MOVE: {
            const int32_t count = AMotionEvent_getPointerCount(ev);
            for (int32_t i = 0; i < count; i++)
                g_menu.move(AMotionEvent_getPointerId(ev, i), AMotionEvent_getX(ev, i),
                            AMotionEvent_getY(ev, i));
            break;
        }
        case AMOTION_EVENT_ACTION_UP:
        case AMOTION_EVENT_ACTION_POINTER_UP: {
            // A tap's button is held long enough for the guest to sample it: at 8 fps a
            // frame is over 100 ms, so a one-frame press could fall between two polls.
            const uint16_t tap = g_menu.end(id);
            if (tap && !g_skip_scene) {
                g_menu_press_mask = tap;
                g_menu_press_until = std::chrono::steady_clock::now() +
                                     std::chrono::milliseconds(180);
            }
            break;
        }
        case AMOTION_EVENT_ACTION_CANCEL:
            g_menu.release_all();
            break;
        default:
            break;
        }
        return 1;
    }

    const int32_t idx = (action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
                        AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    const int32_t id = AMotionEvent_getPointerId(ev, idx);
    const float x = AMotionEvent_getX(ev, idx), y = AMotionEvent_getY(ev, idx);
    switch (masked) {
    case AMOTION_EVENT_ACTION_DOWN:
    case AMOTION_EVENT_ACTION_POINTER_DOWN:
        g_touch.begin(id, x, y, g_layout);
        break;
    case AMOTION_EVENT_ACTION_MOVE: {
        // Every pointer that moved; Android reports them all on the MOVE.
        const int32_t count = AMotionEvent_getPointerCount(ev);
        for (int32_t i = 0; i < count; i++)
            g_touch.move(AMotionEvent_getPointerId(ev, i), AMotionEvent_getX(ev, i),
                         AMotionEvent_getY(ev, i));
        break;
    }
    case AMOTION_EVENT_ACTION_UP:
    case AMOTION_EVENT_ACTION_POINTER_UP:
        g_touch.end(id);
        break;
    case AMOTION_EVENT_ACTION_CANCEL:
        g_touch.release_all();
        break;
    default:
        break;
    }
    return 1;  // the overlay took it
}

void on_cmd(android_app* app, int32_t cmd) {
    switch (cmd) {
    case APP_CMD_INIT_WINDOW:
        sync_window(app);
        g_app_paused.store(false, std::memory_order_relaxed);
        break;
    case APP_CMD_TERM_WINDOW:
        // Drop the EGL surface on the drawing thread before Android destroys the window.
        // Nothing may hold the screen or make sound past this point.
        set_keep_screen_on(app, false);
        audio_set_suspended(true);
        g_touch.release_all();
        g_menu.release_all();
        ext_reset();  // no held controller button may survive the window going away
        g_bound = nullptr;
        egl_window(nullptr);
        break;
    case APP_CMD_LOST_FOCUS:
    case APP_CMD_PAUSE:
        // A controller that was unplugged while its button was down would otherwise
        // leave that button held forever. The launcher's menu music pauses with the
        // app (it is only ever playing in the launcher) and resumes on return below;
        // the game's audio is suspended at the device so no sound leaks from the
        // background, and the screen is allowed to sleep.
        ext_reset();
        g_launcher.pause_music();
        audio_set_suspended(true);
        set_keep_screen_on(app, false);
        g_app_paused.store(true, std::memory_order_relaxed);
        break;
    case APP_CMD_GAINED_FOCUS:
        // Back from Settings, most likely having just granted the storage permission:
        // the launcher re-reads the directory it is showing. The bars may have come
        // back with the trip away; hide them (sticky) again. Sound and screen wake
        // come back with focus.
        hide_system_bars(app);
        set_keep_screen_on(app, true);
        audio_set_suspended(false);
        g_app_paused.store(false, std::memory_order_relaxed);
        g_launcher.on_focus();
        g_launcher.resume_music();
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// What one frame's batch says about the scene. A fight draws a world through a
// perspective projection; menus draw flat art, and a cutscene draws nothing at all.
// ---------------------------------------------------------------------------
ui::SceneWatch::Hint classify(const gx::Batch& b) {
    ui::SceneWatch::Hint h;
    for (const gx::Cmd& c : b.cmds) {
        if (c.type != gx::CmdType::Draw) continue;
        h.any_draws = true;
        if (c.state < b.states.size() && (int)b.states[c.state].proj[6] == 0) {
            h.perspective = true;
            break;
        }
    }
    return h;
}

// ---------------------------------------------------------------------------
int run(android_app* app) {
    g_app = app;
    app->onAppCmd = on_cmd;
    app->onInputEvent = on_input;

    // The NDK's glue prepares a looper on this thread before android_main runs; ours
    // prepares one in ANativeActivity_onCreate instead, which is NativeActivity's own
    // thread (that looper is app->looper, where the input queue gets attached). Every
    // ALooper_pollOnce below runs on this thread, so it needs one here or there is
    // nothing to wait on.
    ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);

    const std::string dir = app->activity->externalDataPath ? app->activity->externalDataPath : "";
    diag_open(dir);

    pthread_t t;
    pthread_create(&t, nullptr, log_pump, nullptr);
    pthread_detach(t);
    crash_dump_install();

    // The user's own image, in the app's files directory: game.iso or game.ciso.
    std::string iso = dir + "/game.iso";
    if (!plat_readable(iso.c_str())) iso = dir + "/game.ciso";

    if (!egl_setup()) { LOGE("EGL setup failed"); return 1; }

    // Wait for the window before anything reads GL. egl_setup deliberately makes no
    // context current -- there is no surface until the window is bound -- and
    // gl_load_with asks glGetString for GL_VERSION, which returns null without a
    // current context on *this* thread. pump() creates the surface here rather than
    // in the window callback, because that callback runs on NativeActivity's thread.
    while (!g_surf) {
        if (!pump(app, 20)) return 0;
    }

    int glver = gl_load_with(android_gl_proc);
    if (glver < GCN_GL_VERSION_MIN) { LOGE("GL ES %d.%d too old", glver / 10, glver % 10); return 1; }
    LOGI("GL %s / %s", (const char*)glGetString(GL_VERSION), (const char*)glGetString(GL_RENDERER));

    apply_env_file(dir);
    // The desktop frontend enables its per-IP categories from --log; a phone has no
    // command line, so the same list can arrive through gcn_env.txt as GCN_LOG=dvd,vi.
    if (const char* cats = getenv("GCN_LOG")) {
        if (log_enable_list(cats)) LOGI("env: log categories %s", cats);
        else LOGE("GCN_LOG: unknown category in %s", cats);
    } else {
        // Diagnostic build: the categories that say what the guest and the GX side are
        // doing, all mirrored into superslam.log beside the heartbeats.
        log_enable_list("os,dvd,vi,thr,gx");
    }
    mem_init();
    timing_init();
    input_script_init();

    static const std::string shader_cache = dir + "/shaders.bin";
    gx::render_set_shader_cache(shader_cache.c_str());
    gx::render_set_shader_cache_deferred(true);
    gx::render_init(1);

    // A missing image no longer ends the process here: the launcher below asks for one,
    // once there is a window to draw it in and the overlay to draw it with.
    static std::string save_dir = dir;
    if (!save_dir.empty()) g_save_dir = save_dir.c_str();

    if (!audio_open()) LOGE("audio unavailable; continuing without sound");

    // The window was waited for above, before GL was touched: size the renderer to it.
    if (g_surf) gx::render_set_window_size(g_w, g_h);
    if (!ui::overlay_init()) LOGE("overlay init failed; the pad will not be drawn");

    // The phone's settings screen writes settings.ini in this directory (the desktop
    // frontend's own format); apply what it holds now, before the guest exists, so a
    // game started from game.iso gets the same picture as one picked from the list.
    g_launcher.load_settings(dir);

    std::string initial_err;
    bool have_valid_iso = plat_readable(iso.c_str()) && Launcher::validate_image(iso, initial_err);
    if (!have_valid_iso) {
        if (!initial_err.empty()) {
            LOGE("default image %s invalid: %s", iso.c_str(), initial_err.c_str());
        } else {
            LOGI("no game image in %s; the launcher is asking for one", dir.c_str());
        }
        g_launcher.start(app, dir, initial_err);
        while (!g_launcher.done()) {
            if (g_app_paused.load(std::memory_order_relaxed)) {
                if (!pump(app, 50)) break;  // frozen in the background: just wait for focus
                continue;
            }
            if (!pump(app, 20)) break;
            if (!g_surf) continue;
            g_launcher.frame((float)g_w, (float)g_h);
            // The page is drawn into the back buffer; presenting it is this loop's job,
            // as it is the game loop's below. Without this the screen stays black.
            if (!eglSwapBuffers(g_dpy, g_surf))
                LOGE("launcher: eglSwapBuffers failed (0x%x)", (unsigned)eglGetError());
        }
        if (app->destroyRequested || g_launcher.image().empty()) {
            LOGI("launcher closed without an image");
            return 0;
        }
        iso = g_launcher.image();
    }

    if (g_surf) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_SCISSOR_TEST);
        glViewport(0, 0, (GLsizei)g_w, (GLsizei)g_h);
        ui::overlay_draw_loading((float)g_w, (float)g_h, "Shrek SuperSlam", 0.0f);
        eglSwapBuffers(g_dpy, g_surf);
    }

    diag("image %s (readable=%d)", iso.c_str(), plat_readable(iso.c_str()) ? 1 : 0);
    const auto boot_t0 = std::chrono::steady_clock::now();
    uint32_t entry = boot_load(iso.c_str());
    const auto boot_t1 = std::chrono::steady_clock::now();
    diag("boot_load -> %08X in %.1f ms", entry,
         std::chrono::duration<double, std::milli>(boot_t1 - boot_t0).count());
    threads_start_boot(entry);
    const auto boot_t2 = std::chrono::steady_clock::now();
    diag("threads_start_boot in %.1f ms", std::chrono::duration<double, std::milli>(boot_t2 - boot_t1).count());
    g_ready = true;
    LOGI("game started");
    // Memory-write cheats (Unlock Everything, Debug Camera): hold their values in
    // guest RAM. The game clears the word while it boots, so one poke at startup is
    // not enough; this thread writes the enabled ones four times a second for the
    // life of the process. SkipCall cheats need no thread: the runtime's ENTER
    // check (cheat_skip_call) reads their flags directly.
    {
        int nw = 0;
        for (int i = 0; i < ui::kNumCheats; i++)
            if (ui::kCheats[i].kind == ui::CheatKind::Write32 && g_launcher.cheat_on(i)) nw++;
        if (nw) diag("cheats: holding %d memory code(s)", nw);
        std::thread([] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                if (g_app_paused.load(std::memory_order_relaxed)) continue;  // frozen: wake less, do nothing
                for (int i = 0; i < ui::kNumCheats; i++) {
                    const ui::CheatDef& c = ui::kCheats[i];
                    if (c.kind == ui::CheatKind::Write32 && g_launcher.cheat_on(i))
                        mem_w32(c.addr, c.value);
                }
            }
        }).detach();
    }
    g_loop_tick.store(std::chrono::steady_clock::now().time_since_epoch().count());
    pthread_t tw;
    pthread_create(&tw, nullptr, watchdog, nullptr);
    pthread_detach(tw);

    // GCN_FRAMELOG=1: a line for the guest's first frame and every ten seconds after, so
    // a boot that "went quiet" in logcat can be told from one that stopped drawing.
    const bool frame_log = getenv("GCN_FRAMELOG") != nullptr;
    unsigned long long frames = 0;

    bool have_batch = false;
    auto last = std::chrono::steady_clock::now();
    g_last_gx_present = last;

    // Heartbeat: one line a second saying whether the guest, the GX FIFO and the GL side
    // are still moving. A picture that never changes but whose counters advance is a
    // renderer problem; frozen counters are a guest or thread problem.
    unsigned long long batches = 0, draws = 0, presents = 0, copies = 0;
    auto last_batch = last;
    auto last_beat = last;
    auto last_dump = last;
    long long last_shape = -1;
    bool logged_perspective = false;

    while (!app->destroyRequested) {
        if (g_app_paused.load(std::memory_order_relaxed)) {
            // Backgrounded: freeze. No batch is executed or presented, so guest
            // threads block on the GX drain and virtual time stands still with
            // them -- the game resumes mid-frame on return instead of running
            // unseen (and draining the battery). Keep pumping so focus gain is
            // seen, and keep the watchdog fed: this loop is alive, just idle.
            if (!pump(app, 50)) break;
            g_loop_tick.store(std::chrono::steady_clock::now().time_since_epoch().count());
            continue;
        }
        if (!pump(app, have_batch ? 0 : 4)) break;
        if (!g_surf) continue;

        const auto now = std::chrono::steady_clock::now();
        g_loop_tick.store(now.time_since_epoch().count());
        float dt = std::chrono::duration<float>(now - last).count();
        last = now;

        // A tap on a movie is a skip, held long enough for the guest to sample it (it
        // reads the pad once a frame, and at 8 fps a frame is over 100 ms): A, X and
        // START are all plausible skip buttons across the game's menus and its
        // pre-rendered player.
        if (g_skip_tapped) {
            g_skip_tapped = false;
            g_skip_until = now + std::chrono::milliseconds(300);
        }

        // A controller event proves a pad is attached; the InputManager poll notices one
        // being unplugged (a native activity gets no device-removed callback). While one
        // is attached the touch overlay is hidden, and comes back the moment it is gone.
        if (g_pad_event.exchange(false)) {
            g_controller_connected = true;
            g_last_pad_event = now;
        }
        if (now - g_controller_scan >= std::chrono::seconds(1)) {
            g_controller_scan = now;
            bool present = scan_gamepads(app);
            // If the JNI query fails on an unusual ROM, an event from the last couple of
            // seconds still keeps the pad hidden rather than flickering the overlay back.
            if (!present && now - g_last_pad_event < std::chrono::seconds(2)) present = true;
            if (present != g_controller_connected) {
                g_controller_connected = present;
                diag("controller %s; touch overlay %s", present ? "connected" : "disconnected",
                     present ? "hidden" : "shown");
                if (present) {
                    g_touch.release_all();
                    g_menu.release_all();
                } else {
                    ext_reset();  // a button held when the pad was pulled must not stick
                }
            }
        }

        // The pad: touch when it is up, the script (a replay) always, and a physical
        // controller merged in below. A controller takes over the pad, so the touch
        // controls are not sampled at all while one is attached.
        PadState p;
        p.connected = true;
        input_script_apply(p);
        if (!g_controller_connected && g_scene.touchable()) {
            PadState tp;
            g_touch.fill(tp, g_layout);
            ui::merge_touch_pad(p, tp);
        } else if (!g_controller_connected) {
            g_touch.release_all();
            g_menu.release_all();  // a gesture does not survive the match starting
            // Menus and loading screens: the floating stick, and the button a tap asked
            // for. The gesture's up/down also drives the d-pad, because some lists read
            // the d-pad rather than the stick.
            if (g_menu.down()) {
                g_menu.stick(&p.stick_x, &p.stick_y);
                const int dy = (int)p.stick_y - 128;
                if (dy > 48) p.buttons |= PAD_UP; else if (dy < -48) p.buttons |= PAD_DOWN;
            }
            if (g_menu_press_until > now) p.buttons |= g_menu_press_mask;
        } else {
            g_touch.release_all();
            g_menu.release_all();
        }
        // The physical controller has the last word on the sticks and contributes its
        // buttons to every mode, menus included.
        merge_controller(p);
        if (g_skip_until > now) p.buttons |= PAD_A | PAD_X | PAD_START;

        // NET: exchange pads with the other phone. The host's input is player one on both
        // phones (so it also drives both menus and keeps them on the same screen); the
        // joining phone's input is player two. Menus are the host's alone: the joiner's
        // pad goes neutral there, so a thumb on the joining phone cannot walk the list
        // out from under the host and leave the two simulations on different screens.
        // With no session, player two is unplugged.
        PadState joiner_pad = p;
        if (!g_scene.touchable() && !g_skip_scene) {
            joiner_pad = PadState{};
            joiner_pad.connected = true;
            joiner_pad.stick_x = joiner_pad.stick_y = 0x80;
            joiner_pad.cstick_x = joiner_pad.cstick_y = 0x80;
        }
        const bool net_host = g_net.is_host();
        g_net.tick(net_host ? p : joiner_pad);
        PadState remote;
        if (g_net.connected() && g_net.remote(remote)) {
            remote.connected = true;
            if (net_host) {
                pad_set_state(0, p);
                pad_set_state(1, remote);
            } else {
                pad_set_state(0, remote);
                pad_set_state(1, joiner_pad);
            }
        } else {
            pad_set_state(0, p);
            pad_set_state(1, PadState{});
        }

        // The menu controls: up for as long as a menu is, so the zones and the drag
        // instruction are always there to read; down in a match, where the pad is the
        // control, and over a movie, where a tap is the skip.
        const bool menu_mode = g_ready && !g_scene.touchable() && !g_skip_scene &&
                               !g_controller_connected;
        const float hdt = dt > 0.1f ? 0.1f : dt;
        const float htarget = menu_mode ? 1.0f : 0.0f;
        const float hstep = 6.0f * hdt;
        if (g_menu_alpha < htarget) g_menu_alpha = g_menu_alpha + hstep > htarget ? htarget : g_menu_alpha + hstep;
        else if (g_menu_alpha > htarget) g_menu_alpha = g_menu_alpha - hstep < htarget ? htarget : g_menu_alpha - hstep;

        bool gx_presented = false;
        have_batch = false;
        bool presented_this_frame = false;
        if (auto b = gx::take_batch(0)) {
            have_batch = true;
            last_batch = now;
            batches++;
            int bdraws = 0, bpresents = 0, bcopies = 0;
            for (const gx::Cmd& c : b->cmds) {
                if (c.type == gx::CmdType::Draw) bdraws++;
                else if (c.type == gx::CmdType::Present) bpresents++;
                else if (c.type == gx::CmdType::EfbCopy) bcopies++;
            }
            draws += bdraws;
            presents += bpresents;
            copies += bcopies;
            const long long shape = bdraws * 10000LL + bpresents * 100 + bcopies;
            if (shape != last_shape) {
                last_shape = shape;
                diag("batch %llu shape changed: cmds=%zu states=%zu draws=%d presents=%d copies=%d",
                     batches, b->cmds.size(), b->states.size(), bdraws, bpresents, bcopies);
            }
            if (batches <= 20) {
                diag("batch %llu: cmds=%zu states=%zu draws=%d presents=%d copies=%d",
                     batches, b->cmds.size(), b->states.size(), bdraws, bpresents, bcopies);
                int shown = 0;
                for (const gx::Cmd& c : b->cmds) {
                    if (c.type != gx::CmdType::Draw || shown++ >= 4) continue;
                    diag("  draw prim=%u count=%u vcount=%u dec=%u xf=%u state=%u",
                         c.prim, c.count, c.vcount, c.dec, c.xf, c.state);
                }
            }
            g_no_gx_frames = 0;  // reset counter on GX batch
            if (frame_log && (++frames == 1 || frames % 600 == 0))
                LOGI("frame %llu", frames);
            auto hint = classify(*b);
            g_scene.observe(hint);
            if (batches <= 20) diag("  hint draws=%d persp=%d", hint.any_draws, hint.perspective);
            // Once we see a perspective draw, we're past logos/intro.
            // Cinematic detection is PERMANENTLY disabled after this.
            if (hint.perspective) g_seen_perspective = true;
            if (hint.perspective && !logged_perspective) {
                logged_perspective = true;
                diag("first perspective draw at batch %llu (t=%.1fs)", batches,
                     std::chrono::duration<double>(now - boot_t0).count());
            }
            gx_presented = gx::render_execute(*b);
            if (!gx_presented) {
                // No GX frame this time: a movie player's frame, decoded into RAM.
                // Only present if CPU XFB actually has a new frame.
                presented_this_frame = gx::render_present_cpu_xfb();
            } else {
                presented_this_frame = true;
            }
            glFlush();
            if (!g_controller_connected && g_scene.weight() > 0.001f)
                ui::overlay_draw(g_layout, (float)g_w, (float)g_h, g_scene.weight(), g_touch);
            if (!g_controller_connected && g_menu_alpha > 0.01f)
                ui::overlay_draw_menu((float)g_w, (float)g_h, g_menu_alpha, g_menu);
            if (presented_this_frame) {
                ui::NetView nv;
                g_net.view(nv);
                ui::overlay_draw_net(g_layout, (float)g_w, (float)g_h, nv);
            }
            if (presented_this_frame && !eglSwapBuffers(g_dpy, g_surf))
                diag("eglSwapBuffers failed 0x%x after batch %llu",
                     (unsigned)eglGetError(), batches);
            GLenum err;
            int nerr = 0;
            while ((err = glGetError()) != GL_NO_ERROR && nerr++ < 8)
                diag("GL error 0x%04X after batch %llu", (unsigned)err, batches);
        } else {
            // No GX batch arrived. Cinematic detection ONLY before first perspective frame.
            // After that (gameplay, loading screens, menus), never hide pad or enable skip.
            if (!g_seen_perspective) {
                if (++g_no_gx_frames >= 30) {  // ~500ms at 60fps, ~3-4s at 8fps
                    if (!g_skip_scene) {
                        g_scene.hide();
                        g_skip_scene = true;
                        diag("movie: no GX frames, tap now skips");
                    }
                }
            } else {
                g_no_gx_frames = 0;
                if (g_skip_scene) {
                    g_skip_scene = false;  // restore pad if it was hidden
                    diag("movie: GX frames returned");
                }
            }
            // Only present CPU XFB if it has a new frame (returns true).
            presented_this_frame = gx::render_present_cpu_xfb();
            if (!g_controller_connected && g_scene.weight() > 0.001f)
                ui::overlay_draw(g_layout, (float)g_w, (float)g_h, g_scene.weight(), g_touch);
            if (!g_controller_connected && g_menu_alpha > 0.01f)
                ui::overlay_draw_menu((float)g_w, (float)g_h, g_menu_alpha, g_menu);
            if (presented_this_frame) {
                ui::NetView nv;
                g_net.view(nv);
                ui::overlay_draw_net(g_layout, (float)g_w, (float)g_h, nv);
            }
            if (presented_this_frame) eglSwapBuffers(g_dpy, g_surf);
        }

        // Heartbeat: the frontend is alive even when no batch arrives. A frozen file with
        // no heartbeat means the drawing thread itself is blocked (the guest holds the
        // baton); heartbeats with a growing `quiet` mean the guest stopped submitting.
        const double quiet = std::chrono::duration<double>(now - last_batch).count();
        if (now - last_beat >= std::chrono::seconds(1)) {
            last_beat = now;
            diag("alive t=%.1fs frames=%u retraces=%u batches=%llu draws=%llu presents=%llu copies=%llu shaders=%d quiet=%.2fs",
                 std::chrono::duration<double>(now - boot_t0).count(),
                 gx::g_frames_submitted.load(), g_vi_retrace_count.load(),
                 batches, draws, presents, copies,
                 gx::render_shader_cache_compiling() ? 1 : 0, quiet);
        }
        if (quiet > 15.0 && now - last_dump >= std::chrono::seconds(60)) {
            last_dump = now;
            diag("no GX batch for %.1fs: dumping guest threads", quiet);
            debug_dump_threads();
        }

        // Clamp dt to prevent physics/animation explosions from frame spikes
        if (dt < 0.0f) dt = 0.0f;
        if (dt > 0.1f) dt = 0.1f;  // max 100ms per frame
        g_scene.tick(dt);
    }

    LOGI("activity destroyed: exiting");
    exi_card_sync();
    fflush(nullptr);
    plat_exit_now(0);
}

}  // namespace

void android_main(android_app* app) {
    static bool entered;
    if (entered) {
        // A NativeActivity can be re-created in one process; the guest cannot run twice.
        exi_card_sync();
        plat_exit_now(0);
    }
    entered = true;
    run(app);
}