// A stand-in for the NDK's android_native_app_glue: the handful of declarations
// android.app.NativeActivity's process needs, without pulling in the NDK.
//
// The real glue is a C file the NDK ships with the platform headers; it starts a thread
// that runs android_main(android_app*) and pumps ALooper events into the activity's
// callbacks. That is all this project uses it for, and the shell below is a small enough
// re-statement of it to keep the project buildable with nothing but the platform's own
// headers. Where the NDK is present (an Android Studio or CI build), the real glue can be
// linked instead: the declarations here match its public surface.
#pragma once
#include <android/native_activity.h>
#include <android/looper.h>
#include <android/input.h>
#include <android/configuration.h>
#include <android/asset_manager.h>

#ifdef __cplusplus
extern "C" {
#endif

struct android_app;

// The activity's callbacks, as the NDK's glue defines them.
typedef void (*android_app_cmd_handler)(struct android_app* app, int32_t cmd);
typedef int32_t (*android_app_input_handler)(struct android_app* app, AInputEvent* event);

enum {
    APP_CMD_INPUT_CHANGED = 1,
    APP_CMD_INIT_WINDOW,
    APP_CMD_TERM_WINDOW,
    APP_CMD_WINDOW_RESIZED,
    APP_CMD_WINDOW_REDRAW_NEEDED,
    APP_CMD_CONTENT_RECT_CHANGED,
    APP_CMD_GAINED_FOCUS,
    APP_CMD_LOST_FOCUS,
    APP_CMD_CONFIG_CHANGED,
    APP_CMD_LOW_MEMORY,
    APP_CMD_START,
    APP_CMD_RESUME,
    APP_CMD_SAVE_STATE,
    APP_CMD_PAUSE,
    APP_CMD_STOP,
    APP_CMD_DESTROY,
};

struct android_poll_source {
    int32_t id;
    struct android_app* app;
    void (*process)(struct android_app* app, struct android_poll_source* source);
};

struct android_app {
    void* userData;
    void (*onAppCmd)(struct android_app* app, int32_t cmd);
    int32_t (*onInputEvent)(struct android_app* app, AInputEvent* event);
    ANativeActivity* activity;
    AConfiguration* config;
    void* looper;
    void* inputQueue;
    ANativeWindow* window;
    struct android_poll_source* cmdPollSource;
    struct android_poll_source* inputPollSource;
    int32_t running;
    int32_t stateSaved;
    int32_t destroyRequested;
    // What the real glue uses for the activity's saved state.
    void* savedState;
    size_t savedStateSize;
};

// The entry point a NativeActivity calls: the glue's thread wrapper runs this.
void android_main(struct android_app* state);

// The glue itself: binds an android_app to a NativeActivity. Not used directly by this
// app -- android.app.NativeActivity calls ANativeActivity_onCreate, which is what the
// glue provides. Declared so a build that links the NDK's own glue keeps working.
void app_dummy(void);

#ifdef __cplusplus
}
#endif