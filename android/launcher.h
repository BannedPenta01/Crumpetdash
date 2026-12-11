// The launcher: the screen that asks which disc image to play, and the one page of
// settings a phone needs. See launcher.cpp for why it is native.
//
// Nothing else on a phone can pick an image. Android's own file picker is an Activity
// that needs Java, and this frontend is hasCode="false" with no dex at all, so the
// picker is a native screen instead: a page of the book listing the images the app can
// read, in the serif and the palette the overlay already draws with. Upstream's
// first-boot screen (menu::first_boot) does the same job with ImGui and a desktop file
// dialog; neither exists here, so this is the phone's own version of it.
//
// It is a phase of android_main before the guest starts: while it is active it owns the
// touch events and draws its own frames; when it finishes it hands back the path of the
// image to boot. It sees file names and directories only, never game data.
#pragma once
#include <string>
#include <vector>
#include <android/input.h>

#include "cheats.h"

struct android_app;

// What the settings page changes: the picture's shape and size, the retrace rate the
// game paces itself to, anti-aliasing, and the emulated CPU's speed. The desktop menu
// (menu.cpp, SDL + ImGui, not built here) has dozens more; on a phone this is the set
// that matters, and everything else stays at the runtime's defaults. The indices are
// into the tables in launcher.cpp.
struct VideoSettings {
    int aspect = 1;          // 4:3, 16:9, 16:10, 21:9, stretch
    int rate = 0;            // a display rate from kRates: 60, 90, 120, 144 Hz
    bool unlimited = false;  // the retrace rate taken far past any display's
    int scale = 1;           // internal resolution, a multiple of 640x480
    int aa = 0;              // off, FXAA, MSAA 2x / 4x / 8x
    int cpu = 0;             // the emulated CPU as a multiple of the console's speed
    // The two one-tap combinations. They are recomputed from the values above whenever
    // one changes, so the page never claims a mode the picture is not in.
    bool perf = false;       // 120 Hz, 2x resolution, FXAA, CPU 2x
    bool low = false;        // 60 Hz, native resolution, no anti-aliasing, CPU 1x
};

class Launcher {
public:
    // Enter the launcher: no valid image was found, so ask for one. `ext_dir` is the
    // activity's external files directory; the storage root is derived from it.
    void start(android_app* app, const std::string& ext_dir,
               const std::string& initial_status = "");

    // Verify that `path` is a supported disc image of Shrek SuperSlam (USA, GameCube,
    // disc ID G2RE52). Returns false with an ASCII explanation in `err` otherwise.
    static bool validate_image(const std::string& path, std::string& err);

    bool active() const { return m_active; }
    bool done() const { return m_done; }  // an image was chosen, or the app is leaving
    const std::string& image() const { return m_image; }

    // Read settings.ini from the app's files directory and apply it. Called once after
    // the renderer is up and before the guest starts (it needs the GL context for the
    // internal resolution, and the guest thread is not running yet). The file is the
    // desktop frontend's own format, so one copied from a PC is understood; the keys
    // written back are the subset above.
    void load_settings(const std::string& ext_dir);

    // One motion event, in surface coordinates. True if the launcher took it.
    bool feed(const AInputEvent* ev, float w, float h);
    // One frame, with the window's GL context current. Draws into the back buffer: the
    // caller presents it (see the launcher loop in phone_main.cpp).
    void frame(float w, float h);
    // Focus came back -- the player may just have granted access in Settings.
    void on_focus();
    // The app went to the background / came back: the menu music pauses with it and
    // resumes where it left off, instead of playing on unseen (or needing a restart).
    void pause_music();
    void resume_music();
    // Whether cheat i (ui::kCheats) is on. The phone frontend's memory-write poller
    // reads these while the guest runs.
    bool cheat_on(int i) const { return i >= 0 && i < ui::kNumCheats && m_cheat_on[i]; }
    // Push the SkipCall cheats' flags into the runtime (cheat_set). Called when they
    // are loaded and whenever one is toggled.
    void apply_cheat_flags();

private:
    struct Entry {
        std::string name, path, tag;
        bool dir;
    };

    // Which page of the book is showing: the image list, the settings, or the cheats.
    enum class Page { Browse, Settings, Cheats };

    void relist();                        // re-read the current directory
    void build_labels(float w, float h);  // the rows of the browse page
    void build_settings(float w, float h);  // the rows of the settings page
    void build_cheats(float w, float h);    // the rows of the cheats page
    void activate(int row);               // a tapped row of the image list
    void activate_settings(int row);      // a tapped row of the settings page
    void activate_cheats(int row);        // a tapped row of the cheats page
    void apply_settings();                // push the values into the runtime
    void save_settings() const;           // write settings.ini
    bool storage_manager() const;         // Environment.isExternalStorageManager()
    void open_storage_settings();         // the system's All files access toggle

    android_app* m_app = nullptr;
    std::string m_dir;                // the app's files directory (where settings.ini goes)
    std::string m_root;               // shared storage: .../Android/data/<pkg>/files' root
    std::string m_cwd;                // the directory being listed
    std::string m_status;             // the hint line of the browse page
    std::string m_image;              // the chosen image, once chosen
    std::vector<Entry> m_entries;     // m_cwd's images, directories first
    std::vector<std::string> m_labels;  // the current page's rows, as drawn
    std::vector<int> m_settings_actions;  // the settings page's rows, by SettingRow
    Page m_screen = Page::Browse;
    VideoSettings m_video;
    int m_page = 0;                   // which page of entries
    int m_per = 1;                    // entries per page
    int m_press = -1;                 // the row a finger went down on, -1 for none
    float m_press_x = 0, m_press_y = 0;
    bool m_grant = false;             // show the "all files access" row
    bool m_grant_asked = false;       // the row was tapped: Settings may have blocked it
    bool m_active = false, m_done = false;
    bool m_cheat_on[ui::kNumCheats] = {};
    std::string m_saved_dir;          // the directory settings.ini remembers (launcher.directory)

    // Menu music: started when the launcher is shown, stopped when it finishes,
    // paused while the app is in the background.
    void start_music();
    void stop_music();
    void cleanup_music();

    // JNI global refs for the MediaPlayer and its context
    jobject m_media_player = nullptr;     // android.media.MediaPlayer
    jobject m_activity_ref = nullptr;     // global ref to the activity
    bool m_music_started = false;
    bool m_music_paused = false;          // paused by backgrounding; resume on return
};
