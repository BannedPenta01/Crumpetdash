// The launcher screen: list the disc images this app can read, and hand the chosen one
// back to android_main to boot. See launcher.h for why it exists.
//
// Three decisions shape this file:
//   * It is native, not SAF: ACTION_OPEN_DOCUMENT needs an Activity result and Java,
//     and this APK has no dex (hasCode="false"). Instead it declares
//     MANAGE_EXTERNAL_STORAGE and browses shared storage itself. That permission is a
//     one-time grant from Settings, so the first row of the list opens that screen.
//   * It reuses the overlay's page and list drawing (overlay.cpp), which share their
//     geometry with the hit test, so a row can never be drawn where it cannot be tapped.
//   * Every string is ASCII: font.cpp bakes glyphs 32..126 only, so an em dash or an
//     arrow would draw as nothing at all.
#include "launcher.h"

#include "font.h"
#include "gx/gl.h"
#include "gx/render.h"      // gx::set_widescreen
#include "gx/render_gl.h"   // the renderer's own switches: resolution, MSAA, FXAA
#include "hw/rvz.h"
#include "overlay.h"
#include "platform.h"
#include "runtime.h"        // vi_set_rate_scale, clock_set_cpu_scale

#include <android/log.h>
#include <android_native_app_glue.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <jni.h>

#define TAG "superslam"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace {

std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// The images the runtime's own reader accepts, by the extensions dol.py knows (raw
// dumps and DOLs are left out: neither is a disc image a phone should be pointed at).
bool is_image(const std::string& name) {
    static const char* kExt[] = {".iso", ".ciso", ".rvz", ".gcm", ".gcz", ".wia", ".wdf", ".fsz"};
    const std::string n = lower(name);
    for (const char* e : kExt) {
        const size_t len = strlen(e);
        if (n.size() > len && n.compare(n.size() - len, len, e) == 0) return true;
    }
    return false;
}

uint32_t be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
uint64_t be64(const uint8_t* p) {
    return ((uint64_t)be32(p) << 32) | be32(p + 4);
}
uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

struct ScopedFd {
    int fd = -1;
    ~ScopedFd() {
        if (fd >= 0) close(fd);
    }
};

bool pread_all(int fd, uint64_t off, void* dst, size_t len) {
    uint8_t* p = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < len) {
        const ssize_t r = pread(fd, p + done, len - done, static_cast<off_t>(off + done));
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (r == 0) return false;
        done += static_cast<size_t>(r);
    }
    return true;
}

std::string sanitize_ascii(const uint8_t* src, size_t max_len) {
    std::string s;
    for (size_t i = 0; i < max_len && src[i] != 0; i++) {
        const unsigned char c = src[i];
        s.push_back((c >= 32 && c <= 126) ? static_cast<char>(c) : '?');
    }
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

bool check_gc_disc_header(const uint8_t* h, size_t len, std::string& tag, std::string& err) {
    if (len < 0x60) {
        tag = "[Invalid]";
        err = "Truncated disc header";
        return false;
    }
    if (len >= 0x204 && memcmp(h + 0x200, "NKIT", 4) == 0) {
        tag = "[NKit]";
        err = "NKit ISO is not supported: convert to plain .iso or .rvz";
        return false;
    }
    const uint32_t wii_magic = be32(h + 0x18);
    const uint32_t gc_magic = be32(h + 0x1C);
    if (wii_magic == 0x5D1C9EA3u) {
        tag = "[Wii]";
        err = "Not a GameCube disc: this is a Wii image";
        return false;
    }
    if (gc_magic != 0xC2339F3Du) {
        tag = "[Not GC]";
        err = "Not a GameCube disc image";
        return false;
    }

    char id[7] = {};
    for (int i = 0; i < 6; i++) {
        const unsigned char c = h[i];
        id[i] = (c >= 32 && c <= 126) ? static_cast<char>(c) : '?';
    }
    const std::string title = sanitize_ascii(h + 0x20, 0x40);

    if (memcmp(h, GCN_DISC_ID, 6) != 0) {
        if (memcmp(h, "G2R", 3) == 0) {
            tag = "[Wrong region]";
            err = std::string("Wrong region: Shrek SuperSlam (") + id + "), need USA (" +
                  GCN_DISC_ID + ")";
        } else {
            tag = std::string("[") + id + "]";
            err = std::string("Not Shrek SuperSlam (USA): disc is ") + id +
                  (title.empty() ? "" : " (" + title + ")");
        }
        return false;
    }
    return true;
}

template <typename ReadFn>
bool validate_dol_and_fst(const uint8_t* disc_hdr, ReadFn&& read_disc, std::string& tag,
                          std::string& err) {
    const uint32_t dol_off = be32(disc_hdr + 0x420);
    const uint32_t fst_off = be32(disc_hdr + 0x424);
    const uint32_t fst_size = be32(disc_hdr + 0x428);
    const uint32_t fst_max = be32(disc_hdr + 0x42C);
    if (!dol_off || !fst_off || !fst_size || fst_max < fst_size) {
        tag = "[Corrupt]";
        err = "Corrupt GameCube image: invalid DOL or FST header";
        return false;
    }
    constexpr uint32_t kRamBase = 0x80000000u;
    constexpr uint32_t kBi2Addr = 0x817FE000u;
    if (fst_max > kBi2Addr - kRamBase) {
        tag = "[Corrupt]";
        err = "Corrupt GameCube image: FST exceeds RAM";
        return false;
    }
    const uint32_t fst_addr = (kBi2Addr - fst_max) & ~0x1Fu;
    if (fst_addr < kRamBase || fst_addr + fst_size > kBi2Addr) {
        tag = "[Corrupt]";
        err = "Corrupt GameCube image: FST out of bounds";
        return false;
    }
    uint8_t probe = 0;
    if (!read_disc(0x440, &probe, 1) || !read_disc(static_cast<uint64_t>(fst_off) + fst_size - 1, &probe, 1)) {
        tag = "[Truncated]";
        err = "Truncated GameCube image: FST/BI2 past end of file";
        return false;
    }
    uint8_t dh[0x100];
    if (!read_disc(dol_off, dh, sizeof(dh))) {
        tag = "[Truncated]";
        err = "Truncated GameCube image: cannot read main.dol header";
        return false;
    }
    const uint32_t bss = be32(dh + 0xD8);
    const uint32_t bss_size = be32(dh + 0xDC);
    const uint32_t entry = be32(dh + 0xE0);
    if (entry < kRamBase || entry >= kRamBase + RAM_SIZE) {
        tag = "[Corrupt]";
        err = "Corrupt main.dol: entry point outside RAM";
        return false;
    }
    if (bss_size && (bss < kRamBase || bss >= kRamBase + RAM_SIZE ||
                     static_cast<uint64_t>(bss - kRamBase) + bss_size > RAM_SIZE)) {
        tag = "[Corrupt]";
        err = "Corrupt main.dol: BSS outside RAM";
        return false;
    }
    for (int i = 0; i < 18; i++) {
        const uint32_t off = be32(dh + 4 * i);
        const uint32_t addr = be32(dh + 0x48 + 4 * i);
        const uint32_t size = be32(dh + 0x90 + 4 * i);
        if (!size) continue;
        if (addr < kRamBase || addr >= kRamBase + RAM_SIZE ||
            static_cast<uint64_t>(addr - kRamBase) + size > RAM_SIZE) {
            tag = "[Corrupt]";
            err = "Corrupt main.dol: section outside RAM";
            return false;
        }
        if (!read_disc(static_cast<uint64_t>(dol_off) + off + size - 1, &probe, 1)) {
            tag = "[Truncated]";
            err = "Truncated GameCube image: main.dol past end of file";
            return false;
        }
    }
    return true;
}

bool ciso_read(int fd, const uint8_t* ciso_hdr, uint32_t block_size, uint64_t file_size,
               uint64_t offset, void* dst, uint32_t len) {
    uint8_t* out = static_cast<uint8_t*>(dst);
    while (len) {
        const uint64_t blk = offset / block_size;
        const uint32_t in_blk = static_cast<uint32_t>(offset % block_size);
        const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(len, block_size - in_blk));
        if (blk >= 0x8000u - 8u) return false;
        if (ciso_hdr[8 + blk] != 1) {
            memset(out, 0, n);
        } else {
            uint32_t stored = 0;
            for (uint64_t i = 0; i < blk; i++) {
                if (ciso_hdr[8 + i] == 1) stored++;
            }
            const uint64_t foff = 0x8000ull + static_cast<uint64_t>(stored) * block_size + in_blk;
            if (foff + n > file_size || !pread_all(fd, foff, out, n)) return false;
        }
        out += n;
        offset += n;
        len -= n;
    }
    return true;
}

bool inspect_image(const std::string& path, bool deep, std::string& tag, std::string& err) {
    tag.clear();
    err.clear();

    ScopedFd f;
    f.fd = open(path.c_str(), O_RDONLY);
    if (f.fd < 0) {
        tag = "[Unreadable]";
        err = "Cannot open file: grant all files access first";
        return false;
    }
    struct stat st{};
    if (fstat(f.fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        tag = "[Invalid]";
        err = "Not a regular file";
        return false;
    }
    const uint64_t file_size = static_cast<uint64_t>(st.st_size);
    if (file_size < 0x440) {
        tag = "[Invalid]";
        err = "File is too small to be a GameCube disc image";
        return false;
    }

    uint8_t hdr[0x440];
    if (!pread_all(f.fd, 0, hdr, sizeof(hdr))) {
        tag = "[Unreadable]";
        err = "Cannot read image header";
        return false;
    }

    // RVZ or WIA (Dolphin)
    if (memcmp(hdr, "RVZ\x01", 4) == 0 || memcmp(hdr, "WIA\x01", 4) == 0) {
        const std::string why = rvz_unsupported(hdr);
        if (!why.empty()) {
            const uint32_t type = be32(hdr + 0x48);
            tag = type != 1 ? "[Wii]" : "[Unsupported]";
            err = type != 1 ? "Not a GameCube disc: this is a Wii image"
                            : "Unsupported RVZ/WIA compression (needs Zstandard or none)";
            return false;
        }
        const uint8_t* h2 = hdr + 0x48;
        if (be32(h2 + 0x0C) == 0) {
            tag = "[Invalid]";
            err = "Invalid RVZ/WIA image: chunk size is 0";
            return false;
        }
        if (be32(h2 + 0x90) != 0) {
            tag = "[Wii]";
            err = "Not a GameCube disc: image has partitions";
            return false;
        }
        if (!check_gc_disc_header(h2 + 0x10, 0x80, tag, err)) return false;
        if (deep) {
            const uint32_t n_raw = be32(h2 + 0xB4);
            const uint64_t raw_off = be64(h2 + 0xB8);
            const uint32_t raw_sz = be32(h2 + 0xC0);
            const uint32_t n_grp = be32(h2 + 0xC4);
            const uint64_t grp_off = be64(h2 + 0xC8);
            const uint32_t grp_sz = be32(h2 + 0xD0);
            if (!n_raw || !n_grp || raw_off + raw_sz > file_size || grp_off + grp_sz > file_size) {
                tag = "[Corrupt]";
                err = "Corrupt or truncated RVZ/WIA image";
                return false;
            }
        }
        tag = "[USA GC]";
        return true;
    }
    if (memcmp(hdr, "RVZ", 3) == 0 || memcmp(hdr, "WIA", 3) == 0) {
        tag = "[Unsupported]";
        err = "Unsupported RVZ/WIA header version";
        return false;
    }

    // CISO
    if (memcmp(hdr, "CISO", 4) == 0) {
        if (file_size < 0x8440) {
            tag = "[Truncated]";
            err = "Truncated CISO image";
            return false;
        }
        std::vector<uint8_t> ciso_hdr(0x8000);
        if (!pread_all(f.fd, 0, ciso_hdr.data(), ciso_hdr.size())) {
            tag = "[Unreadable]";
            err = "Cannot read CISO header";
            return false;
        }
        const uint32_t block_size = le32(ciso_hdr.data() + 4);
        if (!block_size) {
            tag = "[Invalid]";
            err = "CISO image has a zero block size";
            return false;
        }
        if (ciso_hdr[8] != 1) {
            tag = "[Invalid]";
            err = "CISO image is missing its disc header block";
            return false;
        }
        uint8_t disc_hdr[0x440];
        if (!ciso_read(f.fd, ciso_hdr.data(), block_size, file_size, 0, disc_hdr,
                       sizeof(disc_hdr))) {
            tag = "[Truncated]";
            err = "Cannot read disc header from CISO image";
            return false;
        }
        if (!check_gc_disc_header(disc_hdr, sizeof(disc_hdr), tag, err)) return false;
        if (deep) {
            auto reader = [&](uint64_t off, void* dst, uint32_t len) {
                return ciso_read(f.fd, ciso_hdr.data(), block_size, file_size, off, dst, len);
            };
            if (!validate_dol_and_fst(disc_hdr, reader, tag, err)) return false;
        }
        tag = "[USA GC]";
        return true;
    }

    // Known unsupported disc image formats
    const uint32_t magic32 = be32(hdr);
    if (magic32 == 0x01C00BB1u || magic32 == 0xB10BC001u) {
        tag = "[GCZ]";
        err = "Unsupported .gcz format: convert to .iso or .rvz";
        return false;
    }
    if (memcmp(hdr, "WBFS", 4) == 0) {
        tag = "[Wii]";
        err = "Not a GameCube disc: Wii WBFS format";
        return false;
    }
    if (memcmp(hdr, "WDF1", 4) == 0 || memcmp(hdr, "WDF2", 4) == 0 ||
        memcmp(hdr, "WII\x01", 4) == 0) {
        tag = "[WDF]";
        err = "Unsupported .wdf format: convert to .iso or .rvz";
        return false;
    }
    if (memcmp(hdr, "FSZ", 3) == 0) {
        tag = "[FSZ]";
        err = "Unsupported .fsz format: convert to .iso or .rvz";
        return false;
    }

    // Plain ISO / GCM
    if (!check_gc_disc_header(hdr, sizeof(hdr), tag, err)) return false;
    if (deep) {
        if (file_size < 0x2440) {
            tag = "[Truncated]";
            err = "Truncated ISO image";
            return false;
        }
        auto reader = [&](uint64_t off, void* dst, uint32_t len) {
            return off + len <= file_size && pread_all(f.fd, off, dst, len);
        };
        if (!validate_dol_and_fst(hdr, reader, tag, err)) return false;
    }
    tag = "[USA GC]";
    return true;
}

// Report and clear a Java exception pending on `env`, so a missing method on an older
// Android (isExternalStorageManager is API 30) degrades instead of aborting.
bool jni_ok(JNIEnv* env) {
    if (!env->ExceptionCheck()) return true;
    env->ExceptionDescribe();
    env->ExceptionClear();
    return false;
}

// The calling thread's JNIEnv, attaching it to the VM if it is not already. Local refs
// are popped and the thread detached again when this goes out of scope.
class Jni {
public:
    explicit Jni(android_app* app) : m_app(app) {
        if (!app || !app->activity || !app->activity->vm) return;
        if (app->activity->vm->GetEnv((void**)&m_env, JNI_VERSION_1_6) != JNI_OK) {
            if (app->activity->vm->AttachCurrentThread(&m_env, nullptr) == JNI_OK)
                m_attached = true;
            else
                m_env = nullptr;
        }
        if (m_env) m_env->PushLocalFrame(16);
    }
    ~Jni() {
        if (!m_env) return;
        m_env->PopLocalFrame(nullptr);
        if (m_attached) m_app->activity->vm->DetachCurrentThread();
    }
    JNIEnv* operator->() const { return m_env; }
    operator JNIEnv*() const { return m_env; }  // for jni_ok(env)-style checks
    explicit operator bool() const { return m_env != nullptr; }

private:
    android_app* m_app = nullptr;
    JNIEnv* m_env = nullptr;
    bool m_attached = false;
};

// ---------------------------------------------------------------------------
// The settings page's values. The keys are spelled as the desktop menu's settings.ini
// spells them (menu.cpp), so one copied from a PC reads the same here; every name is
// ASCII because font.cpp bakes 32..126 only.
// ---------------------------------------------------------------------------
struct AspectName {
    const char* key;   // in settings.ini
    const char* name;  // on the page
    double ratio;
};
const AspectName kAspects[] = {
    {"4:3", "4:3 (as the game was made)", 4.0 / 3.0},
    {"16:9", "16:9 widescreen", 16.0 / 9.0},
    {"16:10", "16:10 widescreen", 16.0 / 10.0},
    {"21:9", "21:9 ultrawide", 21.0 / 9.0},
    {"stretch", "Stretch to the screen", 0.0},
};
const int kNumAspects = 5, kStretch = 4;

struct RateName {
    int hz;
    const char* name;
};
const RateName kRates[] = {{60, "60 Hz"}, {90, "90 Hz"}, {120, "120 Hz"}, {144, "144 Hz"}};
const int kNumRates = 4;
const double kUnlimitedHz = 1000.0;  // as menu.cpp: a rate no frame keeps up with

const char* const kScaleNames[] = {"1x (640x480)", "2x (1280x960)", "3x (1920x1440)",
                                   "4x (2560x1920)"};
const int kNumScales = 4;

// Anti-aliasing as one choice: off, FXAA, or MSAA at that many samples on the EFB. The
// desktop menu has them as two settings (graphics.anti_aliasing, graphics.msaa); this
// page offers the five that are worth choosing between.
const int kAaSamples[] = {1, 1, 2, 4, 8};
const char* const kAaNames[] = {"Off", "FXAA", "MSAA 2x", "MSAA 4x", "MSAA 8x"};
const char* const kMsaaNames[] = {"off", "2x", "4x", "8x"};  // as settings.ini spells it
const int kNumAa = 5, kFxaa = 1;

const double kCpuScales[] = {1.0, 1.5, 2.0, 3.0, 4.0, 8.0};
const char* const kCpuNames[] = {"1x", "1.5x", "2x", "3x", "4x", "8x"};
const int kNumCpu = 6;

// What a row of the settings page changes; build_settings orders a subset of these so a
// short screen shows the ones that matter (see there).
enum SettingRow { kSetPerf, kSetLow, kSetAspect, kSetRate, kSetScale, kSetAa, kSetCpu, kSetCheats, kSetBack };

const char* const kSettingsHint =
    "Tap a row to change it. A higher frame rate can run a retrace-paced game faster";

// The two one-tap modes, by the values they set, so the page never claims one while the
// picture is in another.
bool is_perf(const VideoSettings& v) {
    return v.rate == 0 && !v.unlimited && v.scale == 2 && v.aa == kFxaa && v.cpu == 1;
}
bool is_low(const VideoSettings& v) {
    return v.rate == 0 && !v.unlimited && v.scale == 1 && v.aa == 0 && v.cpu == 0;
}

}  // namespace

// ---------------------------------------------------------------------------
// JNI: the two Java calls this screen needs. Everything else is POSIX.
// ---------------------------------------------------------------------------

bool Launcher::storage_manager() const {
    Jni jni(m_app);
    if (!jni) return false;
    jclass cls = jni->FindClass("android/os/Environment");
    if (!cls) {
        jni_ok(jni);
        return false;
    }
    bool mgr = false;
    jmethodID m = jni->GetStaticMethodID(cls, "isExternalStorageManager", "()Z");
    if (m) {
        mgr = jni->CallStaticBooleanMethod(cls, m);
        jni_ok(jni);
    } else {
        jni_ok(jni);  // API 29: the method (and the permission) does not exist yet
    }
    return mgr;
}

// Launch one Settings screen and report whether it started. `data` is the package: URI
// the app-specific screen requires; nullptr means "no data", which the list screen wants.
// A ROM that does not export the action raises ActivityNotFoundException/SecurityException
// here, so the caller can try the other screen instead of leaving a dead row.
static bool start_settings(JNIEnv* jni, jobject activity, const char* action,
                           const char* data) {
    jclass intent_cls = jni->FindClass("android/content/Intent");
    jclass act_cls = jni->GetObjectClass(activity);
    jmethodID ctor = intent_cls
        ? jni->GetMethodID(intent_cls, "<init>", "(Ljava/lang/String;)V") : nullptr;
    jmethodID start = act_cls
        ? jni->GetMethodID(act_cls, "startActivity", "(Landroid/content/Intent;)V") : nullptr;
    jmethodID add_flags = intent_cls
        ? jni->GetMethodID(intent_cls, "addFlags", "(I)Landroid/content/Intent;") : nullptr;
    jstring jaction = jni->NewStringUTF(action);
    if (!intent_cls || !act_cls || !ctor || !start || !add_flags || !jaction) {
        jni_ok(jni);
        return false;
    }
    jobject intent = jni->NewObject(intent_cls, ctor, jaction);
    if (!intent) {
        jni_ok(jni);
        return false;
    }
    jni->CallObjectMethod(intent, add_flags, 0x10000000 /* FLAG_ACTIVITY_NEW_TASK */);
    if (data) {
        jclass uri_cls = jni->FindClass("android/net/Uri");
        jmethodID parse = uri_cls
            ? jni->GetStaticMethodID(uri_cls, "parse",
                                     "(Ljava/lang/String;)Landroid/net/Uri;") : nullptr;
        jmethodID set_data = jni->GetMethodID(intent_cls, "setData",
                                              "(Landroid/net/Uri;)Landroid/content/Intent;");
        jstring jdata = jni->NewStringUTF(data);
        jobject uri = (parse && jdata)
            ? jni->CallStaticObjectMethod(uri_cls, parse, jdata) : nullptr;
        if (!uri || !parse || !set_data) {
            jni_ok(jni);
            return false;
        }
        jni->CallObjectMethod(intent, set_data, uri);
    }
    if (!jni_ok(jni)) return false;
    jni->CallVoidMethod(activity, start, intent);
    return jni_ok(jni);
}

void Launcher::open_storage_settings() {
    Jni jni(m_app);
    if (!jni) {
        m_status = "Could not open the storage settings";
        return;
    }
    // The app-specific screen (MANAGE_APP_ALL_FILES_ACCESS_PERMISSION) is the one whose
    // toggle actually binds to this package. The list screen (MANAGE_ALL_FILES_ACCESS_-
    // PERMISSION) is only a fallback: some ROMs export just it, and it ignores data.
    jclass act_cls = jni->GetObjectClass(m_app->activity->clazz);
    jmethodID get_pkg = act_cls
        ? jni->GetMethodID(act_cls, "getPackageName", "()Ljava/lang/String;") : nullptr;
    jstring pkg = get_pkg
        ? (jstring)jni->CallObjectMethod(m_app->activity->clazz, get_pkg) : nullptr;
    std::string uri;
    if (pkg) {
        const char* chars = jni->GetStringUTFChars(pkg, nullptr);
        if (chars) {
            uri = std::string("package:") + chars;
            jni->ReleaseStringUTFChars(pkg, chars);
        }
    }
    if (!jni_ok(jni)) uri.clear();
    if (uri.empty()) {
        m_status = "Open Settings > Apps > Crumpetdash > All files access";
        return;
    }

    bool opened = start_settings(
        jni, m_app->activity->clazz,
        "android.settings.MANAGE_APP_ALL_FILES_ACCESS_PERMISSION", uri.c_str());
    if (!opened) {
        opened = start_settings(
            jni, m_app->activity->clazz,
            "android.settings.MANAGE_ALL_FILES_ACCESS_PERMISSION", nullptr);
    }
    if (!opened) {
        m_status = "Open Settings > Apps > Crumpetdash > All files access";
        return;
    }
    m_grant_asked = true;
    m_status = "Turn on All files access, then come back";
    LOGI("launcher: opened the all-files-access settings for %s", uri.c_str());
}

// ---------------------------------------------------------------------------
// The listing: directories first, then images, each name the app can actually read.
// ---------------------------------------------------------------------------

void Launcher::relist() {
    m_entries.clear();
    m_page = 0;
    if (m_cwd != m_root) {
        Entry up;
        up.name = "..";
        const size_t slash = m_cwd.rfind('/');
        up.path = slash == std::string::npos ? "/" : m_cwd.substr(0, slash);
        up.dir = true;
        m_entries.push_back(up);
    }
    DIR* d = opendir(m_cwd.c_str());
    if (!d) {
        // Keep the ".." row above: a directory that cannot be opened must not strand
        // the player in it.
        m_status = "Cannot read " + m_cwd;
        return;
    }
    while (dirent* de = readdir(d)) {
        if (de->d_name[0] == '.') continue;  // dotfiles, and . and ..
        Entry e;
        e.name = de->d_name;
        e.path = m_cwd + "/" + de->d_name;
        struct stat st;
        if (stat(e.path.c_str(), &st) != 0) continue;  // metadata out of reach: skip
        e.dir = S_ISDIR(st.st_mode);
        if (!e.dir && !(S_ISREG(st.st_mode) && is_image(e.name))) continue;
        if (!e.dir && plat_readable(e.path.c_str())) {
            std::string err;
            inspect_image(e.path, false, e.tag, err);
        }
        m_entries.push_back(e);
    }
    closedir(d);
    std::stable_sort(m_entries.begin(), m_entries.end(),
                     [](const Entry& a, const Entry& b) {
                         if (a.dir != b.dir) return a.dir;
                         return lower(a.name) < lower(b.name);
                     });
    if (m_entries.empty()) m_status = "No disc images in this folder";
}

// The page's rows: the grant row when access is missing, the settings row, the page's
// navigation, and a slice of the entries sized so everything drawn fits on the screen.
void Launcher::build_labels(float w, float h) {
    const int visible = ui::overlay_list_layout(w, h).visible;
    m_labels.clear();
    if (m_grant) m_labels.push_back("Grant all files access (opens Settings)");
    m_labels.push_back("Settings: picture, frame rate, resolution");
    int avail = visible - (int)m_labels.size();
    if (avail < 1) avail = 1;
    int per = avail;
    if ((int)m_entries.size() > avail) per = avail - 2;  // reserve the two nav rows
    if (per < 1) per = 1;
    m_per = per;
    const int total = (int)m_entries.size();
    const int pages = total / per + (total % per ? 1 : 0);
    if (m_page > 0) m_labels.push_back("Earlier entries");
    const int begin = m_page * per;
    for (int i = begin; i < total && i < begin + per; i++) {
        const Entry& e = m_entries[i];
        if (e.dir) {
            m_labels.push_back(e.name == ".." ? e.name : e.name + "/");
        } else {
            m_labels.push_back((e.tag.empty() ? "" : e.tag + " ") + e.name);
        }
    }
    if (m_page + 1 < pages) m_labels.push_back("More entries");
}

// ---------------------------------------------------------------------------
// A row was tapped.
// ---------------------------------------------------------------------------

void Launcher::activate(int row) {
    int i = row;
    if (m_grant) {
        if (i == 0) {
            open_storage_settings();
            return;
        }
        i--;
    }
    if (i == 0) {  // the settings row, above the entries
        m_screen = Page::Settings;
        m_press = -1;
        return;
    }
    i--;
    if (m_page > 0) {
        if (i == 0) {
            m_page--;
            return;
        }
        i--;
    }
    const int total = (int)m_entries.size();
    const int begin = m_page * m_per;
    const int slice = (total - begin < m_per) ? total - begin : m_per;
    // Past the slice is the "More entries" row -- not an entry: its would-be index is
    // exactly the next page's first file, which is why the bound is on the slice.
    if (i >= slice) {
        m_page++;
        return;
    }
    if (i < 0 || begin + i >= total) return;
    const Entry& e = m_entries[begin + i];
    if (e.dir) {
        m_cwd = e.path;
        m_status = m_cwd;
        relist();
        save_settings();  // remember this folder for the next launch
        if (m_entries.empty()) m_status = "No disc images in this folder";
        return;
    }
    if (!plat_readable(e.path.c_str())) {
        m_status = "Cannot read " + e.name + ": grant all files access first";
        return;
    }
    std::string err;
    if (!validate_image(e.path, err)) {
        m_status = err;
        LOGI("launcher: rejected %s: %s", e.path.c_str(), err.c_str());
        return;
    }
    m_image = e.path;
    save_settings();  // the game's own folder is where the next launch should land
    apply_cheat_flags();
    m_active = false;
    m_done = true;
    stop_music();
    LOGI("launcher: chose %s", m_image.c_str());
}

// ---------------------------------------------------------------------------
// The settings page: the picture's shape and size, the rate the game paces itself to,
// anti-aliasing and the emulated CPU's speed. Every change is applied at once (the
// runtime's switches take effect from the next frame or retrace) and saved, so a
// process killed from the recents list keeps them.
// ---------------------------------------------------------------------------

void Launcher::build_settings(float w, float h) {
    m_video.perf = is_perf(m_video);
    m_video.low = is_low(m_video);

    struct Row {
        int action;
        std::string label;
    };
    std::vector<Row> rows;
    rows.push_back({kSetPerf, std::string("Performance mode: 60 Hz game speed, 2x resolution, FXAA") +
                                  (m_video.perf ? " (on)" : "")});
    rows.push_back({kSetLow, std::string("Low-end mode: 60 Hz, 1x resolution, no AA") +
                                 (m_video.low ? " (on)" : "")});
    rows.push_back({kSetAspect, std::string("Aspect ratio: ") + kAspects[m_video.aspect].name});
    rows.push_back({kSetRate, std::string("Frame rate: ") +
                                  (m_video.unlimited
                                       ? "Unlimited (as fast as the phone can)"
                                       : kRates[m_video.rate].name)});
    rows.push_back({kSetScale, std::string("Resolution: ") + kScaleNames[m_video.scale - 1]});
    rows.push_back({kSetAa, std::string("Anti-aliasing: ") + kAaNames[m_video.aa]});
    rows.push_back({kSetCpu, std::string("CPU speed: ") + kCpuNames[m_video.cpu]});
    rows.push_back({kSetCheats, "Cheats: unlock everything and competitive codes"});
    rows.push_back({kSetBack, "Back to the images"});

    // A short screen keeps what a player needs to get a picture and get out: the two
    // one-tap modes go first, then the CPU speed. Two rows are also reserved at the
    // foot of the page for the credit lines (overlay_draw_credit).
    int visible = ui::overlay_list_layout(w, h).visible - 2;
    if (visible < 5) visible = 5;
    while ((int)rows.size() > visible && rows.size() > 6) rows.erase(rows.begin());
    while ((int)rows.size() > visible && rows.size() > 5) rows.erase(rows.begin() + 4);

    m_labels.clear();
    m_settings_actions.clear();
    for (const Row& r : rows) {
        m_labels.push_back(r.label);
        m_settings_actions.push_back(r.action);
    }
}

void Launcher::activate_settings(int row) {
    if (row < 0 || row >= (int)m_settings_actions.size()) return;
    switch (m_settings_actions[row]) {
    case kSetPerf:
        m_video.rate = 0;  // 60 Hz VI rate = normal game speed
        m_video.unlimited = false;
        m_video.scale = 2;  // 2x internal resolution
        m_video.aa = kFxaa;
        m_video.cpu = 1;   // 1.5x CPU for headroom
        break;
    case kSetLow:
        m_video.rate = 0;  // 60 Hz
        m_video.unlimited = false;
        m_video.scale = 1;
        m_video.aa = 0;
        m_video.cpu = 0;   // 1x
        break;
    case kSetAspect:
        m_video.aspect = (m_video.aspect + 1) % kNumAspects;
        break;
    case kSetRate:  // the display rates in turn, then unlimited, then round again
        if (!m_video.unlimited && m_video.rate + 1 < kNumRates) m_video.rate++;
        else if (!m_video.unlimited) m_video.unlimited = true;
        else {
            m_video.unlimited = false;
            m_video.rate = 0;
        }
        break;
    case kSetScale:
        m_video.scale = m_video.scale % kNumScales + 1;
        break;
    case kSetAa:
        m_video.aa = (m_video.aa + 1) % kNumAa;
        break;
    case kSetCpu:
        m_video.cpu = (m_video.cpu + 1) % kNumCpu;
        break;
    case kSetCheats:
        m_screen = Page::Cheats;
        m_press = -1;
        return;
    case kSetBack:
        m_screen = Page::Browse;
        m_status = "Choose the disc image to play";
        m_press = -1;
        return;
    default:
        return;
    }
    m_video.perf = is_perf(m_video);
    m_video.low = is_low(m_video);
    apply_settings();
    save_settings();
    LOGI("settings: aspect %s, %s, %s, %s, cpu %s", kAspects[m_video.aspect].key,
         m_video.unlimited ? "unlimited" : kRates[m_video.rate].name, kScaleNames[m_video.scale - 1],
         kAaNames[m_video.aa], kCpuNames[m_video.cpu]);
}

void Launcher::apply_cheat_flags() {
    for (int i = 0; i < ui::kNumCheats; i++) {
        const ui::CheatDef& c = ui::kCheats[i];
        if (c.kind == ui::CheatKind::SkipCall) cheat_set(c.skip_id, m_cheat_on[i]);
    }
}

// The cheats page: one row per cheat (its action is its index in ui::kCheats, or -1
// for the way back), toggled like the settings rows and saved the same way. Memory
// codes are not applied here -- the launcher runs before the guest exists -- so the
// poller in phone_main.cpp holds them once the game is up; SkipCall flags take
// effect at once (apply_cheat_flags) and are re-pushed when a game is chosen.
void Launcher::build_cheats(float w, float h) {
    (void)w;
    (void)h;
    m_labels.clear();
    m_settings_actions.clear();
    for (int i = 0; i < ui::kNumCheats; i++) {
        m_labels.push_back(std::string(ui::kCheats[i].name) + (m_cheat_on[i] ? " (on)" : " (off)"));
        m_settings_actions.push_back(i);
    }
    m_labels.push_back("Back to settings");
    m_settings_actions.push_back(-1);
}

void Launcher::activate_cheats(int row) {
    if (row < 0 || row >= (int)m_settings_actions.size()) return;
    const int action = m_settings_actions[row];
    if (action < 0) {
        m_screen = Page::Settings;
        m_press = -1;
        return;
    }
    m_cheat_on[action] = !m_cheat_on[action];
    apply_cheat_flags();
    save_settings();
    LOGI("cheats: %s %s", ui::kCheats[action].key, m_cheat_on[action] ? "on" : "off");
}

void Launcher::apply_settings() {
    const VideoSettings& v = m_video;
    // The picture's shape: widescreen widens the renderer's projection and keeps the
    // HUD 4:3 in the middle; stretch fills the window with the 4:3 picture instead.
    gx::render_set_stretch(v.aspect == kStretch);
    gx::set_widescreen(v.aspect == kStretch ? 0.0f : (float)kAspects[v.aspect].ratio);
    // The rate the emulated console's video signal refreshes at, which is what a game
    // paces its frames to (vi_set_rate_scale takes a multiple of the console's 59.94).
    vi_set_rate_scale((v.unlimited ? kUnlimitedHz : (double)kRates[v.rate].hz) / 59.94);
    // The EFB's size and its anti-aliasing, then the CPU's speed in console multiples.
    gx::render_set_fxaa(v.aa == kFxaa);
    gx::render_set_msaa(kAaSamples[v.aa]);
    gx::render_set_internal_scale(v.scale);
    clock_set_cpu_scale(kCpuScales[v.cpu]);
}

void Launcher::save_settings() const {
    if (m_dir.empty()) return;
    const std::string path = m_dir + "/settings.ini";
    std::vector<std::string> lines;
    if (FILE* f = fopen(path.c_str(), "r")) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            std::string s(line);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            lines.push_back(s);
        }
        fclose(f);
    }

    char cpu[16];
    snprintf(cpu, sizeof(cpu), "%.1f", kCpuScales[m_video.cpu]);
    struct Owned {
        const char* section;
        const char* key;
        std::string value;
    };
    std::vector<Owned> owned = {
        {"display", "aspect", kAspects[m_video.aspect].key},
        {"display", "resolution", std::to_string(m_video.scale)},
        {"graphics", "anti_aliasing", m_video.aa == kFxaa ? "fxaa" : "off"},
        {"graphics", "msaa", kMsaaNames[m_video.aa >= 2 ? m_video.aa - 1 : 0]},
        {"emulation", "refresh_rate", std::to_string(kRates[m_video.rate].hz)},
        {"emulation", "unlimited_framerate", m_video.unlimited ? "1" : "0"},
        {"emulation", "cpu_speed", cpu},
    };
    for (int i = 0; i < ui::kNumCheats; i++)
        owned.push_back({"cheats", ui::kCheats[i].key, m_cheat_on[i] ? "1" : "0"});
    // Where the image list left off, so a relaunch lands back in the game's folder.
    owned.push_back({"launcher", "directory", m_cwd});

    // Rewrite the lines this page owns and leave the rest of the file -- the desktop
    // menu's other sections, the controls, a game's own switches -- exactly as it was.
    std::vector<bool> seen(owned.size(), false);
    std::string section;
    for (std::string& line : lines) {
        std::string t = line;
        while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) t.erase(0, 1);
        if (!t.empty() && t[0] == '[') {
            section = t.substr(1, t.find(']') - 1);
            continue;
        }
        const size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string k = t.substr(0, eq);
        while (!k.empty() && k.back() == ' ') k.pop_back();
        for (size_t i = 0; i < owned.size(); i++) {
            if (section != owned[i].section || k != owned[i].key) continue;
            line = std::string("  ") + owned[i].key + " = " + owned[i].value;
            seen[i] = true;
            break;
        }
    }
    std::string last;
    for (size_t i = 0; i < owned.size(); i++) {
        if (seen[i]) continue;
        if (last != owned[i].section) {
            lines.push_back(std::string("[") + owned[i].section + "]");
            last = owned[i].section;
        }
        lines.push_back(std::string("  ") + owned[i].key + " = " + owned[i].value);
    }

    FILE* f = fopen(path.c_str(), "w");
    if (!f) return;
    for (const std::string& line : lines) fprintf(f, "%s\n", line.c_str());
    fclose(f);
}

void Launcher::load_settings(const std::string& ext_dir) {
    m_dir = ext_dir;
    m_video = VideoSettings{};
    std::string aa_key, msaa_key;
    if (FILE* f = fopen((ext_dir + "/settings.ini").c_str(), "r")) {
        char line[512];
        std::string section;
        while (fgets(line, sizeof(line), f)) {
            std::string s(line);
            while (!s.empty() &&
                   (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
                s.pop_back();
            // The desktop frontend's reader ignores the indent its own writer uses, and
            // so must this one: a line the settings page wrote has two leading spaces.
            const size_t first = s.find_first_not_of(" \t");
            if (first == std::string::npos) continue;
            s = s.substr(first);
            if (s[0] == '#' || s[0] == ';') continue;
            if (s[0] == '[') {
                section = s.substr(1, s.find(']') - 1);
                continue;
            }
            const size_t eq = s.find('=');
            if (eq == std::string::npos) continue;
            std::string k = s.substr(0, eq), v = s.substr(eq + 1);
            while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
            while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(0, 1);
            const std::string key = section + "." + k;
            if (key == "display.aspect") {
                for (int i = 0; i < kNumAspects; i++)
                    if (v == kAspects[i].key) m_video.aspect = i;
            } else if (key == "emulation.refresh_rate") {
                const int hz = atoi(v.c_str());
                for (int i = 0; i < kNumRates; i++)
                    if (kRates[i].hz == hz) m_video.rate = i;
            } else if (key == "emulation.unlimited_framerate") {
                m_video.unlimited = atoi(v.c_str()) != 0;
            } else if (key == "display.resolution") {
                const int n = atoi(v.c_str());
                if (n >= 1 && n <= kNumScales) m_video.scale = n;
            } else if (key == "graphics.anti_aliasing") {
                aa_key = lower(v);
            } else if (key == "graphics.msaa") {
                msaa_key = lower(v);
            } else if (key == "emulation.cpu_speed") {
                const double n = atof(v.c_str());
                int best = 0;
                for (int i = 0; i < kNumCpu; i++)
                    if (fabs(kCpuScales[i] - n) < fabs(kCpuScales[best] - n)) best = i;
                m_video.cpu = best;
            } else if (key == "launcher.directory") {
                m_saved_dir = v;
            } else if (key.rfind("cheats.", 0) == 0) {
                const std::string name = key.substr(7);
                for (int i = 0; i < ui::kNumCheats; i++)
                    if (name == ui::kCheats[i].key) m_cheat_on[i] = atoi(v.c_str()) != 0;
            }
        }
        fclose(f);
    }
    // FXAA wins when both are named, as the desktop menu applies them (both can be on).
    if (aa_key == "fxaa") m_video.aa = kFxaa;
    else if (msaa_key == "2x") m_video.aa = 2;
    else if (msaa_key == "4x") m_video.aa = 3;
    else if (msaa_key == "8x") m_video.aa = 4;
    m_video.perf = is_perf(m_video);
    m_video.low = is_low(m_video);
    apply_settings();
    apply_cheat_flags();
    LOGI("settings: aspect %s, %s, %s, %s, cpu %s", kAspects[m_video.aspect].key,
         m_video.unlimited ? "unlimited" : kRates[m_video.rate].name, kScaleNames[m_video.scale - 1],
         kAaNames[m_video.aa], kCpuNames[m_video.cpu]);
    LOGI("settings: cheats items=%d triggers=%d spitters=%d unlock=%d debugcam=%d, dir=%s",
         (int)m_cheat_on[1], (int)m_cheat_on[2], (int)m_cheat_on[3], (int)m_cheat_on[0],
         (int)m_cheat_on[4], m_saved_dir.c_str());
}

// ---------------------------------------------------------------------------
// The phase itself.
// ---------------------------------------------------------------------------

bool Launcher::validate_image(const std::string& path, std::string& err) {
    std::string tag;
    return inspect_image(path, true, tag, err);
}

void Launcher::start(android_app* app, const std::string& ext_dir,
                     const std::string& initial_status) {
    m_app = app;
    m_active = true;
    m_done = false;
    m_image.clear();
    m_press = -1;
    m_screen = Page::Browse;
    // Storage permission is checked in relist(); start music if already granted
    // externalDataPath is <root>/Android/data/<pkg>/files, so the root of shared
    // storage falls out of it without a JNI call.
    m_root = "/storage/emulated/0";
    const size_t at = ext_dir.find("/Android/data/");
    if (at != std::string::npos && at > 0) m_root = ext_dir.substr(0, at);
    m_cwd = m_root;
    // Land back in the folder the list was left in last time (settings.ini's
    // launcher.directory, read by load_settings before this runs), if it still exists.
    if (!m_saved_dir.empty()) {
        struct stat st;
        if (stat(m_saved_dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) m_cwd = m_saved_dir;
    }
    m_grant = !storage_manager();
    m_status = m_grant ? "No access yet: tap Grant all files access"
                       : (!initial_status.empty() ? initial_status
                                                  : "Choose Shrek SuperSlam (USA, GC)");
    if (!m_grant) start_music();  // start music if we already have access
    relist();
    LOGI("launcher: root %s, %zu entries, manager=%d", m_root.c_str(), m_entries.size(),
         !m_grant);
}

void Launcher::on_focus() {
    if (!m_active || m_screen != Page::Browse) return;
    const bool grant_before = m_grant;
    m_grant = !storage_manager();
    relist();  // whatever changed while the player was elsewhere
    if (grant_before != m_grant) {
        m_status = m_grant ? "No access yet: tap Grant all files access"
                           : "Access granted: choose the disc image";
        if (!m_grant) {
            m_grant_asked = false;
            start_music();  // start music when access granted
        }
    } else if (m_grant && m_grant_asked) {
        // Back from Settings with the toggle still off. On Android 13+ a sideloaded
        // APK's All files access toggle is greyed out until the app's "Allow restricted
        // settings" menu item is used first; say so instead of looking like a dead row.
        m_status = "Still off: App info > menu > Allow restricted settings";
    }
}

bool Launcher::feed(const AInputEvent* ev, float w, float h) {
    if (!m_active) return false;
    if (AInputEvent_getType(ev) != AINPUT_EVENT_TYPE_MOTION) return false;
    const int32_t src = AInputEvent_getSource(ev);
    if (src == AINPUT_SOURCE_GAMEPAD || src == AINPUT_SOURCE_JOYSTICK ||
        src == AINPUT_SOURCE_DPAD || src == AINPUT_SOURCE_MOUSE)
        return false;  // a controller belongs to the system, and the game reads its own
    if (m_screen == Page::Settings) build_settings(w, h);
    else if (m_screen == Page::Cheats) build_cheats(w, h);
    else build_labels(w, h);
    const int32_t action = AMotionEvent_getAction(ev);
    const int32_t masked = action & AMOTION_EVENT_ACTION_MASK;
    const int32_t idx =
        (action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
        AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    const float x = AMotionEvent_getX(ev, idx), y = AMotionEvent_getY(ev, idx);
    const int count = (int)m_labels.size();
    switch (masked) {
    case AMOTION_EVENT_ACTION_DOWN:
    case AMOTION_EVENT_ACTION_POINTER_DOWN:
        m_press = ui::overlay_list_row_at(x, y, count, w, h);
        m_press_x = x;
        m_press_y = y;
        break;
    case AMOTION_EVENT_ACTION_MOVE:
        // A drag is not a tap: a finger that wandered off its row selects nothing.
        if (m_press >= 0 && (fabsf(x - m_press_x) > 24.0f || fabsf(y - m_press_y) > 24.0f))
            m_press = -1;
        break;
    case AMOTION_EVENT_ACTION_UP:
    case AMOTION_EVENT_ACTION_POINTER_UP:
        if (m_press >= 0 && ui::overlay_list_row_at(x, y, count, w, h) == m_press) {
            if (m_screen == Page::Settings) activate_settings(m_press);
            else if (m_screen == Page::Cheats) activate_cheats(m_press);
            else activate(m_press);
        }
        m_press = -1;
        break;
    case AMOTION_EVENT_ACTION_CANCEL:
        m_press = -1;
        break;
    default:
        break;
    }
    return true;  // the launcher is modal: it took the event
}

void Launcher::frame(float w, float h) {
    // gx::render_init binds the EFB framebuffer and leaves it bound (the guest's first
    // frame expects it). A page of the book belongs on the window, not in the EFB, so
    // bind the default framebuffer before clearing -- otherwise the whole page, clear
    // included, goes into the game's texture and the screen stays black.
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, (GLsizei)w, (GLsizei)h);
    // The page covers the surface edge to edge, but the back buffer's contents are
    // undefined: clear it so a failed shader shows the book's dark board, not garbage.
    glClearColor(0.14f, 0.08f, 0.03f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    if (m_screen == Page::Settings) {
        build_settings(w, h);
        ui::overlay_draw_page(w, h, "Display and speed", kSettingsHint);
    } else if (m_screen == Page::Cheats) {
        build_cheats(w, h);
        ui::overlay_draw_page(w, h, "Cheats", ui::kCheatsHint);
    } else {
        build_labels(w, h);
        ui::overlay_draw_page(w, h, "Choose the disc image", m_status.c_str());
    }
    ui::overlay_draw_list(m_labels, m_press, -1, w, h);
    if (m_screen == Page::Settings) ui::overlay_draw_credit(w, h);
    static bool logged;
    if (!logged) {
        logged = true;
        LOGI("launcher: drawing the first page at %dx%d", (int)w, (int)h);
    }
}
// ---------------------------------------------------------------------------
// Menu music: JNI wrapper around android.media.MediaPlayer
// ---------------------------------------------------------------------------

void Launcher::cleanup_music() {
    Jni jni(m_app);
    if (!jni) return;

    if (m_media_player) {
        jclass mp_cls = jni->GetObjectClass(m_media_player);
        if (mp_cls) {
            jmethodID release = jni->GetMethodID(mp_cls, "release", "()V");
            if (release) jni->CallVoidMethod(m_media_player, release);
            jni_ok(jni);
            jmethodID reset = jni->GetMethodID(mp_cls, "reset", "()V");
            if (reset) jni->CallVoidMethod(m_media_player, reset);
            jni_ok(jni);
        }
        jni->DeleteGlobalRef(m_media_player);
        m_media_player = nullptr;
    }
    if (m_activity_ref) {
        jni->DeleteGlobalRef(m_activity_ref);
        m_activity_ref = nullptr;
    }
    m_music_started = false;
    m_music_paused = false;
}

void Launcher::pause_music() {
    if (!m_music_started || m_music_paused || !m_media_player) return;
    Jni jni(m_app);
    if (!jni) return;
    jclass mp_cls = jni->GetObjectClass(m_media_player);
    if (!mp_cls) return;
    jmethodID pause = jni->GetMethodID(mp_cls, "pause", "()V");
    if (pause) {
        jni->CallVoidMethod(m_media_player, pause);
        jni_ok(jni);
        m_music_paused = true;
        LOGI("launcher: menu music paused (app in background)");
    }
}

void Launcher::resume_music() {
    if (!m_music_started || !m_music_paused || !m_media_player) return;
    Jni jni(m_app);
    if (!jni) return;
    jclass mp_cls = jni->GetObjectClass(m_media_player);
    if (!mp_cls) return;
    jmethodID start = jni->GetMethodID(mp_cls, "start", "()V");
    if (start) {
        jni->CallVoidMethod(m_media_player, start);
        jni_ok(jni);
        m_music_paused = false;
        LOGI("launcher: menu music resumed");
    }
}

void Launcher::stop_music() {
    if (!m_music_started) return;
    Jni jni(m_app);
    if (!jni || !m_media_player) {
        cleanup_music();
        return;
    }
    jclass mp_cls = jni->GetObjectClass(m_media_player);
    if (!mp_cls) {
        cleanup_music();
        return;
    }
    jmethodID is_playing = jni->GetMethodID(mp_cls, "isPlaying", "()Z");
    jmethodID stop = jni->GetMethodID(mp_cls, "stop", "()V");
    if (is_playing && stop) {
        if (jni->CallBooleanMethod(m_media_player, is_playing)) {
            jni->CallVoidMethod(m_media_player, stop);
        }
        jni_ok(jni);
    }
    jmethodID release = jni->GetMethodID(mp_cls, "release", "()V");
    if (release) {
        jni->CallVoidMethod(m_media_player, release);
        jni_ok(jni);
    }
    jni->DeleteGlobalRef(m_media_player);
    m_media_player = nullptr;
    m_music_started = false;
    m_music_paused = false;
    LOGI("launcher: menu music stopped");
}

void Launcher::start_music() {
    if (m_music_started) return;
    Jni jni(m_app);
    if (!jni) {
        LOGE("launcher: cannot start music: no JNI env");
        return;
    }

    // Check if music file exists before trying to play
    const std::string music_path = "/storage/emulated/0/ui.mp3";
    if (access(music_path.c_str(), R_OK) != 0) {
        LOGI("launcher: music file not readable: %s", music_path.c_str());
        return;
    }

    // Cache the activity as a global ref for async operations
    if (m_app && m_app->activity && m_app->activity->clazz) {
        m_activity_ref = jni->NewGlobalRef(m_app->activity->clazz);
    }

    // File path
    jstring jpath = jni->NewStringUTF(music_path.c_str());
    if (!jpath) {
        LOGE("launcher: failed to create path string");
        return;
    }

    // Create MediaPlayer
    jclass mp_cls = jni->FindClass("android/media/MediaPlayer");
    if (!mp_cls) {
        LOGE("launcher: MediaPlayer class not found");
        return;
    }
    jmethodID ctor = jni->GetMethodID(mp_cls, "<init>", "()V");
    if (!ctor) {
        LOGE("launcher: MediaPlayer constructor not found");
        return;
    }
    jobject mp_local = jni->NewObject(mp_cls, ctor);
    if (!mp_local) {
        LOGE("launcher: failed to create MediaPlayer");
        return;
    }
    m_media_player = jni->NewGlobalRef(mp_local);
    jni->DeleteLocalRef(mp_local);
    if (!m_media_player) {
        LOGE("launcher: failed to create global ref for MediaPlayer");
        return;
    }

    // Set data source
    jmethodID set_data_source = jni->GetMethodID(mp_cls, "setDataSource",
                                                  "(Ljava/lang/String;)V");
    if (!set_data_source) {
        LOGE("launcher: setDataSource not found");
        cleanup_music();
        return;
    }
    jni->CallVoidMethod(m_media_player, set_data_source, jpath);
    if (jni->ExceptionCheck()) {
        jni->ExceptionDescribe();
        jni->ExceptionClear();
        LOGE("launcher: setDataSource failed for %s", music_path.c_str());
        cleanup_music();
        return;
    }

    // Prepare synchronously (local file, fast), then loop and start
    jmethodID prepare = jni->GetMethodID(mp_cls, "prepare", "()V");
    if (!prepare) {
        LOGE("launcher: prepare not found");
        cleanup_music();
        return;
    }
    jni->CallVoidMethod(m_media_player, prepare);
    if (jni->ExceptionCheck()) {
        jni->ExceptionDescribe();
        jni->ExceptionClear();
        LOGE("launcher: prepare failed");
        cleanup_music();
        return;
    }

    // Set looping
    jmethodID set_looping = jni->GetMethodID(mp_cls, "setLooping", "(Z)V");
    if (set_looping) {
        jni->CallVoidMethod(m_media_player, set_looping, JNI_TRUE);
        jni_ok(jni);
    }

    // Half the file's own level: the launcher's music is background, and louder than
    // that it sits on top of the clicks and the game's own sound.
    jmethodID set_volume = jni->GetMethodID(mp_cls, "setVolume", "(FF)V");
    if (set_volume) {
        jni->CallVoidMethod(m_media_player, set_volume, 0.5f, 0.5f);
        jni_ok(jni);
    }

    // Start
    jmethodID start = jni->GetMethodID(mp_cls, "start", "()V");
    if (start) {
        jni->CallVoidMethod(m_media_player, start);
        jni_ok(jni);
    }

    m_music_started = true;
    m_music_paused = false;
    LOGI("launcher: menu music started from %s", music_path.c_str());
}

