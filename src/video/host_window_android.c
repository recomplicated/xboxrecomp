/*
 * The window on Android: a NativeActivity (android_native_app_glue, no Java),
 * whose thread this file's android_main is. The title runs on a thread of its
 * own, its main() with no arguments; the Vulkan renderer presents into the
 * window. Without the activity (a program started from the shell) there is no
 * window and nothing is shown.
 *
 * The app's own folder (internalDataPath) is the current directory and holds:
 *   game/       the unpacked disc
 *   env.txt     NAME=VALUE lines, set before the title starts
 *   app.log     stdout and stderr, written afresh by each start
 *   settings.ini  what the player chose in the menu
 *
 * Android's Back, or Esc, opens and closes the renderer's settings menu, which
 * takes touches; without that menu Back leaves the app, as usual.
 */
#if defined(__ANDROID__)

#include <android/input.h>
#include <android/keycodes.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/window.h>
#include <android_native_app_glue.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "host_window.h"
#include "keyboard.h"           /* src/input */
#include "xinput_xbox.h"
#include "../platform/host_log.h"
#include "../platform/recomp_exit_hook.h"

#define TITLE_STACK (64u << 20)     /* lifted code recurses on the native stack */

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static ANativeWindow *s_window;     /* NULL: none now, as in the background */
static int s_opened;                /* there has been one */
static void (*s_on_open)(void *hwnd);
static struct android_app *s_app;
static int (*volatile s_on_key)(unsigned key);
static int (*volatile s_on_event)(unsigned message, uintptr_t w, intptr_t l);
static volatile LONG s_press;       /* xbox_AndroidWindowPress's, for the window's thread */

/* ---- host_window.h -------------------------------------------------------- */

ANativeWindow *xbox_AndroidWindowAcquire(void)
{
    ANativeWindow *w;

    pthread_mutex_lock(&s_lock);
    w = s_window;
    if (w)
        ANativeWindow_acquire(w);
    pthread_mutex_unlock(&s_lock);
    return w;
}

int xbox_AndroidWindowIs(ANativeWindow *w)
{
    int same;

    pthread_mutex_lock(&s_lock);
    same = w && w == s_window;
    pthread_mutex_unlock(&s_lock);
    return same;
}

/* Not the ANativeWindow, which comes and goes: only that there is a window. */
void *xbox_FramebufferWindowHandle(void) { return s_opened ? (void *)&s_window : NULL; }

void xbox_FramebufferWindowOnOpen(void (*fn)(void *hwnd))
{
    int now;

    pthread_mutex_lock(&s_lock);
    s_on_open = fn;
    now = s_opened;
    pthread_mutex_unlock(&s_lock);
    if (now && fn)
        fn(xbox_FramebufferWindowHandle());
}

static void window_is(ANativeWindow *w)
{
    void (*fn)(void *) = NULL;

    pthread_mutex_lock(&s_lock);
    s_window = w;
    if (w && !s_opened) {
        s_opened = 1;
        fn = s_on_open;
    }
    pthread_mutex_unlock(&s_lock);
    if (fn)
        fn(xbox_FramebufferWindowHandle());
}

void xbox_FramebufferWindowOnKey(int (*fn)(unsigned key)) { s_on_key = fn; }
void xbox_FramebufferWindowOnInput(int (*fn)(unsigned message, uintptr_t w, intptr_t l)) { s_on_event = fn; }

int xbox_AndroidWindowPress(unsigned key)
{
    if (!s_app || !s_on_key)
        return 0;
    InterlockedExchange(&s_press, (LONG)key);
    ALooper_wake(s_app->looper);
    return 1;
}

int xbox_AndroidWindowDensity(void)
{
    int32_t dpi = s_app && s_app->config ? AConfiguration_getDensity(s_app->config) : 0;

    return dpi > 0 && dpi < ACONFIGURATION_DENSITY_ANY ? dpi : 320;
}

void xbox_AndroidWindowClose(void)
{
    if (s_app)
        ANativeActivity_finish(s_app->activity);
}

void xbox_FramebufferWindowSetExternal(int on) { (void)on; }
int  xbox_FramebufferWindowFullscreen(int on) { (void)on; return 1; }
void xbox_FramebufferWindowSetTitle(const uint16_t *name, int max_chars) { (void)name; (void)max_chars; }
int  xbox_FramebufferDumpBmp(const char *path) { (void)path; return -1; }
void xbox_HostFrameDone(const HostFrame *f) { (void)f; }
void xbox_HostFrameDrawing(const HostFrame *f) { (void)f; }
void xbox_HostWindowOpen(void) {}

/* ---- the pads ------------------------------------------------------------- */

static struct { int32_t device; XBOX_GAMEPAD pad; } s_pads[XBOX_MAX_CONTROLLERS];

/* The device's port: its own, or the first free one. -1: all are taken. */
static int port_of(int32_t device)
{
    int i;

    for (i = 0; i < XBOX_MAX_CONTROLLERS; i++)
        if (s_pads[i].device == device)
            return i;
    for (i = 0; i < XBOX_MAX_CONTROLLERS; i++)
        if (!s_pads[i].device) {
            s_pads[i].device = device;
            xbox_HostLog("[INPUT] pad %d is device %d\n", i, device);
            return i;
        }
    return -1;
}

static int pad_key(XBOX_GAMEPAD *p, int32_t key, int down)
{
    static const struct { int32_t key; uint16_t bit; } digital[] = {
        { AKEYCODE_DPAD_UP, XBOX_GAMEPAD_DPAD_UP }, { AKEYCODE_DPAD_DOWN, XBOX_GAMEPAD_DPAD_DOWN },
        { AKEYCODE_DPAD_LEFT, XBOX_GAMEPAD_DPAD_LEFT },
        { AKEYCODE_DPAD_RIGHT, XBOX_GAMEPAD_DPAD_RIGHT },
        { AKEYCODE_BUTTON_START, XBOX_GAMEPAD_START }, { AKEYCODE_BUTTON_SELECT, XBOX_GAMEPAD_BACK },
        { AKEYCODE_BUTTON_THUMBL, XBOX_GAMEPAD_LEFT_THUMB },
        { AKEYCODE_BUTTON_THUMBR, XBOX_GAMEPAD_RIGHT_THUMB },
    };
    static const struct { int32_t key; int button; } analog[] = {
        { AKEYCODE_BUTTON_A, XBOX_BUTTON_A }, { AKEYCODE_BUTTON_B, XBOX_BUTTON_B },
        { AKEYCODE_BUTTON_X, XBOX_BUTTON_X }, { AKEYCODE_BUTTON_Y, XBOX_BUTTON_Y },
        { AKEYCODE_BUTTON_L1, XBOX_BUTTON_WHITE }, { AKEYCODE_BUTTON_R1, XBOX_BUTTON_BLACK },
        { AKEYCODE_BUTTON_L2, XBOX_BUTTON_LTRIGGER }, { AKEYCODE_BUTTON_R2, XBOX_BUTTON_RTRIGGER },
    };
    size_t i;

    for (i = 0; i < sizeof digital / sizeof *digital; i++)
        if (digital[i].key == key) {
            p->wButtons = down ? p->wButtons | digital[i].bit : p->wButtons & ~digital[i].bit;
            return 1;
        }
    for (i = 0; i < sizeof analog / sizeof *analog; i++)
        if (analog[i].key == key) {
            p->bAnalogButtons[analog[i].button] = down ? 255 : 0;
            return 1;
        }
    return 0;
}

static int16_t stick(float v)
{
    return (int16_t)(v >= 1.0f ? 32767.0f : v <= -1.0f ? -32768.0f : v * 32767.0f);
}

static void pad_axes(XBOX_GAMEPAD *p, const AInputEvent *ev)
{
#define AXIS(a) AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_##a, 0)
    float lt = AXIS(LTRIGGER), rt = AXIS(RTRIGGER), x = AXIS(HAT_X), y = AXIS(HAT_Y);

    if (AXIS(BRAKE) > lt)
        lt = AXIS(BRAKE);
    if (AXIS(GAS) > rt)
        rt = AXIS(GAS);
    p->sThumbLX = stick(AXIS(X));
    p->sThumbLY = stick(-AXIS(Y));
    p->sThumbRX = stick(AXIS(Z));
    p->sThumbRY = stick(-AXIS(RZ));
    p->bAnalogButtons[XBOX_BUTTON_LTRIGGER] = (uint8_t)(lt * 255.0f);
    p->bAnalogButtons[XBOX_BUTTON_RTRIGGER] = (uint8_t)(rt * 255.0f);
    p->wButtons &= ~(XBOX_GAMEPAD_DPAD_UP | XBOX_GAMEPAD_DPAD_DOWN | XBOX_GAMEPAD_DPAD_LEFT
                     | XBOX_GAMEPAD_DPAD_RIGHT);
    p->wButtons |= (y < -0.5f ? XBOX_GAMEPAD_DPAD_UP : 0) | (y > 0.5f ? XBOX_GAMEPAD_DPAD_DOWN : 0)
                 | (x < -0.5f ? XBOX_GAMEPAD_DPAD_LEFT : 0) | (x > 0.5f ? XBOX_GAMEPAD_DPAD_RIGHT : 0);
#undef AXIS
}

static volatile int s_pad_there;    /* xbox_AndroidPadThere's */

int xbox_AndroidPadThere(void) { return s_pad_there; }

/* android.view.InputDevice's list. On the window's thread, which Java does not know. */
static int look_for_pads(void)
{
    JavaVM *vm = s_app->activity->vm;
    JNIEnv *env = NULL;
    jclass device;
    jintArray ids;
    jmethodID get, sources;
    jint id, is, n, i;
    int found = 0;

    if ((*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK)
        return 0;
    if ((*env)->PushLocalFrame(env, 64) == 0) {
        device = (*env)->FindClass(env, "android/view/InputDevice");
        get = (*env)->GetStaticMethodID(env, device, "getDevice", "(I)Landroid/view/InputDevice;");
        sources = (*env)->GetMethodID(env, device, "getSources", "()I");
        ids = (*env)->CallStaticObjectMethod(env, device, (*env)->GetStaticMethodID(
                                                 env, device, "getDeviceIds", "()[I"));
        n = ids ? (*env)->GetArrayLength(env, ids) : 0;
        for (i = 0; i < n && !found; i++) {
            jobject one;

            (*env)->GetIntArrayRegion(env, ids, i, 1, &id);
            one = (*env)->CallStaticObjectMethod(env, device, get, id);
            is = one ? (*env)->CallIntMethod(env, one, sources) : 0;
            found = (is & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD
                 || (is & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK;
            (*env)->DeleteLocalRef(env, one);
        }
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionDescribe(env);
            (*env)->ExceptionClear(env);
        }
        (*env)->PopLocalFrame(env, NULL);
    }
    (*vm)->DetachCurrentThread(vm);
    return found;
}

/* ---- the renderer's keys, and the menu's touches ---------------------------- */

static int host_key(const AInputEvent *ev)
{
    int32_t code = AKeyEvent_getKeyCode(ev);
    int (*fn)(unsigned) = s_on_key;
    unsigned key = code == AKEYCODE_BACK || code == AKEYCODE_ESCAPE ? VK_ESCAPE
                 : code >= AKEYCODE_F1 && code <= AKEYCODE_F12 ? VK_F1 + (unsigned)(code - AKEYCODE_F1)
                 : 0;

    if (!key || !fn)
        return 0;
    if (AKeyEvent_getAction(ev) != AKEY_EVENT_ACTION_DOWN || AKeyEvent_getRepeatCount(ev))
        return key == VK_ESCAPE;        /* or its release leaves the app */
    if (key == VK_ESCAPE)
        s_pad_there = look_for_pads();
    return fn(key);
}

/* The first finger is the mouse with its left button. */
static int touch(const AInputEvent *ev)
{
    int (*fn)(unsigned, uintptr_t, intptr_t) = s_on_event;
    int32_t action = AMotionEvent_getAction(ev) & AMOTION_EVENT_ACTION_MASK;
    unsigned message = action == AMOTION_EVENT_ACTION_DOWN ? WM_LBUTTONDOWN
                     : action == AMOTION_EVENT_ACTION_UP
                       || action == AMOTION_EVENT_ACTION_CANCEL ? WM_LBUTTONUP
                     : action == AMOTION_EVENT_ACTION_MOVE ? WM_MOUSEMOVE : 0;

    if (!message || !fn)
        return 0;
    return fn(message, 0, (intptr_t)(uint32_t)MAKELONG((int)AMotionEvent_getX(ev, 0),
                                                       (int)AMotionEvent_getY(ev, 0)));
}

static int32_t on_input(struct android_app *app, AInputEvent *ev)
{
    int32_t source = AInputEvent_getSource(ev), type = AInputEvent_getType(ev);
    int is_pad = (source & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD
              || (source & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK;
    int port, took = 1;

    (void)app;
    if (type == AINPUT_EVENT_TYPE_KEY && host_key(ev))
        return 1;
    if (type == AINPUT_EVENT_TYPE_MOTION && (source & AINPUT_SOURCE_CLASS_POINTER))
        return touch(ev);
    if (!is_pad)
        return 0;
    port = port_of(AInputEvent_getDeviceId(ev));
    if (port < 0)
        return 0;
    if (type == AINPUT_EVENT_TYPE_KEY)
        took = pad_key(&s_pads[port].pad, AKeyEvent_getKeyCode(ev),
                       AKeyEvent_getAction(ev) == AKEY_EVENT_ACTION_DOWN);
    else
        pad_axes(&s_pads[port].pad, ev);
    xbox_InputPadSet((DWORD)port, &s_pads[port].pad);
    return took;
}

/* ---- the activity --------------------------------------------------------- */

/* The status bar, the navigation bar and a tablet's taskbar: gone until a swipe from
 * the edge, which shows them for a moment. On the activity's own thread only. */
static void hide_bars(ANativeActivity *activity)
{
    JNIEnv *env = activity->env;
    jobject window, bars = NULL;
    jclass types;
    jint all;

    if ((*env)->PushLocalFrame(env, 16) != 0)
        return;
#define METHOD(o, name, sig) (*env)->GetMethodID(env, (*env)->GetObjectClass(env, o), name, sig)
    window = (*env)->CallObjectMethod(env, activity->clazz,
                                      METHOD(activity->clazz, "getWindow", "()Landroid/view/Window;"));
    if (window)
        bars = (*env)->CallObjectMethod(env, window, METHOD(window, "getInsetsController",
                                                            "()Landroid/view/WindowInsetsController;"));
    types = bars ? (*env)->FindClass(env, "android/view/WindowInsets$Type") : NULL;
    if (types) {
        all = (*env)->CallStaticIntMethod(env, types,
                                          (*env)->GetStaticMethodID(env, types, "systemBars", "()I"));
        (*env)->CallVoidMethod(env, bars, METHOD(bars, "setSystemBarsBehavior", "(I)V"),
                               2 /* BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE */);
        (*env)->CallVoidMethod(env, bars, METHOD(bars, "hide", "(I)V"), all);
    }
#undef METHOD
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
    }
    (*env)->PopLocalFrame(env, NULL);
}

static void (*s_glue_focus)(ANativeActivity *activity, int focused);

/* At the start, and back from another app or a dialog, which may have shown them. */
static void on_focus(ANativeActivity *activity, int focused)
{
    if (focused)
        hide_bars(activity);
    s_glue_focus(activity, focused);
}

static void on_command(struct android_app *app, int32_t cmd)
{
    if (cmd == APP_CMD_INIT_WINDOW)
        window_is(app->window);
    else if (cmd == APP_CMD_TERM_WINDOW)
        window_is(NULL);
}

static void environment(void)
{
    char line[1024], *eq;
    FILE *f = fopen("env.txt", "r");

    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        eq = strchr(line, '=');
        if (!eq || line[0] == '#')
            continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
    }
    fclose(f);
}

extern int main(int argc, char **argv) __attribute__((weak));

static void *title(void *arg)
{
    static char name[] = "title", dir_option[] = "--game-dir", dir[] = "game";
    char *argv[] = { name, dir_option, dir, NULL };

    (void)arg;
    xbox_HostLog("[HOST] the title returned %d\n", main ? main(3, argv) : -1);
    recomp_exit_hook_run("the title returned");
    xbox_HostLogFlush();
    fflush(NULL);
    _exit(0);
}

void android_main(struct android_app *app)
{
    pthread_attr_t attr;
    pthread_t th;
    int log;

    s_app = app;
    if (chdir(app->activity->internalDataPath) != 0)
        __android_log_print(ANDROID_LOG_ERROR, "xboxrecomp", "no %s", app->activity->internalDataPath);
    log = open("app.log", O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0600);
    if (log >= 0) {
        dup2(log, 1);
        dup2(log, 2);
        close(log);
    }
    environment();
    ANativeActivity_setWindowFlags(app->activity,
                                   AWINDOW_FLAG_KEEP_SCREEN_ON | AWINDOW_FLAG_FULLSCREEN, 0);
    s_glue_focus = app->activity->callbacks->onWindowFocusChanged;
    app->activity->callbacks->onWindowFocusChanged = on_focus;
    app->onAppCmd = on_command;
    app->onInputEvent = on_input;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, TITLE_STACK);
    pthread_create(&th, &attr, title, NULL);
    pthread_attr_destroy(&attr);
    while (!app->destroyRequested) {
        struct android_poll_source *source = NULL;
        int (*fn)(unsigned) = s_on_key;
        LONG key = InterlockedExchange(&s_press, 0);

        if (key && fn)
            fn((unsigned)key);
        if (ALooper_pollOnce(-1, NULL, NULL, (void **)&source) >= 0 && source)
            source->process(app, source);
    }
    /* Lifted code cannot be stopped mid-flight: closing the app ends the process. */
    recomp_exit_hook_run("the app was closed");
    xbox_HostLogFlush();
    fflush(NULL);
    _exit(0);
}

#endif /* __ANDROID__ */
