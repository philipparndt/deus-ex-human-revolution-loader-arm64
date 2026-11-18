// Input recording and playback for repeatable test runs.
//
//   DX64_INPUT_REC=<file>   records from the start (menus, loading a save, playing);
//                           F7 or F13 stops and writes the file (also written at exit)
//   DX64_INPUT_PLAY=<file>  plays the recording back from the start (F7 aborts)
//   DX64_INPUT_HOTKEY=1     start recording / playback with F7 instead of at launch
//
// Every event the game takes from -[NSApplication nextEventMatchingMask:...] is
// recorded as its serialized CGEvent (keys, modifiers, mouse buttons, movement
// with deltas, scroll wheel) with the time since the start. Playback posts the
// same events to the application queue at the same offsets, retargeted to the
// game's window. The game itself is not deterministic, so the run is a close
// replay of the movement, not a bit-exact one.
#include "x64.h"

#include <ApplicationServices/ApplicationServices.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <unistd.h>

#define KEY_F7 98
#define KEY_F13 105

struct rec {
    double t;
    uint64_t frame; // frames presented when it happened (0: unknown)
    CFDataRef data;
};
extern _Atomic uint64_t g_frames_total;
static uint64_t g_f0;

static int g_mode; // 0 off, 1 record, 2 play
static const char *g_path;
static int g_recording;
static double g_t0;
static struct rec *g_recs;
static int g_nrecs, g_cap;
static volatile int g_playing;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

// DX64_INPUT_BENCH=<seconds>: frame times from that point of the recording until the
// end of the playback are summarized; DX64_INPUT_EXIT=1 quits the game afterwards.
#define BENCH_MAX 65536
static float g_bench[BENCH_MAX];
static _Atomic int g_bench_n, g_bench_on;

void input_frame(uint64_t ns) {
    if (!g_bench_on)
        return;
    int i = g_bench_n++;
    if (i < BENCH_MAX)
        g_bench[i] = ns / 1e6f;
}

static int fcmp(const void *a, const void *b) {
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

static void bench_report(double secs) {
    int n = g_bench_n < BENCH_MAX ? g_bench_n : BENCH_MAX;
    if (!n)
        return;
    float *v = malloc(n * sizeof *v);
    memcpy(v, g_bench, n * sizeof *v);
    qsort(v, n, sizeof *v, fcmp);
    int c33 = 0, c50 = 0, c100 = 0;
    double sum = 0, over = 0;
    for (int i = 0; i < n; i++) {
        sum += v[i];
        c33 += v[i] > 33.4f, c50 += v[i] > 50, c100 += v[i] > 100;
        if (v[i] > 33.4f)
            over += v[i] - 16.7;
    }
    dlog("bench: %d frames in %.1f s: %.1f fps, avg %.1f ms, p50 %.1f p90 %.1f p99 %.1f max %.1f, "
         ">33ms %d >50ms %d >100ms %d, stutter %.2f s\n",
         n, secs, n / secs, sum / n, v[n / 2], v[n * 9 / 10], v[n * 99 / 100], v[n - 1], c33, c50, c100,
         over / 1000);
    free(v);
}

static double now_s(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
}

#define MSG(ret, ...) ((ret(*)(id, SEL, ##__VA_ARGS__))objc_msgSend)

static bool wanted(CGEventType t) {
    switch (t) {
    case kCGEventKeyDown:
    case kCGEventKeyUp:
    case kCGEventFlagsChanged:
    case kCGEventMouseMoved:
    case kCGEventLeftMouseDown:
    case kCGEventLeftMouseUp:
    case kCGEventRightMouseDown:
    case kCGEventRightMouseUp:
    case kCGEventLeftMouseDragged:
    case kCGEventRightMouseDragged:
    case kCGEventOtherMouseDown:
    case kCGEventOtherMouseUp:
    case kCGEventOtherMouseDragged:
    case kCGEventScrollWheel:
        return true;
    default:
        return false;
    }
}

static void save(void) {
    FILE *f = fopen(g_path, "w");
    if (!f) {
        dlog("input: cannot write %s\n", g_path);
        return;
    }
    for (int i = 0; i < g_nrecs; i++) {
        fprintf(f, "%.6f %llu ", g_recs[i].t, (unsigned long long)g_recs[i].frame);
        const uint8_t *b = CFDataGetBytePtr(g_recs[i].data);
        for (CFIndex k = 0; k < CFDataGetLength(g_recs[i].data); k++)
            fprintf(f, "%02x", b[k]);
        fputc('\n', f);
    }
    fclose(f);
    dlog("input: %d events (%.1f s) written to %s\n", g_nrecs, g_nrecs ? g_recs[g_nrecs - 1].t : 0.0, g_path);
}

static void load(void) {
    FILE *f = fopen(g_path, "r");
    if (!f) {
        dlog("input: cannot read %s\n", g_path);
        return;
    }
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, f) > 0) {
        char *sp = strchr(line, ' ');
        if (!sp)
            continue;
        double t = atof(line);
        uint64_t frame = 0;
        char *sp2 = strchr(sp + 1, ' ');
        if (sp2) { // "t frame hex" (older files: "t hex")
            frame = strtoull(sp + 1, NULL, 10);
            sp = sp2;
        }
        size_t n = strspn(sp + 1, "0123456789abcdef") / 2;
        uint8_t *b = malloc(n);
        for (size_t k = 0; k < n; k++)
            sscanf(sp + 1 + 2 * k, "%2hhx", &b[k]);
        if (g_nrecs == g_cap) {
            g_cap = g_cap ? g_cap * 2 : 1024;
            g_recs = realloc(g_recs, g_cap * sizeof *g_recs);
        }
        g_recs[g_nrecs].t = t;
        g_recs[g_nrecs].frame = frame;
        g_recs[g_nrecs].data = CFDataCreate(NULL, b, n);
        g_nrecs++;
        free(b);
    }
    free(line);
    fclose(f);
    dlog("input: %d events (%.1f s) loaded from %s; press F7 in game to play\n", g_nrecs,
         g_nrecs ? g_recs[g_nrecs - 1].t : 0.0, g_path);
}

static int64_t game_window(id app) {
    id win = MSG(id)(app, sel_registerName("keyWindow"));
    if (!win)
        win = MSG(id)(app, sel_registerName("mainWindow"));
    return win ? MSG(long)(win, sel_registerName("windowNumber")) : 0;
}

// Played-back events only reach the game while its window is active (a benchmark
// started from a terminal leaves the terminal in front).
static void activate_main(void *app) {
    ((void (*)(id, SEL, BOOL))objc_msgSend)((id)app, sel_registerName("activateIgnoringOtherApps:"), YES);
    id win = MSG(id)((id)app, sel_registerName("mainWindow"));
    if (win)
        ((void (*)(id, SEL, id))objc_msgSend)(win, sel_registerName("makeKeyAndOrderFront:"), nil);
}

static void *player(void *arg) {
    (void)arg;
    pthread_setname_np("dx64-input-play");
    id app = MSG(id)((id)objc_getClass("NSApplication"), sel_registerName("sharedApplication"));
    Class nsevent = objc_getClass("NSEvent");
    SEL with_cg = sel_registerName("eventWithCGEvent:");
    SEL post = sel_registerName("postEvent:atStart:");
    double t0 = now_s(), waited = 0, anchor_real = t0, anchor_rec = 0;
    // frames are counted from the first event on (the recording may start with an idle menu)
    uint64_t af_real = 0, af_rec = 0;
    bool fanchor = false;
    int64_t wn = 0;
    dlog("input: playback of %d events started\n", g_nrecs);
    const char *bs = getenv("DX64_INPUT_BENCH");
    double bench_t = bs ? atof(bs) : -1, bench_start = 0;
    int i;
    for (i = 0; i < g_nrecs && g_playing; i++) {
        // An event is due when the game has presented as many frames as when it was
        // recorded (a slower start or load delays it) and at least as much time has
        // passed since the previous one as in the recording.
        // schedule against an anchor that moves whenever frames held an event back
        double due = anchor_real + (g_recs[i].t - anchor_rec);
        while (g_playing) {
            double d = due - now_s();
            bool frames_ok = !fanchor || g_recs[i].frame < af_rec ||
                             g_frames_total - af_real >= g_recs[i].frame - af_rec;
            if (d <= 0 && frames_ok)
                break;
            if (d <= 0)
                waited += 0.002;
            usleep(d > 0.002 ? (useconds_t)(fmin(d, 0.05) * 1e6) : 2000);
        }
        if (!fanchor || now_s() - due > 0.005) {
            anchor_real = now_s();
            anchor_rec = g_recs[i].t;
            af_real = g_frames_total;
            af_rec = g_recs[i].frame;
            fanchor = g_recs[i].frame != 0;
        }
        if (bench_t >= 0 && !g_bench_on && g_recs[i].t >= bench_t) {
            bench_start = now_s();
            g_bench_on = 1;
            dlog("input: benchmark started at event %d\n", i);
        }
        static double last_act;
        if (now_s() - last_act > 1 && !MSG(BOOL)(app, sel_registerName("isActive"))) {
            last_act = now_s();
            dispatch_async_f(dispatch_get_main_queue(), app, activate_main);
            dlog("input: game window not active, activating\n");
        }
        CGEventRef e = CGEventCreateFromData(NULL, g_recs[i].data);
        if (!e)
            continue;
        if (!wn)
            wn = game_window(app);
        CGEventSetTimestamp(e, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        if (wn) {
            CGEventSetIntegerValueField(e, kCGMouseEventWindowUnderMousePointer, wn);
            CGEventSetIntegerValueField(e, kCGMouseEventWindowUnderMousePointerThatCanHandleThisEvent, wn);
        }
        id ev = ((id(*)(Class, SEL, CGEventRef))objc_msgSend)(nsevent, with_cg, e);
        if (ev)
            ((void (*)(id, SEL, id, BOOL))objc_msgSend)(app, post, ev, NO);
        CFRelease(e);
    }
    dlog("input: playback %s after %d events, %.1f s (%.1f s waiting for frames)\n",
         g_playing ? "finished" : "aborted", i, now_s() - t0, waited);
    if (g_bench_on) {
        g_bench_on = 0;
        bench_report(now_s() - bench_start);
    }
    g_playing = 0;
    if (getenv("DX64_INPUT_EXIT")) {
        dlog("input: exiting after playback\n");
        fflush(NULL);
        _exit(0);
    }
    return NULL;
}

static void start_play(void) {
    g_playing = 1;
    pthread_t t;
    pthread_create(&t, NULL, player, NULL);
    pthread_detach(t);
}

bool input_event(id ev) {
    static int started;
    if (g_mode && !started && !getenv("DX64_INPUT_HOTKEY")) {
        started = 1;
        if (g_mode == 1) {
            g_t0 = now_s();
            g_f0 = g_frames_total;
            g_recording = 1;
            dlog("input: recording to %s from the start (F7 stops)\n", g_path);
        } else if (g_nrecs)
            start_play();
    }
    if (!g_mode)
        return false;
    // "<file>.stop" ends a recording (or playback) from outside (no F keys needed)
    static unsigned polls;
    if ((g_recording || g_playing) && ++polls % 64 == 0) {
        char stop[1100];
        snprintf(stop, sizeof stop, "%s.stop", g_path);
        if (!access(stop, F_OK)) {
            unlink(stop);
            pthread_mutex_lock(&g_lock);
            if (g_recording) {
                g_recording = 0;
                save();
            }
            g_playing = 0;
            pthread_mutex_unlock(&g_lock);
        }
    }
    if (!ev)
        return false;
    CGEventRef cg = MSG(CGEventRef)(ev, sel_registerName("CGEvent"));
    if (!cg)
        return false;
    CGEventType type = CGEventGetType(cg);
    bool f7 = (type == kCGEventKeyDown || type == kCGEventKeyUp) &&
              (CGEventGetIntegerValueField(cg, kCGKeyboardEventKeycode) == KEY_F7 ||
               CGEventGetIntegerValueField(cg, kCGKeyboardEventKeycode) == KEY_F13);
    if (f7) {
        if (type == kCGEventKeyDown && !CGEventGetIntegerValueField(cg, kCGKeyboardEventAutorepeat)) {
            pthread_mutex_lock(&g_lock);
            if (g_mode == 1) {
                if (!g_recording) {
                    for (int i = 0; i < g_nrecs; i++)
                        CFRelease(g_recs[i].data);
                    g_nrecs = 0;
                    g_t0 = now_s();
                    g_f0 = g_frames_total;
                    g_recording = 1;
                    dlog("input: recording to %s (F7 stops)\n", g_path);
                } else {
                    g_recording = 0;
                    save();
                }
            } else if (g_mode == 2) {
                if (!g_playing)
                    start_play();
                else
                    g_playing = 0;
            }
            pthread_mutex_unlock(&g_lock);
        }
        return true;
    }
    if (g_recording && wanted(type)) {
        pthread_mutex_lock(&g_lock);
        if (g_nrecs == g_cap) {
            g_cap = g_cap ? g_cap * 2 : 1024;
            g_recs = realloc(g_recs, g_cap * sizeof *g_recs);
        }
        g_recs[g_nrecs].t = now_s() - g_t0;
        g_recs[g_nrecs].frame = g_frames_total - g_f0;
        g_recs[g_nrecs].data = CGEventCreateData(NULL, cg);
        g_nrecs++;
        pthread_mutex_unlock(&g_lock);
    }
    return false;
}

bool input_active(void) {
    return g_mode != 0;
}

static void save_at_exit(void) {
    if (g_recording) {
        g_recording = 0;
        save();
    }
}

void input_init(void) {
    if ((g_path = getenv("DX64_INPUT_REC"))) {
        g_mode = 1;
        atexit(save_at_exit);
        dlog("input: F7 starts recording to %s\n", g_path);
    } else if ((g_path = getenv("DX64_INPUT_PLAY"))) {
        g_mode = 2;
        load();
    }
}
