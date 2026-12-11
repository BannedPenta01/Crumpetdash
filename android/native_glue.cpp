// The native activity glue, re-stated: android.app.NativeActivity calls
// ANativeActivity_onCreate, which hands back the activity's callbacks. This is what the
// NDK's android_native_app_glue.c does, reduced to what this app needs -- one thread
// running android_main, and ALooper events delivered to the app's handlers.
//
// Kept in the project rather than taken from the NDK so that a device build needs only
// the platform's headers. On an NDK build both can coexist: the NDK's glue defines
// ANativeActivity_onCreate, and this file would then not be compiled.
#include "third_party/android_native_app_glue.h"

#include <android/log.h>
#include <android/looper.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TAG "superslam-glue"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace {

enum {
    LOOPER_ID_MAIN = 1,
    LOOPER_ID_INPUT = 2,
};

struct NativeApp {
    android_app app;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int msgread;
    int msgwrite;
    ANativeWindow* pendingWindow;
    AInputQueue* pendingInputQueue;
    int activityState;
    int destroyed;
    android_poll_source cmdPollSource;
    android_poll_source inputPollSource;
};

void write_cmd(NativeApp* na, int8_t cmd) {
    if (write(na->msgwrite, &cmd, sizeof(cmd)) != sizeof(cmd)) {
        LOGE("failure writing android_app cmd %d: %s", (int)cmd, strerror(errno));
    }
}

void wait_cond_timeout(pthread_cond_t* cond, pthread_mutex_t* mutex, int seconds) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += seconds;
    pthread_cond_timedwait(cond, mutex, &ts);
}

void process_input(android_app* app, android_poll_source*) {
    AInputEvent* ev = nullptr;
    AInputQueue* queue = static_cast<AInputQueue*>(app->inputQueue);
    if (!queue) return;
    while (AInputQueue_getEvent(queue, &ev) >= 0) {
        if (AInputQueue_preDispatchEvent(queue, ev)) continue;
        const int32_t handled = app->onInputEvent ? app->onInputEvent(app, ev) : 0;
        AInputQueue_finishEvent(queue, ev, handled);
    }
}

void process_cmd(android_app* app, android_poll_source*) {
    NativeApp* na = reinterpret_cast<NativeApp*>(app);
    int8_t cmd = 0;
    if (read(na->msgread, &cmd, sizeof(cmd)) != sizeof(cmd)) {
        LOGE("no data on command pipe");
        return;
    }
    switch (cmd) {
    case APP_CMD_INPUT_CHANGED:
        pthread_mutex_lock(&na->mutex);
        if (app->inputQueue) {
            AInputQueue_detachLooper(static_cast<AInputQueue*>(app->inputQueue));
        }
        app->inputQueue = na->pendingInputQueue;
        if (app->inputQueue) {
            AInputQueue_attachLooper(static_cast<AInputQueue*>(app->inputQueue),
                                     static_cast<ALooper*>(app->looper), LOOPER_ID_INPUT,
                                     nullptr, app->inputPollSource);
        }
        pthread_cond_broadcast(&na->cond);
        pthread_mutex_unlock(&na->mutex);
        break;
    case APP_CMD_INIT_WINDOW:
        pthread_mutex_lock(&na->mutex);
        app->window = na->pendingWindow;
        pthread_cond_broadcast(&na->cond);
        pthread_mutex_unlock(&na->mutex);
        break;
    case APP_CMD_DESTROY:
        app->destroyRequested = 1;
        break;
    default:
        break;
    }

    if (app->onAppCmd) app->onAppCmd(app, cmd);

    switch (cmd) {
    case APP_CMD_TERM_WINDOW:
        pthread_mutex_lock(&na->mutex);
        app->window = nullptr;
        pthread_cond_broadcast(&na->cond);
        pthread_mutex_unlock(&na->mutex);
        break;
    case APP_CMD_SAVE_STATE:
        pthread_mutex_lock(&na->mutex);
        app->stateSaved = 1;
        pthread_cond_broadcast(&na->cond);
        pthread_mutex_unlock(&na->mutex);
        break;
    case APP_CMD_START:
    case APP_CMD_RESUME:
    case APP_CMD_PAUSE:
    case APP_CMD_STOP:
        pthread_mutex_lock(&na->mutex);
        na->activityState = cmd;
        pthread_cond_broadcast(&na->cond);
        pthread_mutex_unlock(&na->mutex);
        break;
    default:
        break;
    }
}

void set_input(NativeApp* na, AInputQueue* queue) {
    pthread_mutex_lock(&na->mutex);
    na->pendingInputQueue = queue;
    write_cmd(na, APP_CMD_INPUT_CHANGED);
    while (na->app.inputQueue != queue && !na->destroyed) {
        wait_cond_timeout(&na->cond, &na->mutex, 2);
    }
    pthread_mutex_unlock(&na->mutex);
}

void set_window(NativeApp* na, ANativeWindow* window) {
    pthread_mutex_lock(&na->mutex);
    na->pendingWindow = window;
    write_cmd(na, window ? APP_CMD_INIT_WINDOW : APP_CMD_TERM_WINDOW);
    while (na->app.window != window && !na->destroyed) {
        wait_cond_timeout(&na->cond, &na->mutex, 2);
    }
    pthread_mutex_unlock(&na->mutex);
}

void set_activity_state(NativeApp* na, int8_t cmd) {
    pthread_mutex_lock(&na->mutex);
    write_cmd(na, cmd);
    while (na->activityState != cmd && !na->destroyed) {
        wait_cond_timeout(&na->cond, &na->mutex, 2);
    }
    pthread_mutex_unlock(&na->mutex);
}

// The thread the app's whole life runs on, as the NDK glue has: android_main may block,
// and NativeActivity's own thread must stay free. Input and lifecycle commands are routed
// through the pipe to this thread's ALooper so UI/launcher/GL state stays single-threaded.
void* thread_main(void* param) {
    NativeApp* na = static_cast<NativeApp*>(param);
    android_app* app = &na->app;

    ALooper* looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    ALooper_addFd(looper, na->msgread, LOOPER_ID_MAIN, ALOOPER_EVENT_INPUT, nullptr,
                  app->cmdPollSource);
    pthread_mutex_lock(&na->mutex);
    app->looper = looper;
    app->running = 1;
    pthread_cond_broadcast(&na->cond);
    pthread_mutex_unlock(&na->mutex);

    app_dummy();
    android_main(app);

    // android_main is supposed to return only once the activity is gone. If it returns
    // early -- an error path out of run() -- finish the activity first and drain until it
    // is actually destroyed so NativeActivity's thread does not tear down mid-callback.
    if (!app->destroyRequested && app->activity) {
        LOGE("android_main returned before the activity was gone; finishing it");
        ANativeActivity_finish(app->activity);
        for (int i = 0; i < 200 && !app->destroyRequested; i++) {
            int events;
            android_poll_source* src;
            while (ALooper_pollOnce(10, nullptr, &events, reinterpret_cast<void**>(&src)) >= 0) {
                if (src) src->process(app, src);
            }
            usleep(5000);
        }
    }

    pthread_mutex_lock(&na->mutex);
    if (app->inputQueue) {
        AInputQueue_detachLooper(static_cast<AInputQueue*>(app->inputQueue));
        app->inputQueue = nullptr;
    }
    app->window = nullptr;
    na->destroyed = 1;
    pthread_cond_broadcast(&na->cond);
    pthread_mutex_unlock(&na->mutex);

    exit(0);
    return nullptr;
}

void on_input_created(ANativeActivity* activity, AInputQueue* queue) {
    NativeApp* na = static_cast<NativeApp*>(activity->instance);
    if (na) set_input(na, queue);
}

void on_input_destroyed(ANativeActivity* activity, AInputQueue*) {
    NativeApp* na = static_cast<NativeApp*>(activity->instance);
    if (na) set_input(na, nullptr);
}

void on_destroy(ANativeActivity* activity) {
    NativeApp* na = static_cast<NativeApp*>(activity->instance);
    if (!na) return;
    pthread_mutex_lock(&na->mutex);
    write_cmd(na, APP_CMD_DESTROY);
    while (!na->destroyed) {
        wait_cond_timeout(&na->cond, &na->mutex, 2);
        break;
    }
    pthread_mutex_unlock(&na->mutex);
}

void on_start(ANativeActivity* activity) {
    NativeApp* na = static_cast<NativeApp*>(activity->instance);
    if (na) set_activity_state(na, APP_CMD_START);
}
void on_resume(ANativeActivity* activity) {
    NativeApp* na = static_cast<NativeApp*>(activity->instance);
    if (na) set_activity_state(na, APP_CMD_RESUME);
}
void on_pause(ANativeActivity* activity) {
    NativeApp* na = static_cast<NativeApp*>(activity->instance);
    if (na) set_activity_state(na, APP_CMD_PAUSE);
}
void on_stop(ANativeActivity* activity) {
    NativeApp* na = static_cast<NativeApp*>(activity->instance);
    if (na) set_activity_state(na, APP_CMD_STOP);
}

void on_window_focus(ANativeActivity* activity, int focused) {
    NativeApp* na = static_cast<NativeApp*>(activity->instance);
    if (na) write_cmd(na, focused ? APP_CMD_GAINED_FOCUS : APP_CMD_LOST_FOCUS);
}

void on_native_window_created(ANativeActivity* activity, ANativeWindow* window) {
    NativeApp* na = static_cast<NativeApp*>(activity->instance);
    if (na) set_window(na, window);
}

void on_native_window_destroyed(ANativeActivity* activity, ANativeWindow*) {
    NativeApp* na = static_cast<NativeApp*>(activity->instance);
    if (na) set_window(na, nullptr);
}

}  // namespace

void app_dummy(void) {}

extern "C" __attribute__((visibility("default"))) void ANativeActivity_onCreate(
    ANativeActivity* activity, void* savedState, size_t savedStateSize) {
    NativeApp* na = static_cast<NativeApp*>(calloc(1, sizeof(NativeApp)));
    if (!na) return;
    pthread_mutex_init(&na->mutex, nullptr);
    pthread_cond_init(&na->cond, nullptr);

    int msgpipe[2];
    if (pipe(msgpipe) != 0) {
        LOGE("could not create pipe: %s", strerror(errno));
        free(na);
        return;
    }
    na->msgread = msgpipe[0];
    na->msgwrite = msgpipe[1];

    android_app* app = &na->app;
    activity->instance = app;
    app->activity = activity;
    app->cmdPollSource = &na->cmdPollSource;
    app->inputPollSource = &na->inputPollSource;
    na->cmdPollSource = {LOOPER_ID_MAIN, app, process_cmd};
    na->inputPollSource = {LOOPER_ID_INPUT, app, process_input};

    activity->callbacks->onDestroy = on_destroy;
    activity->callbacks->onStart = on_start;
    activity->callbacks->onResume = on_resume;
    activity->callbacks->onPause = on_pause;
    activity->callbacks->onStop = on_stop;
    activity->callbacks->onWindowFocusChanged = on_window_focus;
    activity->callbacks->onNativeWindowCreated = on_native_window_created;
    activity->callbacks->onNativeWindowDestroyed = on_native_window_destroyed;
    activity->callbacks->onInputQueueCreated = on_input_created;
    activity->callbacks->onInputQueueDestroyed = on_input_destroyed;

    if (savedState && savedStateSize) {
        app->savedState = malloc(savedStateSize);
        if (app->savedState) {
            memcpy(app->savedState, savedState, savedStateSize);
            app->savedStateSize = savedStateSize;
        }
    }

    pthread_t t;
    if (pthread_create(&t, nullptr, thread_main, na) != 0) {
        LOGE("could not start the app thread");
        return;
    }
    pthread_detach(t);

    pthread_mutex_lock(&na->mutex);
    while (!app->running) pthread_cond_wait(&na->cond, &na->mutex);
    pthread_mutex_unlock(&na->mutex);
}