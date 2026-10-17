// Autoplay (DXH_AUTOPLAY=<script>): a bot thread drives the game with synthetic
// keyboard/mouse input, takes screenshots and watches for hangs, so long test
// sessions run unattended. Input goes through the normal NSEvent -> Carbon
// translation (cb_bot_inject); real input is ignored meanwhile and the mouse is
// never grabbed or warped.
//
// Script: one command per line, '#' comments.
//   wait SECS                    sleep
//   key NAME [HOLD]              press and release (HOLD seconds, default 0.08)
//   down NAME / up NAME          hold / release a key
//   cursor FX FY                 virtual cursor at a fraction of the game window
//   click [left|right] [HOLD]    mouse click at the virtual cursor
//   look DX DY [SECS]            relative mouse motion spread over SECS (0.3)
//   shot NAME                    screenshot (presented frame, else front window)
//   wander SECS                  random play: walk, look, jump, crouch, use, shoot
//   waitframes N [TIMEOUT]       wait until N more frames were presented
//   repeat N ... end             loop (N = 0: forever)
//   log TEXT / quit
// Screen-aware commands (text recognition of the presented frame, Vision):
//   start [TIMEOUT]              from launch (or any menu) into the game: waits through the
//                                intro, clicks "SPIEL FORTSETZEN", waits for loading (600 s)
//   play MINUTES                 start, then play: head for the objective marker, use doors
//                                ("E Benutzen"), detour around obstacles, recover from menus,
//                                dialogs and death (load the last save); writes report.txt
//                                (waypoints reached, deaths, stuck, health, ...)
//   waitfor "TEXT[|TEXT]" [S]    wait until one of the texts is on screen (120 s)
//   menu "TEXT" [S]              click the menu entry / button with this text, verified
//   state                        log the recognised screen (menu, loading, in game, ...)
//   ocr / ocrlog SECS            log the text on screen (once / every 2 s)
//   replay FILE                  play back input recorded with DXH_AUTOPLAY_RECORD
// Env: DXH_AUTOPLAY_OUT (screenshot dir, default .), DXH_AUTOPLAY_SEED,
// DXH_AUTOPLAY_HANG (seconds without a frame before exiting with 86, default 120,
// 0 = off), DXH_AUTOPLAY_SHOTS (seconds between automatic screenshots, 0 = off),
// DXH_AUTOPLAY_RECORD=<file> (record the player's input; works without a script).
// The game never needs to be in front: it is not told when it loses the focus
// (carbon_event.m, carbon_window.m), so the player can work in other apps.
#import "carbon_internal.h"
#include "autoplay_vision.h"
#include "cpu.h"

#include <IOKit/hid/IOHIDUsageTables.h>

#include <pthread.h>
#include <stdatomic.h>
#include <math.h>
#include <unistd.h>

extern bool cb_bot;
extern NSEventModifierFlags cb_bot_flags;
extern NSUInteger cb_bot_buttons;
extern CGPoint cb_bot_mouse;
void cb_bot_inject(NSEvent *e, float dx, float dy);
extern _Atomic uint64_t gl_frames;                         // gl_cgl.c
uint8_t *gl_capture_frame(int *w, int *h, double timeout); // gl_cgl.c

static const char *out_dir = ".";
static int shot_no;
static pthread_mutex_t shot_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t rng;

static uint32_t rnd(void) {
    rng = rng * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(rng >> 33);
}
static double frand(double lo, double hi) { return lo + (hi - lo) * (rnd() / 2147483648.0); }
static void sleep_s(double s) {
    if (s > 0) usleep((useconds_t)(s * 1e6));
}

// --- keys ---------------------------------------------------------------------------------------------------

static const struct {
    const char *name;
    unsigned short code;
} keys[] = {
    {"a", kVK_ANSI_A}, {"b", kVK_ANSI_B}, {"c", kVK_ANSI_C}, {"d", kVK_ANSI_D}, {"e", kVK_ANSI_E},
    {"f", kVK_ANSI_F}, {"g", kVK_ANSI_G}, {"h", kVK_ANSI_H}, {"i", kVK_ANSI_I}, {"j", kVK_ANSI_J},
    {"k", kVK_ANSI_K}, {"l", kVK_ANSI_L}, {"m", kVK_ANSI_M}, {"n", kVK_ANSI_N}, {"o", kVK_ANSI_O},
    {"p", kVK_ANSI_P}, {"q", kVK_ANSI_Q}, {"r", kVK_ANSI_R}, {"s", kVK_ANSI_S}, {"t", kVK_ANSI_T},
    {"u", kVK_ANSI_U}, {"v", kVK_ANSI_V}, {"w", kVK_ANSI_W}, {"x", kVK_ANSI_X}, {"y", kVK_ANSI_Y},
    {"z", kVK_ANSI_Z}, {"0", kVK_ANSI_0}, {"1", kVK_ANSI_1}, {"2", kVK_ANSI_2}, {"3", kVK_ANSI_3},
    {"4", kVK_ANSI_4}, {"5", kVK_ANSI_5}, {"6", kVK_ANSI_6}, {"7", kVK_ANSI_7}, {"8", kVK_ANSI_8},
    {"9", kVK_ANSI_9}, {"return", kVK_Return}, {"enter", kVK_ANSI_KeypadEnter}, {"esc", kVK_Escape},
    {"space", kVK_Space}, {"tab", kVK_Tab}, {"backspace", kVK_Delete}, {"up", kVK_UpArrow},
    {"down", kVK_DownArrow}, {"left", kVK_LeftArrow}, {"right", kVK_RightArrow}, {"shift", kVK_Shift},
    {"ctrl", kVK_Control}, {"alt", kVK_Option}, {"cmd", kVK_Command}, {"f1", kVK_F1}, {"f2", kVK_F2},
    {"f3", kVK_F3}, {"f4", kVK_F4}, {"f5", kVK_F5}, {"f6", kVK_F6}, {"f7", kVK_F7}, {"f8", kVK_F8},
    {"f9", kVK_F9}, {"f10", kVK_F10}, {"f11", kVK_F11}, {"f12", kVK_F12},
};

static int key_code(const char *name) {
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++)
        if (!strcasecmp(name, keys[i].name)) return keys[i].code;
    return -1;
}

static NSEventModifierFlags modifier_bit(unsigned short code) {
    switch (code) {
    case kVK_Shift: return NSEventModifierFlagShift | 0x2;
    case kVK_Control: return NSEventModifierFlagControl | 0x1;
    case kVK_Option: return NSEventModifierFlagOption | 0x20;
    case kVK_Command: return NSEventModifierFlagCommand | 0x8;
    default: return 0;
    }
}

// In-game input is read from IOHIDManager (iokit.c), menus from Carbon events:
// every key/button/motion goes to both.
bool hid_bot_value(uint32_t page, uint32_t usage, int32_t value);

static uint32_t hid_usage(unsigned short code) {
    static const struct {
        unsigned short vk;
        uint8_t usage;
    } map[] = {
        {kVK_ANSI_A, 0x04}, {kVK_ANSI_B, 0x05}, {kVK_ANSI_C, 0x06}, {kVK_ANSI_D, 0x07}, {kVK_ANSI_E, 0x08},
        {kVK_ANSI_F, 0x09}, {kVK_ANSI_G, 0x0a}, {kVK_ANSI_H, 0x0b}, {kVK_ANSI_I, 0x0c}, {kVK_ANSI_J, 0x0d},
        {kVK_ANSI_K, 0x0e}, {kVK_ANSI_L, 0x0f}, {kVK_ANSI_M, 0x10}, {kVK_ANSI_N, 0x11}, {kVK_ANSI_O, 0x12},
        {kVK_ANSI_P, 0x13}, {kVK_ANSI_Q, 0x14}, {kVK_ANSI_R, 0x15}, {kVK_ANSI_S, 0x16}, {kVK_ANSI_T, 0x17},
        {kVK_ANSI_U, 0x18}, {kVK_ANSI_V, 0x19}, {kVK_ANSI_W, 0x1a}, {kVK_ANSI_X, 0x1b}, {kVK_ANSI_Y, 0x1c},
        {kVK_ANSI_Z, 0x1d}, {kVK_ANSI_1, 0x1e}, {kVK_ANSI_2, 0x1f}, {kVK_ANSI_3, 0x20}, {kVK_ANSI_4, 0x21},
        {kVK_ANSI_5, 0x22}, {kVK_ANSI_6, 0x23}, {kVK_ANSI_7, 0x24}, {kVK_ANSI_8, 0x25}, {kVK_ANSI_9, 0x26},
        {kVK_ANSI_0, 0x27}, {kVK_Return, 0x28}, {kVK_Escape, 0x29}, {kVK_Delete, 0x2a}, {kVK_Tab, 0x2b},
        {kVK_Space, 0x2c}, {kVK_F1, 0x3a}, {kVK_F2, 0x3b}, {kVK_F3, 0x3c}, {kVK_F4, 0x3d}, {kVK_F5, 0x3e},
        {kVK_F6, 0x3f}, {kVK_F7, 0x40}, {kVK_F8, 0x41}, {kVK_F9, 0x42}, {kVK_F10, 0x43}, {kVK_F11, 0x44},
        {kVK_F12, 0x45}, {kVK_RightArrow, 0x4f}, {kVK_LeftArrow, 0x50}, {kVK_DownArrow, 0x51},
        {kVK_UpArrow, 0x52}, {kVK_ANSI_KeypadEnter, 0x58}, {kVK_Control, 0xe0}, {kVK_Shift, 0xe1},
        {kVK_Option, 0xe2}, {kVK_Command, 0xe3},
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (map[i].vk == code) return map[i].usage;
    return 0;
}

static void key_event(unsigned short code, bool down) {
    uint32_t u = hid_usage(code);
    if (u) hid_bot_value(kHIDPage_KeyboardOrKeypad, u, down);
    cb_on_main(^{
      @autoreleasepool {
          CGEventRef ce = CGEventCreateKeyboardEvent(NULL, code, down);
          NSEventModifierFlags bit = modifier_bit(code);
          if (bit) {
              if (down) cb_bot_flags |= bit;
              else cb_bot_flags &= ~bit;
              CGEventSetType(ce, kCGEventFlagsChanged);
          }
          CGEventSetFlags(ce, (CGEventFlags)cb_bot_flags);
          NSEvent *e = [NSEvent eventWithCGEvent:ce];
          CFRelease(ce);
          if (getenv("DXH_BOT_TRACE")) {
              CBWindow *kw = cb_key_window();
              LOGI("bot-trace: key %u %s, app active %d, NS key window %p, target window %#x", code, down ? "down" : "up",
                   NSApp.isActive, NSApp.keyWindow, kw ? cb_handle(kw) : 0);
          }
          if (e) cb_bot_inject(e, 0, 0);
      }
    });
}

// --- mouse --------------------------------------------------------------------------------------------------

// The game's window: the largest visible Carbon window (main thread).
static NSWindow *game_window(void) {
    NSWindow *best = nil;
    double area = 0;
    for (NSWindow *w in [NSApp windows]) {
        if (!w.isVisible || !cb_window_for_ns(w)) continue;
        double a = w.frame.size.width * w.frame.size.height;
        if (a > area) area = a, best = w;
    }
    return best;
}

static void mouse_event(NSEventType type, float dx, float dy, int clicks) {
    cb_on_main(^{
      @autoreleasepool {
          NSWindow *w = game_window();
          NSPoint g = cb_global_to_ns(cb_bot_mouse);
          NSPoint p = w ? [w convertPointFromScreen:g] : g;
          NSEvent *e = [NSEvent mouseEventWithType:type location:p modifierFlags:cb_bot_flags
                                         timestamp:[[NSProcessInfo processInfo] systemUptime]
                                      windowNumber:w ? w.windowNumber : 0 context:nil eventNumber:0
                                        clickCount:clicks pressure:clicks ? 1.0f : 0.0f];
          if (e) cb_bot_inject(e, dx, dy);
      }
    });
}

static void set_cursor(double fx, double fy) {
    cb_on_main(^{
      NSWindow *w = game_window();
      CBWindow *cw = w ? cb_window_for_ns(w) : nil;
      if (!cw) return;
      CGRect c = cb_window_content_global(cw);
      cb_bot_mouse = CGPointMake(c.origin.x + fx * c.size.width, c.origin.y + fy * c.size.height);
    });
    mouse_event(NSEventTypeMouseMoved, 0, 0, 0);
}

// Cursor at a fraction of the game's image (what text recognition reports);
// with the Metal renderer's letterboxing the image need not fill the window.
CGPoint cb_mouse_from_game(CGPoint g); // carbon_event.m
static void set_cursor_image(double fx, double fy) {
    cb_on_main(^{
      NSWindow *w = game_window();
      CBWindow *cw = w ? cb_window_for_ns(w) : nil;
      if (!cw) return;
      CGRect c = cb_window_content_global(cw);
      cb_bot_mouse = cb_mouse_from_game(CGPointMake(c.origin.x + fx * c.size.width, c.origin.y + fy * c.size.height));
    });
    mouse_event(NSEventTypeMouseMoved, 0, 0, 0);
}

static void button(bool right, bool down) {
    NSUInteger bit = right ? 2 : 1;
    hid_bot_value(kHIDPage_Button, right ? 2 : 1, down);
    if (down) cb_bot_buttons |= bit;
    else cb_bot_buttons &= ~bit;
    NSEventType t = right ? (down ? NSEventTypeRightMouseDown : NSEventTypeRightMouseUp)
                          : (down ? NSEventTypeLeftMouseDown : NSEventTypeLeftMouseUp);
    mouse_event(t, 0, 0, 1);
}

static void look(double dx, double dy, double secs) {
    int steps = secs > 0 ? (int)(secs / 0.016) : 1;
    if (steps < 1) steps = 1;
    for (int i = 0; i < steps; i++) {
        NSEventType t = (cb_bot_buttons & 1)   ? NSEventTypeLeftMouseDragged
                        : (cb_bot_buttons & 2) ? NSEventTypeRightMouseDragged
                                               : NSEventTypeMouseMoved;
        // integer HID counts; carry the remainder so the total is exact
        static double rx, ry;
        rx += dx / steps, ry += dy / steps;
        int ix = (int)rx, iy = (int)ry;
        rx -= ix, ry -= iy;
        if (ix) hid_bot_value(kHIDPage_GenericDesktop, kHIDUsage_GD_X, ix);
        if (iy) hid_bot_value(kHIDPage_GenericDesktop, kHIDUsage_GD_Y, iy);
        // the game warps the cursor back to the centre and reads the offset
        cb_bot_mouse.x += dx / steps, cb_bot_mouse.y += dy / steps;
        mouse_event(t, (float)(dx / steps), (float)(dy / steps), 0);
        sleep_s(secs / steps);
    }
}

// --- screenshots ----------------------------------------------------------------------------------------------

// Write RGBA pixels (rows bottom-up when flip) scaled to at most 1600 wide.
static bool write_png(const char *path, const uint8_t *px, int w, int h, size_t stride, bool flip) {
    int ow = w > 1600 ? 1600 : w, oh = (int)((double)h * ow / w);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, px, stride * h, NULL);
    CGImageRef src = CGImageCreate(w, h, 8, 32, stride, cs, (CGBitmapInfo)kCGImageAlphaNoneSkipLast, dp, NULL,
                                   false, kCGRenderingIntentDefault);
    CGContextRef ctx = CGBitmapContextCreate(NULL, ow, oh, 8, 0, cs, (CGBitmapInfo)kCGImageAlphaNoneSkipLast);
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    if (flip) {
        CGContextTranslateCTM(ctx, 0, oh);
        CGContextScaleCTM(ctx, 1, -1);
    }
    CGContextDrawImage(ctx, CGRectMake(0, 0, ow, oh), src);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithCGImage:img];
    NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    bool ok = [png writeToFile:[NSString stringWithUTF8String:path] atomically:NO];
    [rep release];
    CGImageRelease(img);
    CGContextRelease(ctx);
    CGImageRelease(src);
    CGDataProviderRelease(dp);
    CGColorSpaceRelease(cs);
    return ok;
}

static void shot(const char *name) {
    pthread_mutex_lock(&shot_lock);
    char path[1024];
    snprintf(path, sizeof path, "%s/%03d-%s.png", out_dir, shot_no++, name);
    pthread_mutex_unlock(&shot_lock);
    int w = 0, h = 0;
    uint8_t *px = gl_capture_frame(&w, &h, 2.0);
    if (px) {
        bool ok = write_png(path, px, w, h, (size_t)w * 4, true);
        free(px);
        LOGI("bot: shot %s (%dx%d frame)%s", path, w, h, ok ? "" : " FAILED");
        return;
    }
    // no GL frames (launcher, dialogs): draw the front window's views
    __block NSBitmapImageRep *rep = nil;
    cb_on_main(^{
      NSWindow *w = NSApp.keyWindow ?: game_window();
      NSView *v = w.contentView.superview ?: w.contentView;
      if (!v) return;
      rep = [[v bitmapImageRepForCachingDisplayInRect:v.bounds] retain];
      [v cacheDisplayInRect:v.bounds toBitmapImageRep:rep];
    });
    if (!rep) {
        LOGI("bot: shot %s: nothing to capture", path);
        return;
    }
    NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    bool ok = [png writeToFile:[NSString stringWithUTF8String:path] atomically:NO];
    LOGI("bot: shot %s (window %ldx%ld)%s", path, (long)rep.pixelsWide, (long)rep.pixelsHigh, ok ? "" : " FAILED");
    [rep release];
}

// --- random play ----------------------------------------------------------------------------------------------

static void release_all(void) {
    static const char *held[] = {"w", "a", "s", "d", "shift", "ctrl", "space", "e"};
    for (size_t i = 0; i < sizeof held / sizeof held[0]; i++) key_event((unsigned short)key_code(held[i]), false);
    if (cb_bot_buttons & 1) button(false, false);
    if (cb_bot_buttons & 2) button(true, false);
}

// Presented frames per second over the last `secs`.
static double frame_rate(double secs) {
    uint64_t f0 = atomic_load(&gl_frames);
    double t0 = cb_now();
    sleep_s(secs);
    return (atomic_load(&gl_frames) - f0) / (cb_now() - t0);
}

// Menus (game over, pause, inventory) render far faster than the 3D world. If
// the game sits in one, pick its first entry ("load last save" on the game
// over screen) with the cursor off the items. True if it did something.
static bool recover_from_menu(void) {
    static int streak; // still in a menu after the last attempt: back out first
    double fps = frame_rate(1.0);
    if (fps < 100 || frame_rate(2.0) < 100) {
        streak = 0;
        return false;
    }
    LOGI("bot: menu detected (%.0f frames/s): %sfirst entry", fps, streak ? "Esc, " : "");
    release_all();
    set_cursor(0.02, 0.98);
    if (streak++) key_event(kVK_Escape, true), sleep_s(0.1), key_event(kVK_Escape, false), sleep_s(1.5);
    for (int i = 0; i < 4; i++) key_event(kVK_UpArrow, true), sleep_s(0.1), key_event(kVK_UpArrow, false), sleep_s(0.3);
    key_event(kVK_Return, true), sleep_s(0.1), key_event(kVK_Return, false);
    sleep_s(30); // loading
    return true;
}

// Walk around for secs: mostly forward with strafing and turning, some jumps,
// crouching, using things and shooting. Never touches menus, saves or Esc; if
// the game ends up in a menu anyway (death), it continues from the last save.
static void wander(double secs) {
    double end = cb_now() + secs, check = cb_now() + 10;
    while (cb_now() < end) {
        if (cb_now() > check) {
            recover_from_menu();
            check = cb_now() + 10;
        }
        uint32_t r = rnd() % 100;
        if (r < 40) { // walk with a turn
            const char *k = rnd() % 5 ? "w" : (rnd() % 2 ? "a" : (rnd() % 2 ? "d" : "s"));
            double t = frand(0.5, 3.0);
            LOGI("bot: walk %s %.1fs", k, t);
            key_event((unsigned short)key_code(k), true);
            look(frand(-600, 600), frand(-40, 40), t);
            key_event((unsigned short)key_code(k), false);
        } else if (r < 60) {
            double dx = frand(-1500, 1500), dy = frand(-150, 150);
            LOGI("bot: look %.0f %.0f", dx, dy);
            look(dx, dy, frand(0.2, 1.0));
        } else if (r < 70) {
            LOGI("bot: jump");
            key_event(kVK_Space, true), sleep_s(0.1), key_event(kVK_Space, false);
            sleep_s(0.5);
        } else if (r < 77) {
            LOGI("bot: crouch");
            key_event(kVK_Control, true), sleep_s(0.1), key_event(kVK_Control, false);
            sleep_s(frand(0.5, 2));
        } else if (r < 85) {
            LOGI("bot: use");
            key_event(kVK_ANSI_E, true), sleep_s(0.1), key_event(kVK_ANSI_E, false);
            sleep_s(1.0);
        } else if (r < 90) {
            LOGI("bot: shoot");
            button(true, true), sleep_s(0.3);
            button(false, true), sleep_s(frand(0.1, 1.0)), button(false, false);
            button(true, false);
        } else if (r < 95) { // dialog / menu choices if something opened
            int n = 1 + (int)(rnd() % 3);
            LOGI("bot: choose %d", n);
            unsigned short c = (unsigned short)key_code((char[]){(char)('0' + n), 0});
            key_event(c, true), sleep_s(0.1), key_event(c, false);
            sleep_s(0.5);
        } else {
            double t = frand(0.5, 3);
            LOGI("bot: idle %.1fs", t);
            sleep_s(t);
        }
    }
    release_all();
}

// --- watchdogs ---------------------------------------------------------------------------------------------

static void *hang_thread(void *arg) {
    int limit = (int)(intptr_t)arg;
    uint64_t last = atomic_load(&gl_frames);
    double since = cb_now();
    for (;;) {
        sleep_s(1);
        uint64_t f = atomic_load(&gl_frames);
        if (f != last || !f) { // nothing to watch before the first frame (launcher)
            last = f, since = cb_now();
            continue;
        }
        if (cb_now() - since > limit) {
            LOGE("bot: HANG: no frame for %d s (frame %llu)", limit, (unsigned long long)f);
            cpu_dump_guest_threads();
            char cmd[1200];
            snprintf(cmd, sizeof cmd, "/usr/bin/sample %d 3 -file '%s/hang-sample.txt' >/dev/null 2>&1", getpid(),
                     out_dir);
            if (system(cmd) == 0) LOGE("bot: host stacks in %s/hang-sample.txt", out_dir);
            _exit(86);
        }
    }
    return NULL;
}

static void *shots_thread(void *arg) {
    int every = (int)(intptr_t)arg;
    for (;;) {
        sleep_s(every);
        if (atomic_load(&gl_frames)) shot("auto");
    }
    return NULL;
}

// --- screen text ----------------------------------------------------------------------------------------

// A text on screen; entries that end the game ("ZURÜCK ZUM HAUPTMENÜ", "SPIEL
// BEENDEN") only when asked for by name, so "ZURUCK" never picks them.
static const struct vision_text *find_entry(const struct vision *v, const char *want) {
    bool leave = vision_match(want, "HAUPTMEN") || vision_match(want, "BEENDEN");
    for (int i = 0; i < v->n; i++)
        if (vision_match(v->text[i].s, want) &&
            (leave || (!vision_match(v->text[i].s, "HAUPTMEN") && !vision_match(v->text[i].s, "BEENDEN"))))
            return &v->text[i];
    return NULL;
}

// Wait until one of the texts (separated by '|') is on screen; the match or NULL.
static bool wait_text(const char *alts, double timeout, struct vision *v, const struct vision_text **hit) {
    double end = cb_now() + timeout;
    do {
        if (vision_look(v, true, 2)) {
            char buf[256];
            strlcpy(buf, alts, sizeof buf);
            for (char *s = buf, *t; s; s = t) {
                if ((t = strchr(s, '|'))) *t++ = 0;
                const struct vision_text *x = find_entry(v, s);
                if (x) {
                    if (hit) *hit = x;
                    return true;
                }
            }
        }
        sleep_s(0.5);
    } while (cb_now() < end);
    return false;
}

static void click_at(double fx, double fy) {
    set_cursor_image(fx, fy);
    sleep_s(0.4); // hover (menus highlight the entry under the cursor)
    button(false, true), sleep_s(0.1), button(false, false);
}

// Activate the menu entry or button with this text: click it, check that the
// screen moved on, try again (Return on the hovered entry as the second way).
static bool menu_choose(const char *text, double timeout) {
    struct vision v;
    const struct vision_text *x;
    for (int attempt = 0; attempt < 4; attempt++) {
        if (!wait_text(text, attempt ? 5 : timeout, &v, &x)) {
            if (attempt) return true; // gone after the last attempt: done
            LOGE("bot: menu: \"%s\" not on screen", text);
            vision_log(&v, "menu");
            return false;
        }
        double fx = x->x + x->w / 2, fy = x->y + x->h / 2;
        // menus slide in: click only where the entry stays put
        for (int i = 0; i < 10; i++) {
            struct vision v2;
            const struct vision_text *y;
            sleep_s(0.3);
            if (!wait_text(text, 3, &v2, &y)) break;
            double gx = y->x + y->w / 2, gy = y->y + y->h / 2;
            bool still = fabs(gx - fx) < 0.01 && fabs(gy - fy) < 0.01;
            v = v2, fx = gx, fy = gy;
            x = find_entry(&v, text);
            if (still || !x) break;
        }
        if (!x) continue;
        LOGI("bot: menu: \"%s\" at %.2f,%.2f (attempt %d)", x->s, fx, fy, attempt + 1);
        uint8_t before[VISION_THUMB];
        memcpy(before, v.thumb, sizeof before);
        if (attempt % 2 == 0) click_at(fx, fy);
        else set_cursor_image(fx, fy), sleep_s(0.4), key_event(kVK_Return, true), sleep_s(0.1), key_event(kVK_Return, false);
        sleep_s(2.0);
        struct vision after;
        if (vision_look(&after, true, 3) && (!vision_find(&after, text) || vision_diff(before, after.thumb) > 25)) {
            set_cursor(0.02, 0.98); // off the entries again
            return true;
        }
    }
    LOGE("bot: menu: \"%s\" did not react", text);
    return false;
}

// --- game states ---------------------------------------------------------------------------------------------

enum state { ST_NONE, ST_MENU, ST_LOADING, ST_GAMEOVER, ST_DIALOG, ST_PAUSE, ST_PROMPT, ST_GAME, ST_UNKNOWN };
static const char *const state_names[] = {"no frame", "main menu", "loading", "game over", "dialog",
                                          "pause menu", "prompt", "in game", "unknown"};

// Health from the HUD (number at the top left), -1 if not readable.
static int hud_number(const struct vision_text *t) {
    int val = 0, digits = 0;
    const char *p = t->s;
    while (*p && !(*p >= '0' && *p <= '9')) p++;
    // the health bar's tick marks after the number read as more "1"s: three digits at most
    for (; *p >= '0' && *p <= '9' && digits < 3; p++) val = val * 10 + (*p - '0'), digits++;
    return digits >= 2 ? val : -1;
}

static int hud_health(const struct vision *v) {
    for (int i = 0; i < v->n; i++) {
        const struct vision_text *t = &v->text[i];
        if (t->x + t->w / 2 > 0.12 || t->y + t->h / 2 > 0.08) continue;
        int h = hud_number(t);
        if (h > 0 && h <= 200) return h; // 0: dying, the game over screen tells
    }
    return -1;
}

// Objective markers ("M5 83 M", "S2 64 M"): kind letter, number, distance and screen x.
struct marker {
    char kind, id[4]; // 'M' / 'S', "M5"
    int dist;
    double x, y;
};

static int hud_markers(const struct vision *v, struct marker *out, int max) {
    int n = 0;
    for (int i = 0; i < v->n && n < max; i++) {
        const struct vision_text *t = &v->text[i];
        const char *p = t->s;
        while (*p == ' ' || *p == '|') p++;
        if ((*p != 'M' && *p != 'S') || p[1] < '1' || p[1] > '9') continue;
        struct marker m = {*p, {p[0], p[1]}, -1, t->x + t->w / 2, t->y + t->h / 2};
        // the distance is in the same text or in the next one on the same line
        const char *q = p + 2;
        while (*q >= '0' && *q <= '9') q++;
        int d = -1;
        if (sscanf(q, " %d", &d) == 1 && d > 0) m.dist = d;
        for (int k = 0; k < v->n && m.dist < 0; k++) {
            const struct vision_text *u = &v->text[k];
            if (k == i || fabs((u->y + u->h / 2) - m.y) > 0.02 || u->x < t->x || u->x - (t->x + t->w) > 0.06) continue;
            if (sscanf(u->s, " %d", &d) == 1 && d > 0) m.dist = d;
        }
        out[n++] = m;
    }
    return n;
}

// The HUD of play: health, ammo or objective markers.
static bool hud_visible(const struct vision *v) {
    if (hud_health(v) >= 0) return true;
    for (int i = 0; i < v->n; i++) {
        const struct vision_text *t = &v->text[i];
        if (t->x > 0.9 && t->y > 0.85 && hud_number(t) >= 0) return true; // ammo
    }
    struct marker m[4];
    return hud_markers(v, m, 4) > 0;
}

static bool use_prompt(const struct vision *v, char *title, size_t size);

static enum state classify(const struct vision *v) {
    if (!v->ok) return ST_NONE;
    if (vision_find(v, "LETZTEN SPIELSTAND LADEN") || vision_find(v, "GAME OVER")) return ST_GAMEOVER;
    if (vision_find(v, "ANNEHMEN") || vision_find(v, "ABBRECHEN")) return ST_DIALOG;
    if (vision_find(v, "SPIEL FORTSETZEN") || vision_find(v, "NEUES SPIEL")) return ST_MENU;
    if (vision_find(v, "SUBROUTINE") || vision_find(v, "COMPILING DATA")) return ST_LOADING;
    if (vision_find(v, "Pause-Men") || vision_find(v, "WEITERSPIELEN") || vision_find(v, "SPIEL SPEICHERN") ||
        vision_find(v, "ZURUCK ZUM SPIEL") || vision_find(v, "FORTSETZEN"))
        return ST_PAUSE;
    if (vision_find(v, "TASTE") || vision_find(v, "DRUCKEN SIE") || vision_find(v, "PRESS")) return ST_PROMPT;
    char title[64];
    if (hud_visible(v) || use_prompt(v, title, sizeof title)) return ST_GAME; // the "E Benutzen" box: not a pop-up
    if (v->n == 0) return ST_LOADING; // black, fades, movies without text
    return ST_UNKNOWN;
}

static struct {
    double start, in_game_since, game_secs;
    int deaths, dialogs, pauses, stuck, prompts, unknown, menus;
    int min_health;
    int best_dist; // closest distance to the main objective marker (m), -1 = none seen
    char places[1024]; // objective / place texts seen
} stats = {.min_health = 1000, .best_dist = -1};

static void note_place(const struct vision *v) {
    for (int i = 0; i < v->n; i++) {
        const char *s = v->text[i].s;
        if (strlen(s) < 6 || strstr(stats.places, s)) continue;
        bool letters = false;
        for (const char *p = s; *p; p++) letters |= (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z');
        if (!letters || v->text[i].conf < 0.5f) continue;
        if (strlen(stats.places) + strlen(s) + 3 < sizeof stats.places) {
            if (stats.places[0]) strlcat(stats.places, ", ", sizeof stats.places);
            strlcat(stats.places, s, sizeof stats.places);
        }
    }
}

static void tap(unsigned short code) { key_event(code, true), sleep_s(0.1), key_event(code, false); }

// One step towards play from whatever is on screen. Returns the state seen.
static struct vision last_screen;
static int streak;    // unknown screens in a row
static double since;  // since when
static enum state handle_screen(void) {
    struct vision v;
    vision_look(&v, true, 3);
    last_screen = v;
    enum state s = classify(&v);
    if (s != ST_UNKNOWN) streak = 0;
    // loop guard: the same screen again and again (e.g. a dialog that leads back to
    // the menu that opened it): log it, a screenshot, another way out
    static double seen_at[ST_UNKNOWN + 1][8];
    static int guard;
    if (s != ST_GAME && s != ST_NONE && s != ST_LOADING && (s != ST_UNKNOWN || stats.game_secs > 0)) {
        double *t = seen_at[s]; // (the intro is unknown screens for a while)
        memmove(t + 1, t, sizeof seen_at[s] - sizeof *t);
        t[0] = cb_now();
        if (t[7] && t[0] - t[7] < 60) {
            LOGE("bot: loop: \"%s\" 8 times within a minute, trying %s", state_names[s],
                 guard % 2 ? "WEITERSPIELEN" : "Esc");
            vision_log(&v, "loop");
            shot("loop");
            memset(t, 0, sizeof seen_at[s]);
            if (guard++ % 2 == 0) tap(kVK_Escape);
            else menu_choose("WEITERSPIELEN", 3);
            sleep_s(1);
            return s;
        }
    }
    static enum state last = ST_NONE;
    if (s != last) {
        LOGI("bot: state: %s", state_names[s]);
        if (s != ST_GAME && s != ST_NONE) vision_log(&v, "screen");
        last = s;
    }
    switch (s) {
    case ST_MENU:
        stats.menus++;
        menu_choose("SPIEL FORTSETZEN", 5);
        break;
    case ST_GAMEOVER:
        stats.deaths++;
        LOGI("bot: died (%d)", stats.deaths);
        shot("gameover");
        menu_choose("LETZTEN SPIELSTAND LADEN", 5);
        break;
    case ST_DIALOG: // confirmations (quit, back to the main menu, load): always cancel
        stats.dialogs++;
        LOGI("bot: dialog \"%s\": cancel", v.n ? v.text[0].s : "");
        menu_choose("ABBRECHEN", 5);
        break;
    case ST_PAUSE: // back to the game, Esc if the entry is not found or does not react
        stats.pauses++;
        if (!vision_find(&v, "WEITERSPIELEN") || !menu_choose("WEITERSPIELEN", 3)) tap(kVK_Escape);
        sleep_s(1);
        break;
    case ST_PROMPT:
        stats.prompts++;
        tap(kVK_Space);
        sleep_s(1);
        break;
    case ST_UNKNOWN: { // intro texts, pop-ups (tutorial, terminal, conversation): wait; in play close them
        stats.unknown++;
        if (streak == 0) since = cb_now();
        if (find_entry(&v, "ZURUCK")) { // a sub menu (e.g. the difficulty after "new game"): back
            menu_choose("ZURUCK", 3);
            streak = 0;
            break;
        }
        // in play, a view too bright or dark for the HUD to be read is no pop-up
        // (no lines of text): turn away instead of Esc (which opens the pause menu)
        bool lines = false;
        for (int i = 0; i < v.n; i++) lines |= strlen(v.text[i].s) >= 15;
        if (stats.game_secs > 0 && !lines && streak < 6) {
            streak++;
            LOGI("bot: unreadable view (brightness %.0f, %d texts): turning", v.brightness, v.n);
            look(800, 0, 0.4);
            break;
        }
        if (++streak >= 3 && (stats.game_secs > 0 || cb_now() - since > 20)) {
            streak = 0;
            tap(kVK_Escape);
            sleep_s(1);
        }
        break;
    }
    case ST_LOADING: { // without any text: also a bright wall filling the view in play
        static double bright_since;
        if (stats.game_secs <= 0 || v.brightness < 40) {
            bright_since = 0;
            break;
        }
        if (!bright_since) bright_since = cb_now();
        if (cb_now() - bright_since > 10) {
            LOGI("bot: no text on a bright screen for %.0f s: turning", cb_now() - bright_since);
            bright_since = 0;
            look(800, 0, 0.4);
            key_event(kVK_ANSI_S, true), sleep_s(1), key_event(kVK_ANSI_S, false); // a step back
        }
        break;
    }
    case ST_GAME: {
        int h = hud_health(&v);
        if (h >= 0 && h < stats.min_health) stats.min_health = h;
        note_place(&v);
        break;
    }
    default: break;
    }
    return s;
}

// From launch (or anywhere) into the game: react to what is on screen only.
static bool start_game(double timeout) {
    double end = cb_now() + timeout;
    set_cursor(0.02, 0.98);
    int in_game = 0;
    while (cb_now() < end) {
        enum state s = handle_screen();
        // intro logos and movies skip with a click; the legal text at the start does not
        if ((s == ST_UNKNOWN || s == ST_LOADING) && !stats.menus && !stats.in_game_since &&
            last_screen.brightness > 2 && !vision_find(&last_screen, "trademarks")) {
                    click_at(0.02, 0.98);
            LOGI("bot: intro: click to skip");
        }
        in_game = s == ST_GAME ? in_game + 1 : 0;
        if (in_game >= 2) { // twice in a row: not a frame of the menu fading out
            LOGI("bot: in game after %.0f s", cb_now() - stats.start);
            return true;
        }
        sleep_s(s == ST_NONE ? 2 : 1);
    }
    LOGE("bot: not in game after %.0f s", timeout);
    return false;
}

static void report(void);

// --- navigation --------------------------------------------------------------------------------------------
// The plan: head for the main objective marker (M), else the nearest secondary
// one (S): centre it, walk, centre it again; its distance has to shrink. Things
// in front that can be used (the "E Benutzen" box) are used, each once per spot.
// When the distance stops shrinking: a detour, the directions around the marker
// one after another (remembered per spot), then a blind use, a jump and a random
// turn as the last resort. Every decision is logged ("bot: plan: ...").
//
// Success is counted in waypoints: the marker headed for disappears (five reads
// in a row) after it was read at 6 m or less (twice), or the main objective
// changes (M5 -> M6, read twice), or an objective text ("... ABGESCHLOSSEN")
// shows up. Each marker counts once in two minutes.

// The "E Benutzen" box next to the thing in front (anywhere but the HUD's
// corners); its title ("TÜR") goes to title.
static bool use_prompt(const struct vision *v, char *title, size_t size) {
    for (int i = 0; i < v->n; i++) {
        const struct vision_text *t = &v->text[i];
        double cx = t->x + t->w / 2, cy = t->y + t->h / 2;
        if (cx < 0.12 || cx > 0.95 || cy < 0.08 || cy > 0.8) continue;
        // "E Benulzen": one mistake in a short text (vision_match) is all it allows
        if (!vision_match(t->s, "E Benutzen") && !vision_match(t->s, "Benutzen")) continue;
        const struct vision_text *best = NULL; // the title: the closest text above (at the box's left edge)
        for (int k = 0; k < v->n; k++) {
            const struct vision_text *u = &v->text[k];
            double dy = t->y - (u->y + u->h);
            if (k == i || dy < -0.01 || dy > 0.08 || u->x > t->x + t->w || u->x + u->w < t->x - 0.08) continue;
            if (!best || u->y > best->y) best = u;
        }
        strlcpy(title, best ? best->s : "?", size);
        return true;
    }
    return false;
}

static struct {
    double turn;          // look units per screen width (measured as the bot turns; about 5.3 per degree)
    char target[4];       // marker headed for, "M5"
    int dist, best, prev; // its last, closest and previous distance read, -1 unknown
    int close;            // reads in a row at 6 m or less
    int miss;             // reads in a row without it
    double seen;          // when it was last read
    double progress;      // when the distance last shrank
    char main[4];         // the current main objective (read twice)
    char pending[4];      // a new main objective, taken when read twice
    int mbest;            // closest distance to the main objective
    int scans;            // looks around without a marker
    int waypoints;
    double waypoint_at;
    struct { // recently reached markers: not headed for again
        char id[4];
        double t;
    } reached[16];
    int nreached;
    char log[1024]; // waypoints for the report
    struct {        // spots (target, distance band) and the detours tried there
        char target[4];
        int band, tried;
    } spot[64];
    int nspot;
    struct { // used things: title at a spot
        char title[64], target[4];
        int dist;
    } used[64];
    int nused;
} nav = {.turn = 550, .dist = -1, .best = -1, .prev = -1, .mbest = -1};

static void waypoint(const char *id, const char *how) {
    nav.waypoints++;
    nav.waypoint_at = cb_now();
    if (id) {
        int i = nav.nreached < 16 ? nav.nreached++ : (int)(rnd() % 16);
        strlcpy(nav.reached[i].id, id, sizeof nav.reached[i].id);
        nav.reached[i].t = cb_now();
    }
    LOGI("bot: waypoint reached (%d): %s, %.0f s into the run", nav.waypoints, how, cb_now() - stats.start);
    char e[160];
    snprintf(e, sizeof e, "%s%s at %.0f s", nav.log[0] ? "; " : "", how, cb_now() - stats.start);
    strlcat(nav.log, e, sizeof nav.log);
}

static bool reached_lately(const char *id) {
    for (int i = 0; i < nav.nreached; i++)
        if (!strcmp(nav.reached[i].id, id) && cb_now() - nav.reached[i].t < 120) return true;
    return false;
}

static bool nav_used(const char *title) {
    for (int i = 0; i < nav.nused; i++)
        if (!strcmp(nav.used[i].title, title) && !strcmp(nav.used[i].target, nav.target) &&
            abs(nav.used[i].dist - nav.dist) <= 3)
            return true;
    return false;
}

static void nav_use(const char *title) {
    int i = nav.nused < 64 ? nav.nused++ : (int)(rnd() % 64);
    strlcpy(nav.used[i].title, title, sizeof nav.used[i].title);
    strlcpy(nav.used[i].target, nav.target, sizeof nav.used[i].target);
    nav.used[i].dist = nav.dist;
    LOGI("bot: plan: use \"%s\" (at %s %d m)", title, nav.target[0] ? nav.target : "-", nav.dist);
    tap(kVK_ANSI_E);
    sleep_s(1.5);
}

// Hold W for secs; true if the picture changed (the bot moved).
static bool walk(double secs) {
    struct vision a, b;
    if (!vision_look(&a, false, 1)) return false;
    key_event(kVK_ANSI_W, true);
    sleep_s(secs);
    key_event(kVK_ANSI_W, false);
    return vision_look(&b, false, 1) && vision_diff(a.thumb, b.thumb) >= 3.0;
}

static void turn_deg(double deg) { look(deg * 5.3, 0, 0.4); } // a full turn is about 1900 look units

// Directions to try at a spot, relative to the marker.
static const int detour_deg[] = {50, -50, 100, -100, 150, -150};

static void detour(void) {
    int band = nav.best >= 0 ? nav.best / 5 : -1, s;
    for (s = 0; s < nav.nspot; s++)
        if (!strcmp(nav.spot[s].target, nav.target) && nav.spot[s].band == band) break;
    if (s == nav.nspot) {
        if (s == 64) s = (int)(rnd() % 64);
        else nav.nspot++;
        strlcpy(nav.spot[s].target, nav.target, sizeof nav.spot[s].target);
        nav.spot[s].band = band, nav.spot[s].tried = 0;
    }
    int n = (int)(sizeof detour_deg / sizeof detour_deg[0]), heading = 0;
    for (int i = 0; i < n; i++) {
        if (nav.spot[s].tried & 1 << i) continue;
        nav.spot[s].tried |= 1 << i;
        turn_deg(detour_deg[i] - heading);
        heading = detour_deg[i];
        if (walk(1.5)) {
            LOGI("bot: plan: detour %+d degrees from %s (best %d m): open, taking it", detour_deg[i], nav.target,
                 nav.best);
            walk(3.0);
            return;
        }
        LOGI("bot: plan: detour %+d degrees from %s: blocked", detour_deg[i], nav.target);
    }
    // everything tried here: last resort, and the spot is open again for later
    stats.stuck++;
    nav.spot[s].tried = 0;
    LOGI("bot: plan: stuck at %s %d m, last resort: use, jump, random turn", nav.target, nav.best);
    tap(kVK_ANSI_E);
    sleep_s(1);
    key_event(kVK_ANSI_W, true);
    tap(kVK_Space);
    sleep_s(0.6);
    key_event(kVK_ANSI_W, false);
    turn_deg(frand(60, 180) * (rnd() % 2 ? 1 : -1));
    walk(frand(1.5, 3.0));
}

// Objective texts: logged once each (to learn what they look like); "completed"
// counts as a waypoint unless one was counted just before.
static void objective_text(const struct vision *v) {
    static char seen[2048];
    for (int i = 0; i < v->n; i++) {
        const char *s = v->text[i].s;
        if (!vision_match(s, "ZIEL") && !vision_match(s, "ABGESCHLOSSEN") && !vision_match(s, "AUFTRAG")) continue;
        if (!strstr(seen, s) && strlen(seen) + strlen(s) + 2 < sizeof seen) {
            strlcat(seen, s, sizeof seen), strlcat(seen, "|", sizeof seen);
            LOGI("bot: objective text \"%s\" at %.2f,%.2f", s, v->text[i].x + v->text[i].w / 2,
                 v->text[i].y + v->text[i].h / 2);
        }
        if (vision_match(s, "ABGESCHLOSSEN") && cb_now() - nav.waypoint_at > 20) {
            char how[160];
            snprintf(how, sizeof how, "text \"%s\"", s);
            waypoint(NULL, how);
        }
    }
}

// Bookkeeping of one look at the game: main objective, target, distances and
// waypoints. The marker to head for (index into m), NAV_MISSING while the target
// was not read lately (text recognition misses markers often), NAV_NONE.
enum { NAV_NONE = -1, NAV_MISSING = -2 };
static int nav_observe(const struct vision *a, struct marker *m, int nm) {
    objective_text(a);
    int cur = -1, main = -1, near = -1;
    for (int i = 0; i < nm; i++) {
        if (!strcmp(m[i].id, nav.target)) cur = i;
        if (m[i].kind == 'M' && (main < 0 || !strcmp(m[i].id, nav.main))) main = i;
        if (m[i].kind == 'S' && m[i].dist >= 0 && !reached_lately(m[i].id) && (near < 0 || m[i].dist < m[near].dist))
            near = i;
    }
    // the main objective: a new one counts when read twice
    if (main >= 0 && strcmp(m[main].id, nav.main)) {
        if (strcmp(m[main].id, nav.pending)) strlcpy(nav.pending, m[main].id, sizeof nav.pending), main = -1;
        else {
            if (nav.main[0] && !reached_lately(nav.main)) {
                char how[64];
                snprintf(how, sizeof how, "objective %s -> %s", nav.main, m[main].id);
                waypoint(nav.main, how);
            }
            LOGI("bot: plan: main objective %s at %d m", m[main].id, m[main].dist);
            strlcpy(nav.main, m[main].id, sizeof nav.main);
            nav.mbest = -1, nav.pending[0] = 0;
        }
    } else nav.pending[0] = 0;
    if (cur < 0 && nav.target[0]) { // gone: reached, or not read lately
        if (++nav.miss < 5 || (nav.close < 2 && cb_now() - nav.seen < 15)) return NAV_MISSING;
        if (nav.close >= 2 && !reached_lately(nav.target)) {
            char how[64];
            snprintf(how, sizeof how, "%s, last read at %d m", nav.target, nav.dist);
            waypoint(nav.target, how);
        } else LOGI("bot: plan: lost %s (last %d m)", nav.target, nav.dist);
        nav.target[0] = 0;
    }
    // the main objective goes before a secondary one
    int pick = cur >= 0 && (nav.target[0] == 'M' || main < 0) ? cur : main >= 0 ? main : near;
    if (pick < 0) return NAV_NONE;
    struct marker *t = &m[pick];
    if (strcmp(t->id, nav.target)) {
        LOGI("bot: plan: target %s at %d m (was %s)", t->id, t->dist, nav.target[0] ? nav.target : "none");
        strlcpy(nav.target, t->id, sizeof nav.target);
        nav.best = t->kind == 'M' && !strcmp(t->id, nav.main) ? nav.mbest : -1;
        nav.prev = -1, nav.close = 0, nav.progress = cb_now();
    }
    nav.miss = 0, nav.seen = cb_now();
    nav.dist = t->dist;
    nav.close = t->dist >= 0 && t->dist <= 6 ? nav.close + 1 : 0;
    // a distance counts when two reads in a row agree
    if (t->dist >= 0 && nav.prev >= 0 && abs(t->dist - nav.prev) <= 3 && (nav.best < 0 || t->dist < nav.best)) {
        if (nav.best < 0 || t->dist < nav.best - 1) nav.progress = cb_now();
        nav.best = t->dist;
        if (t->kind == 'M') nav.mbest = t->dist;
        if (t->kind == 'M' && (stats.best_dist < 0 || t->dist < stats.best_dist)) stats.best_dist = t->dist;
    }
    nav.prev = t->dist;
    return pick;
}

// Navigate for secs (or until the game is no longer on screen).
static void navigate(double secs) {
    double end = cb_now() + secs;
    double turned = 0, mark_x = -1; // last turn and where the marker was before it (calibration)
    char last[4] = "";
    while (cb_now() < end) {
        struct vision a;
        if (!vision_look(&a, true, 1) || classify(&a) != ST_GAME) break;
        char title[64];
        if (use_prompt(&a, title, sizeof title) && !nav_used(title)) {
            nav_use(title);
            continue;
        }
        struct marker m[8];
        int pick = nav_observe(&a, m, hud_markers(&a, m, 8));
        if (pick == NAV_MISSING) { // keep the heading for a while
            if (nav.miss % 2) {
                sleep_s(0.3);
                continue;
            }
            bool moved = walk(1.5);
            LOGI("bot: plan: walk on to %s (not read for %.0f s), %s", nav.target, cb_now() - nav.seen,
                 moved ? "moving" : "blocked");
            if (!moved) detour(), nav.progress = cb_now();
            continue;
        }
        if (pick == NAV_NONE) {
            if (nav.scans++ < 8) {
                LOGI("bot: plan: no marker, looking around");
                turn_deg(45);
            } else {
                LOGI("bot: plan: no marker after a full turn, walking");
                nav.scans = 0;
                if (!walk(2.0)) turn_deg(frand(90, 180) * (rnd() % 2 ? 1 : -1));
            }
            continue;
        }
        nav.scans = 0;
        struct marker *t = &m[pick];
        if (strcmp(last, nav.target)) strlcpy(last, nav.target, sizeof last), turned = 0, mark_x = -1;
        // calibration: how far the marker moved on screen for the last turn
        if (turned && mark_x > 0.2 && mark_x < 0.8 && t->x > 0.2 && t->x < 0.8 && fabs(mark_x - t->x) > 0.05) {
            double u = turned / (mark_x - t->x);
            if (u > 200 && u < 3000) nav.turn = nav.turn * 0.7 + u * 0.3;
        }
        // markers off screen slide along its edges (x about 0.14 / 0.86): turn that way in steps
        double dx = t->x - 0.5;
        turned = fabs(dx) > 0.32 ? (dx > 0 ? 1 : -1) * 45 * 5.3 : fabs(dx) > 0.04 ? dx * nav.turn : 0;
        mark_x = t->x;
        if (turned) look(turned, 0, 0.3);
        if (fabs(dx) > 0.2) {
            LOGI("bot: plan: turning to %s (%d m), x %.2f (%.0f per screen)", nav.target, t->dist, t->x, nav.turn);
            continue; // look again before walking
        }
        bool moved = walk(1.5);
        LOGI("bot: plan: walk to %s: %d m (best %d), %s", nav.target, t->dist, nav.best, moved ? "moving" : "blocked");
        if (!moved || cb_now() - nav.progress > 15) {
            LOGI("bot: plan: no progress to %s for %.0f s%s: detour", nav.target, cb_now() - nav.progress,
                 moved ? "" : " (blocked)");
            // near the marker: what is to be done there may need using (a door, a terminal, a person)
            if (nav.best >= 0 && nav.best <= 6) {
                LOGI("bot: plan: at %s, use", nav.target);
                tap(kVK_ANSI_E);
                sleep_s(1);
            }
            detour();
            nav.progress = cb_now(); // the detour gets its time to pay off
            turned = 0, mark_x = -1;
        }
    }
    release_all();
}

static void play(double minutes) {
    double end = cb_now() + minutes * 60;
    if (!start_game(600)) {
        report();
        return;
    }
    while (cb_now() < end) {
        enum state s = handle_screen();
        if (s != ST_GAME) {
            sleep_s(1);
            continue;
        }
        double t0 = cb_now();
        navigate(12);
        stats.game_secs += cb_now() - t0;
    }
    release_all();
    report();
}

static void report(void) {
    char path[1024];
    snprintf(path, sizeof path, "%s/report.txt", out_dir);
    FILE *f = fopen(path, "w");
    char line[2048];
    snprintf(line, sizeof line,
             "waypoints %d (%s); time %.0f s, in game %.0f s, deaths %d, menus %d, dialogs %d, pause menus %d, "
             "prompts %d, unknown screens %d, stuck %d, lowest health %d, closest to the main objective %d m; seen: %s",
             nav.waypoints, nav.log, cb_now() - stats.start, stats.game_secs, stats.deaths, stats.menus, stats.dialogs,
             stats.pauses, stats.prompts, stats.unknown, stats.stuck, stats.min_health == 1000 ? -1 : stats.min_health,
             stats.best_dist, stats.places);
    LOGI("bot: report: %s", line);
    if (f) fprintf(f, "%s\n", line), fclose(f);
}

// Split a script line into words; "quoted words" stay together.
static int words(const char *line, char w[][256], int max) {
    int n = 0;
    const char *p = line;
    while (n < max) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        size_t k = 0;
        if (*p == '"') {
            for (p++; *p && *p != '"' && k < 255; p++) w[n][k++] = *p;
            if (*p == '"') p++;
        } else {
            while (*p && *p != ' ' && *p != '\t' && k < 255) w[n][k++] = *p++;
        }
        w[n++][k] = 0;
    }
    return n;
}

// --- recording and replay of real input -----------------------------------------------------------------
// DXH_AUTOPLAY_RECORD=<file>: the player's keyboard and mouse input, one event per
// line with the time since the start: "T key CODE 0|1", "T button left|right 0|1",
// "T move DX DY". The script command `replay FILE` plays such a file back.
bool autoplay_recording;
static FILE *rec_file;
static double rec_t0;

void autoplay_record_event(NSEvent *e) { // main thread
    double t = cb_now() - rec_t0;
    switch (e.type) {
    case NSEventTypeKeyDown:
        if (!e.isARepeat) fprintf(rec_file, "%.3f key %u 1\n", t, e.keyCode);
        break;
    case NSEventTypeKeyUp: fprintf(rec_file, "%.3f key %u 0\n", t, e.keyCode); break;
    case NSEventTypeFlagsChanged: {
        NSEventModifierFlags bit = modifier_bit(e.keyCode) & ~(NSEventModifierFlags)0xffff;
        if (bit) fprintf(rec_file, "%.3f key %u %d\n", t, e.keyCode, (e.modifierFlags & bit) ? 1 : 0);
        break;
    }
    case NSEventTypeLeftMouseDown:
    case NSEventTypeLeftMouseUp:
    case NSEventTypeRightMouseDown:
    case NSEventTypeRightMouseUp:
        fprintf(rec_file, "%.3f button %s %d\n", t,
                e.type == NSEventTypeLeftMouseDown || e.type == NSEventTypeLeftMouseUp ? "left" : "right",
                e.type == NSEventTypeLeftMouseDown || e.type == NSEventTypeRightMouseDown);
        break;
    case NSEventTypeMouseMoved:
    case NSEventTypeLeftMouseDragged:
    case NSEventTypeRightMouseDragged:
        if (e.deltaX || e.deltaY) fprintf(rec_file, "%.3f move %.1f %.1f\n", t, e.deltaX, e.deltaY);
        break;
    default: return;
    }
    fflush(rec_file);
}

static void replay(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) {
        LOGE("bot: replay: cannot read %s", path);
        return;
    }
    char line[256];
    double t0 = cb_now();
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        double t, x, y;
        char what[16], arg[16];
        int v;
        if (sscanf(line, "%lf %15s", &t, what) != 2) continue;
        double wait = t - (cb_now() - t0);
        if (wait > 0) sleep_s(wait);
        if (!strcmp(what, "key") && sscanf(line, "%*f %*s %15s %d", arg, &v) == 2) key_event((unsigned short)atoi(arg), v);
        else if (!strcmp(what, "button") && sscanf(line, "%*f %*s %15s %d", arg, &v) == 2) button(!strcmp(arg, "right"), v);
        else if (!strcmp(what, "move") && sscanf(line, "%*f %*s %lf %lf", &x, &y) == 2) look(x, y, 0);
        n++;
    }
    fclose(f);
    release_all();
    LOGI("bot: replay: %d events in %.0f s", n, cb_now() - t0);
}

// --- script ---------------------------------------------------------------------------------------------------

static void run(char **lines, int n) {
    struct {
        int pc, left;
    } stack[16];
    int depth = 0;
    for (int pc = 0; pc < n; pc++) {
        char cmd[32] = "", a[256] = "", b[64] = "", c[64] = "";
        int got = sscanf(lines[pc], " %31s %255s %63s %63s", cmd, a, b, c);
        if (got < 1 || cmd[0] == '#') continue;
        if (!strcmp(cmd, "log")) {
            LOGI("bot: %s", lines[pc] + strspn(lines[pc], " \t") + 4);
            continue;
        }
        LOGI("bot: %s", lines[pc] + strspn(lines[pc], " \t"));
        // the game only takes input with the cursor over its window; a corner
        // keeps it off menu items (in game the game centres it itself)
        if (!cb_bot_mouse.x && !cb_bot_mouse.y && atomic_load(&gl_frames)) set_cursor(0.02, 0.98);
        if (!strcmp(cmd, "wait")) sleep_s(atof(a));
        else if (!strcmp(cmd, "key") || !strcmp(cmd, "down") || !strcmp(cmd, "up")) {
            int k = key_code(a);
            if (k < 0) {
                LOGE("bot: unknown key '%s'", a);
                continue;
            }
            if (cmd[0] != 'u') key_event((unsigned short)k, true);
            if (cmd[0] == 'k') sleep_s(got > 2 ? atof(b) : 0.08);
            if (cmd[0] != 'd') key_event((unsigned short)k, false);
        } else if (!strcmp(cmd, "cursor")) set_cursor(atof(a), atof(b));
        else if (!strcmp(cmd, "click")) {
            bool right = !strcmp(a, "right");
            button(right, true);
            sleep_s(got > 2 ? atof(b) : 0.08);
            button(right, false);
        } else if (!strcmp(cmd, "look")) look(atof(a), atof(b), got > 3 ? atof(c) : 0.3);
        else if (!strcmp(cmd, "shot")) shot(got > 1 ? a : "shot");
        else if (!strcmp(cmd, "wander")) wander(atof(a));
        else if (!strcmp(cmd, "waitframes")) {
            uint64_t want = atomic_load(&gl_frames) + (uint64_t)atoll(a);
            double end = cb_now() + (got > 2 ? atof(b) : 600);
            while (atomic_load(&gl_frames) < want && cb_now() < end) sleep_s(0.1);
            if (atomic_load(&gl_frames) < want) LOGE("bot: waitframes timed out");
        } else if (!strcmp(cmd, "repeat")) {
            if (depth == 16) {
                LOGE("bot: repeat nested too deep");
                continue;
            }
            stack[depth].pc = pc, stack[depth].left = atoi(a), depth++;
        } else if (!strcmp(cmd, "end")) {
            if (!depth) continue;
            if (stack[depth - 1].left == 0 || --stack[depth - 1].left > 0) pc = stack[depth - 1].pc;
            else depth--;
        } else if (!strcmp(cmd, "scan")) {
            extern void memscan_command(const char *what, const char *arg, const char *file); // memscan.c
            char file[1024] = "";
            if (got > 3) snprintf(file, sizeof file, "%s/%s", out_dir, c);
            memscan_command(a, got > 2 ? b : "", file);
        } else if (!strcmp(cmd, "resize")) { // content size in points, top left corner kept
            double w = atof(a), h = atof(b);
            cb_on_main(^{
              NSWindow *win = game_window();
              if (!win) return;
              NSRect f = win.frame, cr = [win contentRectForFrameRect:f];
              cr.origin.y += cr.size.height - h;
              cr.size = NSMakeSize(w, h);
              [win setFrame:[win frameRectForContentRect:cr] display:YES];
              LOGI("bot: window content %gx%g", [win contentRectForFrameRect:win.frame].size.width,
                   [win contentRectForFrameRect:win.frame].size.height);
            });
        } else if (!strcmp(cmd, "fullscreen")) { // the green button
            cb_on_main(^{
              NSWindow *win = game_window();
              LOGI("bot: toggle fullscreen (style %#lx, behavior %#lx)", (unsigned long)win.styleMask,
                   (unsigned long)win.collectionBehavior);
              [win toggleFullScreen:nil];
            });
        } else if (!strcmp(cmd, "dshot")) { // what the Metal renderer presented, bars included
            extern uint8_t *mgl_capture_drawable(int *w, int *h, double timeout); // mgl_draw.m
            int w = 0, h = 0;
            uint8_t *px = mgl_capture_drawable(&w, &h, 2.0);
            char path[1024];
            pthread_mutex_lock(&shot_lock);
            snprintf(path, sizeof path, "%s/%03d-%s.png", out_dir, shot_no++, got > 1 ? a : "dshot");
            pthread_mutex_unlock(&shot_lock);
            if (px) {
                bool ok = write_png(path, px, w, h, (size_t)w * 4, false);
                LOGI("bot: drawable shot %s (%dx%d)%s", path, w, h, ok ? "" : " FAILED");
                free(px);
            } else LOGE("bot: no drawable (needs DXH_METAL=1)");
        } else if (!strcmp(cmd, "waitfor") || !strcmp(cmd, "menu")) { // waitfor/menu "TEXT[|TEXT]" [TIMEOUT]
            char w[4][256];
            int nw = words(lines[pc], w, 4);
            double timeout = nw > 2 ? atof(w[2]) : 120;
            if (nw < 2) LOGE("bot: %s needs a text", cmd);
            else if (cmd[0] == 'm') menu_choose(w[1], timeout);
            else {
                struct vision v;
                const struct vision_text *x;
                if (wait_text(w[1], timeout, &v, &x)) LOGI("bot: waitfor: \"%s\" on screen", x->s);
                else LOGE("bot: waitfor: \"%s\" not seen within %.0f s", w[1], timeout), vision_log(&v, "waitfor");
            }
        } else if (!strcmp(cmd, "replay")) { // replay FILE (from DXH_AUTOPLAY_RECORD)
            replay(a);
        } else if (!strcmp(cmd, "start")) { // into the game from wherever the game is
            start_game(got > 1 ? atof(a) : 600);
        } else if (!strcmp(cmd, "play")) { // play MINUTES: start, explore, recover; report at the end
            play(atof(a));
        } else if (!strcmp(cmd, "state")) {
            LOGI("bot: state: %s", state_names[handle_screen()]);
        } else if (!strcmp(cmd, "ocr")) { // log the text on screen
            struct vision v;
            if (vision_look(&v, true, 5)) vision_log(&v, "ocr");
            else LOGE("bot: ocr: no frame");
        } else if (!strcmp(cmd, "ocrlog")) { // log the text on screen every 2 s for SECS
            double end = cb_now() + atof(a);
            while (cb_now() < end) {
                struct vision v;
                if (vision_look(&v, true, 2)) vision_log(&v, "ocr");
                sleep_s(1.5);
            }
        } else if (!strcmp(cmd, "activate")) { // bring the game to the front, as a watching player does
            cb_on_main(^{
              [NSApp activateIgnoringOtherApps:YES];
            });
        } else if (!strcmp(cmd, "quit")) {
            LOGI("bot: quit");
            _exit(0);
        } else LOGE("bot: unknown command '%s'", cmd);
    }
    LOGI("bot: script finished");
}

static void *bot_thread(void *arg) {
    const char *path = arg;
    FILE *f = fopen(path, "r");
    if (!f) {
        LOGE("bot: cannot read script %s", path);
        return NULL;
    }
    char **lines = NULL, buf[512];
    int n = 0;
    while (fgets(buf, sizeof buf, f)) {
        buf[strcspn(buf, "\r\n")] = 0;
        lines = realloc(lines, sizeof *lines * (n + 1));
        lines[n++] = strdup(buf);
    }
    fclose(f);
    @autoreleasepool {
        run(lines, n);
    }
    return NULL;
}

void autoplay_start(void) {
    const char *rec = getenv("DXH_AUTOPLAY_RECORD");
    if (rec && *rec && (rec_file = fopen(rec, "w"))) {
        rec_t0 = cb_now();
        autoplay_recording = true;
        LOGI("bot: recording input to %s", rec);
    }
    const char *script = getenv("DXH_AUTOPLAY");
    if (!script || !*script) return;
    cb_bot = true;
    setenv("DXH_NO_MOUSE_GRAB", "1", 1); // the bot must not capture the real cursor
    if (getenv("DXH_AUTOPLAY_OUT")) out_dir = getenv("DXH_AUTOPLAY_OUT");
    stats.start = cb_now();
    rng = getenv("DXH_AUTOPLAY_SEED") ? strtoull(getenv("DXH_AUTOPLAY_SEED"), NULL, 0) : (uint64_t)time(NULL);
    LOGI("bot: autoplay %s, seed %llu, screenshots in %s", script, (unsigned long long)rng, out_dir);
    int hang = getenv("DXH_AUTOPLAY_HANG") ? atoi(getenv("DXH_AUTOPLAY_HANG")) : 120;
    int every = getenv("DXH_AUTOPLAY_SHOTS") ? atoi(getenv("DXH_AUTOPLAY_SHOTS")) : 0;
    pthread_t t;
    pthread_create(&t, NULL, bot_thread, strdup(script));
    pthread_detach(t);
    if (hang > 0) pthread_create(&t, NULL, hang_thread, (void *)(intptr_t)hang), pthread_detach(t);
    if (every > 0) pthread_create(&t, NULL, shots_thread, (void *)(intptr_t)every), pthread_detach(t);
}
