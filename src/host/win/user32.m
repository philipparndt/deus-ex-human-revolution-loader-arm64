// user32: window classes, windows, the message queue and input, on Cocoa.
//
// Every guest window is a host record; top-level windows get an NSWindow when
// they are first shown (hidden helper windows never appear). Window and
// client rectangles are the same (no non-client area), so AdjustWindowRect
// leaves rectangles alone and the game gets exactly the client size it asks
// for. 1 Windows pixel = 1 point.
//
// Messages: one queue (the games pump and render on one thread). Cocoa events
// are converted into Windows messages while the guest peeks/gets messages.
#import <Cocoa/Cocoa.h>
#import <Carbon/Carbon.h>

#include "win.h"

#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wctype.h>

// --- messages ---------------------------------------------------------------------------------------
enum {
    WM_NULL = 0, WM_CREATE = 1, WM_DESTROY = 2, WM_MOVE = 3, WM_SIZE = 5, WM_ACTIVATE = 6, WM_SETFOCUS = 7,
    WM_KILLFOCUS = 8, WM_ENABLE = 0xa, WM_SETTEXT = 0xc, WM_GETTEXT = 0xd, WM_GETTEXTLENGTH = 0xe, WM_PAINT = 0xf,
    WM_CLOSE = 0x10, WM_QUIT = 0x12, WM_ERASEBKGND = 0x14, WM_SHOWWINDOW = 0x18, WM_ACTIVATEAPP = 0x1c,
    WM_SETCURSOR = 0x20, WM_MOUSEACTIVATE = 0x21, WM_GETMINMAXINFO = 0x24, WM_WINDOWPOSCHANGED = 0x47,
    WM_NCCREATE = 0x81, WM_NCDESTROY = 0x82, WM_NCCALCSIZE = 0x83, WM_NCHITTEST = 0x84, WM_NCACTIVATE = 0x86,
    WM_KEYDOWN = 0x100, WM_KEYUP = 0x101, WM_CHAR = 0x102, WM_SYSKEYDOWN = 0x104, WM_SYSKEYUP = 0x105,
    WM_SYSCHAR = 0x106, WM_COMMAND = 0x111, WM_SYSCOMMAND = 0x112, WM_TIMER = 0x113, WM_MOUSEMOVE = 0x200,
    WM_LBUTTONDOWN = 0x201, WM_LBUTTONUP = 0x202, WM_LBUTTONDBLCLK = 0x203, WM_RBUTTONDOWN = 0x204,
    WM_RBUTTONUP = 0x205, WM_MBUTTONDOWN = 0x207, WM_MBUTTONUP = 0x208, WM_MOUSEWHEEL = 0x20a,
    WM_CAPTURECHANGED = 0x215, WM_ENTERSIZEMOVE = 0x231, WM_EXITSIZEMOVE = 0x232, WM_USER = 0x400,
};
enum { WS_CHILD = 0x40000000, WS_VISIBLE = 0x10000000, WS_CAPTION = 0xc00000, WS_THICKFRAME = 0x40000,
       WS_POPUP = (int)0x80000000, WS_DISABLED = 0x8000000 };

struct msg {
    uint32_t hwnd, message, wparam, lparam, time;
    int32_t x, y;
    uint32_t tid; // receiving thread
};

#define QCAP 4096
static struct msg queue[QCAP];
static uint32_t qhead, qtail;
static pthread_mutex_t qlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t qcond = PTHREAD_COND_INITIALIZER;
static uint32_t main_tid; // thread that owns the windows and pumps Cocoa
static bool quit_posted;
static uint32_t quit_code;
static uint32_t msg_time(void) {
    extern uint32_t win_tick_count(void);
    return win_tick_count();
}

// cursor position in Windows screen coordinates (virtual while the cursor is hidden)
static int32_t cur_x, cur_y;

static void post_to(uint32_t tid, uint32_t hwnd, uint32_t m, uint32_t w, uint32_t l) {
    if (m == WM_ACTIVATE || m == WM_ACTIVATEAPP || m == WM_SETFOCUS || m == WM_KILLFOCUS)
        LOGD("user32: post %s(%u) to window %#x", m == WM_ACTIVATE ? "WM_ACTIVATE" : m == WM_ACTIVATEAPP ? "WM_ACTIVATEAPP" :
             m == WM_SETFOCUS ? "WM_SETFOCUS" : "WM_KILLFOCUS", w, hwnd);
    pthread_mutex_lock(&qlock);
    if (qtail - qhead < QCAP) queue[qtail++ % QCAP] = (struct msg){hwnd, m, w, l, msg_time(), cur_x, cur_y, tid};
    else LOGE("user32: message queue full, dropping %#x", m);
    pthread_cond_broadcast(&qcond);
    pthread_mutex_unlock(&qlock);
}
static uint32_t window_tid(uint32_t hwnd);
static void post(uint32_t hwnd, uint32_t m, uint32_t w, uint32_t l) { post_to(window_tid(hwnd), hwnd, m, w, l); }

// --- classes -------------------------------------------------------------------------------------------
struct wclass {
    char *name; // lower case UTF-8
    uint32_t atom, style, wndproc, cls_extra, wnd_extra, instance, icon, cursor, background, icon_sm;
    gaddr_t menu_name;
    bool unicode;
    uint8_t extra[64];
};
static struct wclass *classes[512];
static int nclasses;
static uint32_t next_atom = 0xc100;

static char *lowered(char *s) {
    for (char *p = s; p && *p; p++)
        if (*p >= 'A' && *p <= 'Z') *p += 32;
    return s;
}

static struct wclass *find_class(gaddr_t name_or_atom, bool wide) {
    if (name_or_atom < 0x10000) {
        for (int i = 0; i < nclasses; i++)
            if (classes[i]->atom == name_or_atom) return classes[i];
        return NULL;
    }
    char *n = lowered(wide ? win_wstr(name_or_atom) : win_astr(name_or_atom));
    struct wclass *c = NULL;
    for (int i = 0; i < nclasses && !c; i++)
        if (!strcmp(classes[i]->name, n)) c = classes[i];
    free(n);
    return c;
}

static uint32_t def_window_proc_addr;

static uint32_t register_class(gaddr_t wc, bool ex, bool wide) {
    gaddr_t p = ex ? wc + 4 : wc; // WNDCLASSEX starts with cbSize
    gaddr_t name = gread32(p + 36);
    struct wclass *c = find_class(name, wide);
    if (c) {
        win_set_last_error(1410); // ERROR_CLASS_ALREADY_EXISTS
        return 0;
    }
    c = calloc(1, sizeof *c);
    c->style = gread32(p);
    c->wndproc = gread32(p + 4);
    c->cls_extra = gread32(p + 8);
    c->wnd_extra = gread32(p + 12);
    c->instance = gread32(p + 16);
    c->icon = gread32(p + 20);
    c->cursor = gread32(p + 24);
    c->background = gread32(p + 28);
    c->menu_name = gread32(p + 32);
    c->name = lowered(name < 0x10000 ? strdup("#atom") : wide ? win_wstr(name) : win_astr(name));
    c->icon_sm = ex ? gread32(p + 40) : 0;
    c->unicode = wide;
    c->atom = next_atom++;
    if (nclasses < 512) classes[nclasses++] = c;
    LOGD("user32: class %s registered (proc %#x)", c->name, c->wndproc);
    return c->atom;
}
WAPI(user32, RegisterClassExA, 1) { RET(register_class(ARG(0), true, false)); }
WAPI(user32, RegisterClassExW, 1) { RET(register_class(ARG(0), true, true)); }
WAPI(user32, RegisterClassA, 1) { RET(register_class(ARG(0), false, false)); }
WAPI(user32, RegisterClassW, 1) { RET(register_class(ARG(0), false, true)); }
WAPI(user32, UnregisterClassA, 2) { RET(1); }
WAPI(user32, UnregisterClassW, 2) { RET(1); }

// GetClassInfoEx(instance, name, WNDCLASSEX*)
static uint32_t class_info(gaddr_t name, gaddr_t out, bool wide) {
    struct wclass *c = find_class(name, wide);
    if (!c) {
        char *n = name < 0x10000 ? strdup("#atom") : wide ? win_wstr(name) : win_astr(name);
        LOGD("user32: GetClassInfoEx(%s): no such class", n);
        free(n);
        win_set_last_error(1411); // ERROR_CLASS_DOES_NOT_EXIST
        return 0;
    }
    gaddr_t p = out + 4;
    gwrite32(p, c->style);
    gwrite32(p + 4, c->wndproc);
    gwrite32(p + 8, c->cls_extra);
    gwrite32(p + 12, c->wnd_extra);
    gwrite32(p + 16, c->instance);
    gwrite32(p + 20, c->icon);
    gwrite32(p + 24, c->cursor);
    gwrite32(p + 28, c->background);
    gwrite32(p + 32, c->menu_name);
    gwrite32(p + 36, name);
    gwrite32(p + 40, c->icon_sm);
    return c->atom;
}
WAPI(user32, GetClassInfoExA, 3) { RET(class_info(ARG(1), ARG(2), false)); }
WAPI(user32, GetClassInfoExW, 3) { RET(class_info(ARG(1), ARG(2), true)); }

// --- windows ----------------------------------------------------------------------------------------------
@class WinWindow;
struct wnd {
    uint32_t hwnd;
    struct wclass *cls;
    uint32_t wndproc;
    uint32_t style, exstyle, parent, owner, id, instance, userdata, menu;
    int32_t x, y, w, h; // top-level: screen; child: parent client coordinates
    char *title;
    uint8_t *extra;
    uint32_t nextra;
    struct prop { char *name; uint32_t atom, value; } props[16];
    int nprops;
    bool visible, destroyed, invalid;
    bool need_size; // overlapped window: WM_SIZE / WM_MOVE wait for the first ShowWindow (as on Windows)
    uint32_t tid; // creating thread
    WinWindow *ns;
    NSView *view;
    // Fullscreen device with its own resolution: the guest sees a w x h window at 0,0 (the
    // display mode), the host window is this rectangle of the screen; the picture is scaled.
    bool scaled;
    int32_t nx, ny, nw, nh;
};

#define MAX_WND 4096
static struct wnd *wtab[MAX_WND];
static const uint32_t DESKTOP = 0x10010;
static uint32_t focus_hwnd, active_hwnd, capture_hwnd;

static uint32_t hwnd_of(int i) { return 0x20000 + 4 * (uint32_t)i; }
static struct wnd *wnd_get(uint32_t h) {
    if (h < 0x20000 || (h & 3)) return NULL;
    uint32_t i = (h - 0x20000) / 4;
    return i < MAX_WND && wtab[i] && !wtab[i]->destroyed ? wtab[i] : NULL;
}

static uint32_t window_tid(uint32_t hwnd) {
    struct wnd *w = wnd_get(hwnd);
    return w ? w->tid : main_tid;
}

static int screen_h(void) { return (int)NSScreen.screens.firstObject.frame.size.height; }
static int screen_w(void) { return (int)NSScreen.screens.firstObject.frame.size.width; }

// window origin in screen coordinates (children: through their parents)
static void origin(struct wnd *w, int32_t *x, int32_t *y) {
    *x = w->x, *y = w->y;
    for (struct wnd *p = wnd_get(w->parent); p && (w->style & WS_CHILD); w = p, p = wnd_get(p->parent))
        *x += p->x, *y += p->y;
}

// Mouse positions between the host screen and what the guest takes for the screen
// (they differ while a scaled fullscreen window is active; the picture keeps its aspect).
static struct wnd *scaled_wnd(double *k, double *ox, double *oy) {
    struct wnd *w = wnd_get(active_hwnd);
    if (!w || !w->scaled || w->w <= 0 || w->h <= 0 || w->nw <= 0 || w->nh <= 0) return NULL;
    *k = fmin((double)w->nw / w->w, (double)w->nh / w->h);
    *ox = w->nx + (w->nw - w->w * *k) / 2, *oy = w->ny + (w->nh - w->h * *k) / 2;
    return w;
}
static void host_to_guest(int32_t *x, int32_t *y) {
    double k, ox, oy;
    struct wnd *w = scaled_wnd(&k, &ox, &oy);
    if (!w) return;
    *x = w->x + (int32_t)lround((*x - ox) / k), *y = w->y + (int32_t)lround((*y - oy) / k);
}
static void guest_to_host(int32_t *x, int32_t *y) {
    double k, ox, oy;
    struct wnd *w = scaled_wnd(&k, &ox, &oy);
    if (!w) return;
    *x = (int32_t)lround(ox + (*x - w->x) * k), *y = (int32_t)lround(oy + (*y - w->y) * k);
}

static uint32_t call_proc(uint32_t proc, uint32_t hwnd, uint32_t m, uint32_t w, uint32_t l) {
    uint32_t a[4] = {hwnd, m, w, l};
    return (uint32_t)cpu_call(proc, 4, a);
}

static uint32_t wsend(uint32_t hwnd, uint32_t m, uint32_t wp, uint32_t lp) {
    struct wnd *w = wnd_get(hwnd);
    if (!w || !w->wndproc) return 0;
    return call_proc(w->wndproc, hwnd, m, wp, lp);
}

void win_post_message(uint32_t hwnd, uint32_t m, uint32_t wp, uint32_t lp) { post(hwnd, m, wp, lp); }
uint32_t win_send_message(uint32_t hwnd, uint32_t m, uint32_t wp, uint32_t lp) { return wsend(hwnd, m, wp, lp); }

static void send_size(struct wnd *w) { wsend(w->hwnd, WM_SIZE, 0, (uint32_t)(w->h & 0xffff) << 16 | (w->w & 0xffff)); }
static void send_move(struct wnd *w) { wsend(w->hwnd, WM_MOVE, 0, (uint32_t)(w->y & 0xffff) << 16 | (w->x & 0xffff)); }

// DXH_WIN_BACKGROUND=1 (tests while the machine is in use): windows do not take the focus
// and the game is told it is active all the time.
static bool background_test(void) {
    static int on = -1;
    if (on < 0) on = getenv("DXH_WIN_BACKGROUND") && atoi(getenv("DXH_WIN_BACKGROUND")) > 0;
    return on;
}

// Activation messages are sent, not posted, as on Windows: a game that empties its queue
// without dispatching (Invisible War while it starts) would lose them and stay inactive.
static void activation(uint32_t hwnd, bool on) {
    void (*deliver)(uint32_t, uint32_t, uint32_t, uint32_t) = post;
    if (win_thread_id() == window_tid(hwnd)) deliver = (void (*)(uint32_t, uint32_t, uint32_t, uint32_t))wsend;
    LOGI("user32: window %#x %s", hwnd, on ? "activated" : "deactivated (a game may pause until it is active again)");
    if (on) {
        deliver(hwnd, WM_ACTIVATEAPP, 1, 0);
        deliver(hwnd, WM_ACTIVATE, 1, 0);
        deliver(hwnd, WM_SETFOCUS, 0, 0);
    } else {
        deliver(hwnd, WM_ACTIVATE, 0, 0);
        deliver(hwnd, WM_KILLFOCUS, 0, 0);
        deliver(hwnd, WM_ACTIVATEAPP, 0, 0);
    }
}

@interface WinView : NSView
@property uint32_t hwnd;
@end
@implementation WinView
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)isFlipped { return YES; }
- (void)keyDown:(NSEvent *)e {} // handled in the pump; no beep
- (void)keyUp:(NSEvent *)e {}
@end

@interface WinWindow : NSWindow <NSWindowDelegate>
@property uint32_t hwnd;
@end
@implementation WinWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
- (BOOL)windowShouldClose:(NSWindow *)sender {
    post(self.hwnd, WM_CLOSE, 0, 0);
    return NO;
}
- (void)windowDidResize:(NSNotification *)n {
    struct wnd *w = wnd_get(self.hwnd);
    if (!w) return;
    NSRect c = [self contentRectForFrameRect:self.frame];
    int nw = (int)c.size.width, nh = (int)c.size.height;
    if (w->scaled) {
        w->nw = nw, w->nh = nh;
        return;
    }
    if (nw != w->w || nh != w->h) {
        w->w = nw, w->h = nh;
        extern void win_gl_view_resized(uint32_t hwnd);
        win_gl_view_resized(w->hwnd);
        post(w->hwnd, WM_SIZE, 0, (uint32_t)(nh & 0xffff) << 16 | (nw & 0xffff));
    }
}
- (void)windowDidMove:(NSNotification *)n {
    struct wnd *w = wnd_get(self.hwnd);
    if (!w) return;
    NSRect c = [self contentRectForFrameRect:self.frame];
    int x = (int)c.origin.x, y = screen_h() - (int)(c.origin.y + c.size.height);
    if (w->scaled) w->nx = x, w->ny = y;
    else w->x = x, w->y = y;
}
- (void)windowDidBecomeKey:(NSNotification *)n {
    active_hwnd = focus_hwnd = self.hwnd;
    activation(self.hwnd, true);
}
- (void)windowDidResignKey:(NSNotification *)n {
    if (background_test()) return;
    activation(self.hwnd, false);
}
@end

void *win_hwnd_view(uint32_t hwnd) {
    struct wnd *w = wnd_get(hwnd);
    while (w && !w->view && (w->style & WS_CHILD)) w = wnd_get(w->parent); // children draw into the top-level view
    return w ? (__bridge void *)w->view : NULL;
}
// Size of the window on the host screen (points).
bool win_hwnd_host_size(uint32_t hwnd, int *cw, int *ch) {
    struct wnd *w = wnd_get(hwnd);
    if (!w) return false;
    *cw = w->scaled ? w->nw : w->w, *ch = w->scaled ? w->nh : w->h;
    return true;
}
bool win_hwnd_size(uint32_t hwnd, int *cw, int *ch) {
    struct wnd *w = wnd_get(hwnd);
    if (!w) return false;
    *cw = w->w, *ch = w->h;
    return true;
}

static void ns_frame(struct wnd *w) {
    if (!w->ns) return;
    NSRect c = NSMakeRect(w->x, screen_h() - w->y - w->h, w->w > 0 ? w->w : 1, w->h > 0 ? w->h : 1);
    if (w->scaled) c = NSMakeRect(w->nx, screen_h() - w->ny - w->nh, w->nw, w->nh);
    [w->ns setFrame:[w->ns frameRectForContentRect:c] display:YES];
}

static void ensure_ns(struct wnd *w) {
    if (w->ns || (w->style & WS_CHILD)) return;
    NSWindowStyleMask sm = NSWindowStyleMaskBorderless;
    if ((w->style & WS_CAPTION) == WS_CAPTION)
        sm = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable;
    if (w->style & WS_THICKFRAME) sm |= NSWindowStyleMaskResizable;
    NSRect c = NSMakeRect(w->x, screen_h() - w->y - w->h, w->w > 0 ? w->w : 640, w->h > 0 ? w->h : 480);
    if (w->scaled) c = NSMakeRect(w->nx, screen_h() - w->ny - w->nh, w->nw, w->nh);
    WinWindow *ns = [[WinWindow alloc] initWithContentRect:c styleMask:sm backing:NSBackingStoreBuffered defer:NO];
    ns.hwnd = w->hwnd;
    ns.delegate = ns;
    ns.releasedWhenClosed = NO;
    ns.acceptsMouseMovedEvents = YES;
    ns.title = [NSString stringWithUTF8String:w->title ? w->title : ""];
    ns.backgroundColor = NSColor.blackColor;
    WinView *v = [[WinView alloc] initWithFrame:NSMakeRect(0, 0, c.size.width, c.size.height)];
    v.hwnd = w->hwnd;
    v.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    ns.contentView = v;
    [ns makeFirstResponder:v];
    w->ns = ns;
    w->view = v;
    LOGI("user32: window %#x \"%s\" %dx%d at %d,%d", w->hwnd, w->title ? w->title : "", w->w, w->h, w->x, w->y);
}

// CreateWindowEx(exstyle, class, title, style, x, y, w, h, parent, menu, instance, param)
static uint32_t create_window(struct guest_regs *r, bool wide) {
    struct wclass *c = find_class(ARG(1), wide);
    if (!c) {
        char *n = ARG(1) < 0x10000 ? strdup("#atom") : wide ? win_wstr(ARG(1)) : win_astr(ARG(1));
        LOGE("user32: CreateWindowEx: unknown class %s", n);
        free(n);
        win_set_last_error(1407); // ERROR_CANNOT_FIND_WND_CLASS
        return 0;
    }
    int i = 0;
    while (i < MAX_WND && wtab[i]) i++;
    if (i == MAX_WND) fatal("user32: too many windows");
    struct wnd *w = calloc(1, sizeof *w);
    w->hwnd = hwnd_of(i);
    w->tid = win_thread_id();
    w->cls = c;
    w->wndproc = c->wndproc;
    w->exstyle = ARG(0);
    w->style = ARG(3);
    w->title = ARG(2) ? (wide ? win_wstr(ARG(2)) : win_astr(ARG(2))) : strdup("");
    int32_t x = ARGI(4), y = ARGI(5), cw = ARGI(6), ch = ARGI(7);
    if (x == (int32_t)0x80000000) x = 100, y = 100;
    if (cw == (int32_t)0x80000000) cw = 640, ch = 480;
    w->x = x, w->y = y, w->w = cw, w->h = ch;
    w->parent = ARG(8);
    if (!(w->style & WS_CHILD)) w->owner = w->parent, w->parent = 0;
    if (w->style & WS_CHILD) w->id = ARG(9);
    else w->menu = ARG(9);
    w->instance = ARG(10);
    w->nextra = c->wnd_extra;
    w->extra = calloc(1, w->nextra + 4);
    wtab[i] = w;
    LOGD("user32: CreateWindowEx(%s, \"%s\", %#x) = %#x", c->name, w->title, w->style, w->hwnd);

    // CREATESTRUCT: param, instance, menu, parent, cy, cx, y, x, style, name, class, exstyle
    gaddr_t cs = gheap_calloc(1, 48);
    gwrite32(cs, ARG(11));
    gwrite32(cs + 4, ARG(10));
    gwrite32(cs + 8, ARG(9));
    gwrite32(cs + 12, ARG(8));
    gwrite32(cs + 16, (uint32_t)ch);
    gwrite32(cs + 20, (uint32_t)cw);
    gwrite32(cs + 24, (uint32_t)y);
    gwrite32(cs + 28, (uint32_t)x);
    gwrite32(cs + 32, w->style);
    gwrite32(cs + 36, ARG(2));
    gwrite32(cs + 40, ARG(1));
    gwrite32(cs + 44, ARG(0));
    uint32_t h = w->hwnd;
    if (!wsend(h, WM_NCCREATE, 0, cs)) {
        LOGI("user32: WM_NCCREATE refused for %s", c->name);
        gheap_free(cs);
        wtab[i] = NULL;
        return 0;
    }
    if (wsend(h, WM_CREATE, 0, cs) == 0xffffffff) {
        gheap_free(cs);
        wtab[i] = NULL;
        return 0;
    }
    gheap_free(cs);
    if (!wnd_get(h)) return 0; // destroyed during creation
    // Unity's window procedure handles WM_SIZE with its graphics device, which
    // exists only after the window: its first WM_SIZE / WM_MOVE wait for
    // ShowWindow. (Our client size is the outer size, so Unity sees a resize
    // that Windows would not report.) Other games (Unreal) get them here.
    if (strcasecmp(c->name, "UnityWndClass")) {
        send_size(w);
        send_move(w);
    } else
        w->need_size = true;
    if (w->style & WS_VISIBLE) {
        w->style &= ~(uint32_t)WS_VISIBLE;
        extern void win_show_window(uint32_t hwnd, int cmd);
        win_show_window(h, 5);
    }
    return h;
}
WAPI(user32, CreateWindowExA, 12) { RET(create_window(r, false)); }
WAPI(user32, CreateWindowExW, 12) { RET(create_window(r, true)); }

static void destroy(uint32_t h) {
    struct wnd *w = wnd_get(h);
    if (!w) return;
    for (int i = 0; i < MAX_WND; i++)
        if (wtab[i] && !wtab[i]->destroyed && (wtab[i]->parent == h || wtab[i]->owner == h)) destroy(wtab[i]->hwnd);
    wsend(h, WM_DESTROY, 0, 0);
    wsend(h, WM_NCDESTROY, 0, 0);
    w->destroyed = true;
    if (w->ns) {
        [w->ns orderOut:nil];
        [w->ns close];
    }
    if (focus_hwnd == h) focus_hwnd = 0;
    if (active_hwnd == h) active_hwnd = 0;
    if (capture_hwnd == h) capture_hwnd = 0;
}
WAPI(user32, DestroyWindow, 1) {
    if (!wnd_get(ARG(0))) RET(0);
    destroy(ARG(0));
    RET(1);
}

void win_show_window(uint32_t hwnd, int cmd) {
    struct wnd *w = wnd_get(hwnd);
    if (!w) return;
    bool show = cmd != 0;
    if (show == w->visible) return;
    w->visible = show;
    if (show) w->style |= WS_VISIBLE;
    else w->style &= ~(uint32_t)WS_VISIBLE;
    wsend(hwnd, WM_SHOWWINDOW, show, 0);
    if (show && w->need_size) {
        w->need_size = false;
        send_size(w);
        send_move(w);
    }
    if (w->style & WS_CHILD) return;
    if (show) {
        ensure_ns(w);
        if (background_test()) {
            [w->ns orderBack:nil];
            activation(hwnd, true);
        } else {
            [NSApp activateIgnoringOtherApps:YES];
            [w->ns makeKeyAndOrderFront:nil];
        }
        active_hwnd = focus_hwnd = hwnd;
    } else if (w->ns)
        [w->ns orderOut:nil];
}
WAPI(user32, ShowWindow, 2) {
    struct wnd *w = wnd_get(ARG(0));
    bool was = w && w->visible;
    win_show_window(ARG(0), (int)ARG(1));
    RET(was);
}
WAPI(user32, IsWindow, 1) { RET(wnd_get(ARG(0)) != NULL); }
WAPI(user32, IsWindowVisible, 1) {
    struct wnd *w = wnd_get(ARG(0));
    RET(w && w->visible);
}
WAPI(user32, IsZoomed, 1) { RET(0); }
WAPI(user32, IsIconic, 1) { RET(0); }
WAPI(user32, EnableWindow, 2) {
    struct wnd *w = wnd_get(ARG(0));
    if (!w) RET(0);
    bool was_disabled = (w->style & WS_DISABLED) != 0;
    if (ARG(1)) w->style &= ~(uint32_t)WS_DISABLED;
    else w->style |= WS_DISABLED;
    RET(was_disabled);
}
WAPI(user32, IsWindowEnabled, 1) {
    struct wnd *w = wnd_get(ARG(0));
    RET(w && !(w->style & WS_DISABLED));
}

static void set_pos(struct wnd *w, int32_t x, int32_t y, int32_t cw, int32_t ch, bool move, bool size) {
    bool moved = move && (x != w->x || y != w->y), sized = size && (cw != w->w || ch != w->h);
    if (move) w->x = x, w->y = y;
    if (size) w->w = cw, w->h = ch;
    if (moved || sized) ns_frame(w);
    if (sized) {
        extern void win_gl_view_resized(uint32_t hwnd);
        win_gl_view_resized(w->hwnd);
        send_size(w);
    }
    if (moved) send_move(w);
}

// Direct3D fullscreen devices: the guest gets a window of the display mode's size at 0,0;
// on the host it covers the rectangle x, y, cw, ch of the screen.
void win_set_fullscreen(uint32_t hwnd, int mode_w, int mode_h, int x, int y, int cw, int ch) {
    struct wnd *w = wnd_get(hwnd);
    if (!w) return;
    w->scaled = true;
    w->nx = x, w->ny = y, w->nw = cw, w->nh = ch;
    ns_frame(w);
    set_pos(w, 0, 0, mode_w, mode_h, true, true);
}
void win_screen_size(int *w, int *h) { *w = screen_w(), *h = screen_h(); }

// SetWindowPos(hwnd, after, x, y, cx, cy, flags)
WAPI(user32, SetWindowPos, 7) {
    struct wnd *w = wnd_get(ARG(0));
    if (!w) RET(0);
    uint32_t f = ARG(6);
    set_pos(w, ARGI(2), ARGI(3), ARGI(4), ARGI(5), !(f & 2), !(f & 1));
    if (f & 0x40) win_show_window(w->hwnd, 5);
    if (f & 0x80) win_show_window(w->hwnd, 0);
    RET(1);
}
WAPI(user32, MoveWindow, 6) {
    struct wnd *w = wnd_get(ARG(0));
    if (!w) RET(0);
    set_pos(w, ARGI(1), ARGI(2), ARGI(3), ARGI(4), true, true);
    RET(1);
}

static void put_rect(gaddr_t p, int32_t l, int32_t t, int32_t rr, int32_t b) {
    gwrite32(p, (uint32_t)l);
    gwrite32(p + 4, (uint32_t)t);
    gwrite32(p + 8, (uint32_t)rr);
    gwrite32(p + 12, (uint32_t)b);
}

WAPI(user32, GetClientRect, 2) {
    if (ARG(0) == DESKTOP || ARG(0) == 0) {
        put_rect(ARG(1), 0, 0, screen_w(), screen_h());
        RET(1);
    }
    struct wnd *w = wnd_get(ARG(0));
    if (!w) RET(0);
    put_rect(ARG(1), 0, 0, w->w, w->h);
    RET(1);
}
WAPI(user32, GetWindowRect, 2) {
    if (ARG(0) == DESKTOP || ARG(0) == 0) {
        put_rect(ARG(1), 0, 0, screen_w(), screen_h());
        RET(1);
    }
    struct wnd *w = wnd_get(ARG(0));
    if (!w) RET(0);
    int32_t x, y;
    origin(w, &x, &y);
    put_rect(ARG(1), x, y, x + w->w, y + w->h);
    RET(1);
}
WAPI(user32, AdjustWindowRect, 3) { RET(1); }
WAPI(user32, AdjustWindowRectEx, 4) { RET(1); }
WAPI(user32, GetDesktopWindow, 0) { RET(DESKTOP); }

static void client_origin(uint32_t h, int32_t *x, int32_t *y) {
    struct wnd *w = wnd_get(h);
    *x = *y = 0;
    if (w) origin(w, x, y);
}
WAPI(user32, ClientToScreen, 2) {
    int32_t x, y;
    client_origin(ARG(0), &x, &y);
    gwrite32(ARG(1), gread32(ARG(1)) + (uint32_t)x);
    gwrite32(ARG(1) + 4, gread32(ARG(1) + 4) + (uint32_t)y);
    RET(1);
}
WAPI(user32, ScreenToClient, 2) {
    int32_t x, y;
    client_origin(ARG(0), &x, &y);
    gwrite32(ARG(1), gread32(ARG(1)) - (uint32_t)x);
    gwrite32(ARG(1) + 4, gread32(ARG(1) + 4) - (uint32_t)y);
    RET(1);
}
// MapWindowPoints(from, to, points, n)
WAPI(user32, MapWindowPoints, 4) {
    int32_t fx, fy, tx, ty;
    client_origin(ARG(0), &fx, &fy);
    client_origin(ARG(1), &tx, &ty);
    int32_t dx = fx - tx, dy = fy - ty;
    for (uint32_t i = 0; i < ARG(3); i++) {
        gaddr_t p = ARG(2) + 8 * i;
        gwrite32(p, gread32(p) + (uint32_t)dx);
        gwrite32(p + 4, gread32(p + 4) + (uint32_t)dy);
    }
    RET((uint32_t)(dy & 0xffff) << 16 | (dx & 0xffff));
}

// Get/SetWindowLong
static uint32_t *long_slot(struct wnd *w, int32_t idx) {
    switch (idx) {
    case -4: return &w->wndproc;
    case -6: return &w->instance;
    case -8: return &w->owner;
    case -12: return &w->id;
    case -16: return &w->style;
    case -20: return &w->exstyle;
    case -21: return &w->userdata;
    default: break;
    }
    if (idx >= 0 && (uint32_t)idx + 4 <= w->nextra) return (uint32_t *)(w->extra + idx);
    return NULL;
}
static uint32_t get_long(uint32_t h, int32_t idx) {
    struct wnd *w = wnd_get(h);
    uint32_t *s = w ? long_slot(w, idx) : NULL;
    if (!s) {
        win_set_last_error(1413); // ERROR_INVALID_INDEX
        return 0;
    }
    uint32_t v;
    memcpy(&v, s, 4);
    return v;
}
static uint32_t set_long(uint32_t h, int32_t idx, uint32_t v) {
    struct wnd *w = wnd_get(h);
    uint32_t *s = w ? long_slot(w, idx) : NULL;
    if (!s) return 0;
    uint32_t old;
    memcpy(&old, s, 4);
    memcpy(s, &v, 4);
    if (idx == -16 && w->ns) { // style change: title bar / borders
        bool caption = (v & WS_CAPTION) == WS_CAPTION;
        NSWindowStyleMask sm = caption ? NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable
                                       : NSWindowStyleMaskBorderless;
        if (v & WS_THICKFRAME) sm |= NSWindowStyleMaskResizable;
        w->ns.styleMask = sm;
        ns_frame(w);
    }
    return old;
}
WAPI(user32, GetWindowLongA, 2) { RET(get_long(ARG(0), ARGI(1))); }
WAPI(user32, GetWindowLongW, 2) { RET(get_long(ARG(0), ARGI(1))); }
WAPI(user32, SetWindowLongA, 3) { RET(set_long(ARG(0), ARGI(1), ARG(2))); }
WAPI(user32, SetWindowLongW, 3) { RET(set_long(ARG(0), ARGI(1), ARG(2))); }

static uint32_t *class_slot(struct wclass *c, int32_t idx) {
    switch (idx) {
    case -24: return &c->wndproc;
    case -26: return &c->style;
    case -12: return &c->cursor;
    case -14: return &c->icon;
    case -34: return &c->icon_sm;
    case -10: return &c->background;
    case -16: return &c->instance;
    default: return idx >= 0 && idx + 4 <= 64 ? (uint32_t *)(c->extra + idx) : NULL;
    }
}
static uint32_t class_long(uint32_t h, int32_t idx, bool set, uint32_t v) {
    struct wnd *w = wnd_get(h);
    uint32_t *s = w ? class_slot(w->cls, idx) : NULL;
    if (!s) return 0;
    uint32_t old;
    memcpy(&old, s, 4);
    if (set) memcpy(s, &v, 4);
    return old;
}
WAPI(user32, GetClassLongA, 2) { RET(class_long(ARG(0), ARGI(1), false, 0)); }
WAPI(user32, GetClassLongW, 2) { RET(class_long(ARG(0), ARGI(1), false, 0)); }
WAPI(user32, SetClassLongA, 3) { RET(class_long(ARG(0), ARGI(1), true, ARG(2))); }
WAPI(user32, SetClassLongW, 3) { RET(class_long(ARG(0), ARGI(1), true, ARG(2))); }

// window properties
static struct prop *find_prop(struct wnd *w, gaddr_t name, bool wide, bool create) {
    char *n = name < 0x10000 ? NULL : (wide ? win_wstr(name) : win_astr(name));
    struct prop *p = NULL;
    for (int i = 0; i < w->nprops && !p; i++)
        if (n ? (w->props[i].name && !strcmp(w->props[i].name, n)) : w->props[i].atom == name) p = &w->props[i];
    if (!p && create && w->nprops < 16) {
        p = &w->props[w->nprops++];
        p->name = n ? strdup(n) : NULL;
        p->atom = n ? 0 : name;
    }
    free(n);
    return p;
}
static uint32_t set_prop(uint32_t h, gaddr_t name, uint32_t v, bool wide) {
    struct wnd *w = wnd_get(h);
    struct prop *p = w ? find_prop(w, name, wide, true) : NULL;
    if (!p) return 0;
    p->value = v;
    return 1;
}
static uint32_t get_prop(uint32_t h, gaddr_t name, bool wide, bool remove) {
    struct wnd *w = wnd_get(h);
    struct prop *p = w ? find_prop(w, name, wide, false) : NULL;
    if (!p) return 0;
    uint32_t v = p->value;
    if (remove) {
        free(p->name);
        *p = w->props[--w->nprops];
    }
    return v;
}
WAPI(user32, SetPropA, 3) { RET(set_prop(ARG(0), ARG(1), ARG(2), false)); }
WAPI(user32, SetPropW, 3) { RET(set_prop(ARG(0), ARG(1), ARG(2), true)); }
WAPI(user32, GetPropA, 2) { RET(get_prop(ARG(0), ARG(1), false, false)); }
WAPI(user32, GetPropW, 2) { RET(get_prop(ARG(0), ARG(1), true, false)); }
WAPI(user32, RemovePropA, 2) { RET(get_prop(ARG(0), ARG(1), false, true)); }
WAPI(user32, RemovePropW, 2) { RET(get_prop(ARG(0), ARG(1), true, true)); }

// text
static void set_title(struct wnd *w, char *t) {
    free(w->title);
    w->title = t ? t : strdup("");
    if (w->ns) w->ns.title = [NSString stringWithUTF8String:w->title];
}
WAPI(user32, SetWindowTextA, 2) {
    struct wnd *w = wnd_get(ARG(0));
    if (w) set_title(w, win_astr(ARG(1)));
    RET(w != NULL);
}
WAPI(user32, SetWindowTextW, 2) {
    struct wnd *w = wnd_get(ARG(0));
    if (w) set_title(w, win_wstr(ARG(1)));
    RET(w != NULL);
}
WAPI(user32, GetWindowTextA, 3) {
    struct wnd *w = wnd_get(ARG(0));
    RET(w ? win_put_astr(ARG(1), ARG(2), w->title) : 0);
}
WAPI(user32, GetWindowTextW, 3) {
    struct wnd *w = wnd_get(ARG(0));
    RET(w ? win_put_wstr(ARG(1), ARG(2), w->title) : 0);
}
WAPI(user32, GetWindowTextLengthW, 1) {
    struct wnd *w = wnd_get(ARG(0));
    RET(w ? win_wlen_utf8(w->title) : 0);
}

// --- default window procedure --------------------------------------------------------------------------------
static uint32_t def_proc(uint32_t h, uint32_t m, uint32_t wp, uint32_t lp, bool wide) {
    struct wnd *w = wnd_get(h);
    switch (m) {
    case WM_NCCREATE:
        if (w && lp) {
            gaddr_t name = gread32(lp + 36);
            if (name) set_title(w, wide ? win_wstr(name) : win_astr(name));
        }
        return 1;
    case WM_CLOSE: destroy(h); return 0;
    case WM_SETTEXT:
        if (w) set_title(w, wide ? win_wstr(lp) : win_astr(lp));
        return 1;
    case WM_GETTEXT:
        if (!w || !wp) return 0;
        return wide ? win_put_wstr(lp, wp, w->title) : win_put_astr(lp, wp, w->title);
    case WM_GETTEXTLENGTH: return w ? (wide ? win_wlen_utf8(w->title) : (uint32_t)strlen(w->title)) : 0;
    case WM_ERASEBKGND: return 1;
    case WM_NCHITTEST: return 1; // HTCLIENT
    case WM_MOUSEACTIVATE: return 1; // MA_ACTIVATE
    case WM_NCACTIVATE: return 1;
    case WM_PAINT:
        if (w) w->invalid = false;
        return 0;
    case WM_SYSCOMMAND:
        if ((wp & 0xfff0) == 0xf060) wsend(h, WM_CLOSE, 0, 0); // SC_CLOSE
        return 0;
    case WM_SYSKEYDOWN:
        if (wp == 0x73 && (lp & (1u << 29))) wsend(h, WM_SYSCOMMAND, 0xf060, 0); // Alt+F4
        return 0;
    case 0x11: return 1; // WM_QUERYENDSESSION
    default: return 0;
    }
}
WAPI(user32, DefWindowProcA, 4) { RET(def_proc(ARG(0), ARG(1), ARG(2), ARG(3), false)); }
WAPI(user32, DefWindowProcW, 4) { RET(def_proc(ARG(0), ARG(1), ARG(2), ARG(3), true)); }
WAPI(user32, DefMDIChildProcA, 4) { RET(def_proc(ARG(0), ARG(1), ARG(2), ARG(3), false)); }
WAPI(user32, DefMDIChildProcW, 4) { RET(def_proc(ARG(0), ARG(1), ARG(2), ARG(3), true)); }
WAPI(user32, DefDlgProcA, 4) { RET(def_proc(ARG(0), ARG(1), ARG(2), ARG(3), false)); }
WAPI(user32, DefDlgProcW, 4) { RET(def_proc(ARG(0), ARG(1), ARG(2), ARG(3), true)); }

WAPI(user32, CallWindowProcA, 5) { RET(call_proc(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4))); }
WAPI(user32, CallWindowProcW, 5) { RET(call_proc(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4))); }

WAPI(user32, SendMessageA, 4) { RET(wsend(ARG(0), ARG(1), ARG(2), ARG(3))); }
WAPI(user32, SendMessageW, 4) { RET(wsend(ARG(0), ARG(1), ARG(2), ARG(3))); }
WAPI(user32, PostMessageA, 4) {
    post(ARG(0), ARG(1), ARG(2), ARG(3));
    RET(1);
}
WAPI(user32, PostMessageW, 4) {
    post(ARG(0), ARG(1), ARG(2), ARG(3));
    RET(1);
}
WAPI(user32, PostThreadMessageA, 4) {
    post_to(ARG(0), 0, ARG(1), ARG(2), ARG(3));
    RET(1);
}
WAPI(user32, PostThreadMessageW, 4) {
    post_to(ARG(0), 0, ARG(1), ARG(2), ARG(3));
    RET(1);
}
void win_post_thread_message(uint32_t tid, uint32_t m, uint32_t wp, uint32_t lp) { post_to(tid, 0, m, wp, lp); }
WAPI(user32, PostQuitMessage, 1) {
    quit_posted = true;
    quit_code = ARG(0);
}

// built-in control classes: windows that only keep their text
static void register_builtin(const char *name) {
    struct wclass *c = calloc(1, sizeof *c);
    c->name = strdup(name);
    c->wndproc = def_window_proc_addr;
    c->atom = next_atom++;
    c->wnd_extra = 32;
    classes[nclasses++] = c;
}

// --- input: Cocoa events -> messages -----------------------------------------------------------------------------
static uint8_t key_state[256]; // bit 7: down, bit 0: toggled
static int cursor_count;       // ShowCursor counter (>= 0: visible)
static bool relative_mouse;    // cursor hidden over the game: deltas move the virtual cursor
static bool scripted_cursor;   // DXH_WIN_INPUT placed the cursor: ignore the real mouse

// macOS virtual key code -> Windows VK
static const uint8_t vk_of[128] = {
    [kVK_ANSI_A] = 'A', [kVK_ANSI_B] = 'B', [kVK_ANSI_C] = 'C', [kVK_ANSI_D] = 'D', [kVK_ANSI_E] = 'E',
    [kVK_ANSI_F] = 'F', [kVK_ANSI_G] = 'G', [kVK_ANSI_H] = 'H', [kVK_ANSI_I] = 'I', [kVK_ANSI_J] = 'J',
    [kVK_ANSI_K] = 'K', [kVK_ANSI_L] = 'L', [kVK_ANSI_M] = 'M', [kVK_ANSI_N] = 'N', [kVK_ANSI_O] = 'O',
    [kVK_ANSI_P] = 'P', [kVK_ANSI_Q] = 'Q', [kVK_ANSI_R] = 'R', [kVK_ANSI_S] = 'S', [kVK_ANSI_T] = 'T',
    [kVK_ANSI_U] = 'U', [kVK_ANSI_V] = 'V', [kVK_ANSI_W] = 'W', [kVK_ANSI_X] = 'X', [kVK_ANSI_Y] = 'Y',
    [kVK_ANSI_Z] = 'Z', [kVK_ANSI_0] = '0', [kVK_ANSI_1] = '1', [kVK_ANSI_2] = '2', [kVK_ANSI_3] = '3',
    [kVK_ANSI_4] = '4', [kVK_ANSI_5] = '5', [kVK_ANSI_6] = '6', [kVK_ANSI_7] = '7', [kVK_ANSI_8] = '8',
    [kVK_ANSI_9] = '9', [kVK_Return] = 0x0d, [kVK_Tab] = 0x09, [kVK_Space] = 0x20, [kVK_Delete] = 0x08,
    [kVK_Escape] = 0x1b, [kVK_Command] = 0x5b, [kVK_Shift] = 0x10, [kVK_CapsLock] = 0x14, [kVK_Option] = 0x12,
    [kVK_Control] = 0x11, [kVK_RightShift] = 0x10, [kVK_RightOption] = 0x12, [kVK_RightControl] = 0x11,
    [kVK_F1] = 0x70, [kVK_F2] = 0x71, [kVK_F3] = 0x72, [kVK_F4] = 0x73, [kVK_F5] = 0x74, [kVK_F6] = 0x75,
    [kVK_F7] = 0x76, [kVK_F8] = 0x77, [kVK_F9] = 0x78, [kVK_F10] = 0x79, [kVK_F11] = 0x7a, [kVK_F12] = 0x7b,
    [kVK_Home] = 0x24, [kVK_PageUp] = 0x21, [kVK_ForwardDelete] = 0x2e, [kVK_End] = 0x23, [kVK_PageDown] = 0x22,
    [kVK_LeftArrow] = 0x25, [kVK_RightArrow] = 0x27, [kVK_DownArrow] = 0x28, [kVK_UpArrow] = 0x26,
    [kVK_ANSI_Minus] = 0xbd, [kVK_ANSI_Equal] = 0xbb, [kVK_ANSI_LeftBracket] = 0xdb,
    [kVK_ANSI_RightBracket] = 0xdd, [kVK_ANSI_Backslash] = 0xdc, [kVK_ANSI_Semicolon] = 0xba,
    [kVK_ANSI_Quote] = 0xde, [kVK_ANSI_Grave] = 0xc0, [kVK_ANSI_Comma] = 0xbc, [kVK_ANSI_Period] = 0xbe,
    [kVK_ANSI_Slash] = 0xbf, [kVK_ISO_Section] = 0xe2, [kVK_ANSI_Keypad0] = 0x60, [kVK_ANSI_Keypad1] = 0x61,
    [kVK_ANSI_Keypad2] = 0x62, [kVK_ANSI_Keypad3] = 0x63, [kVK_ANSI_Keypad4] = 0x64, [kVK_ANSI_Keypad5] = 0x65,
    [kVK_ANSI_Keypad6] = 0x66, [kVK_ANSI_Keypad7] = 0x67, [kVK_ANSI_Keypad8] = 0x68, [kVK_ANSI_Keypad9] = 0x69,
    [kVK_ANSI_KeypadMultiply] = 0x6a, [kVK_ANSI_KeypadPlus] = 0x6b, [kVK_ANSI_KeypadMinus] = 0x6d,
    [kVK_ANSI_KeypadDecimal] = 0x6e, [kVK_ANSI_KeypadDivide] = 0x6f, [kVK_ANSI_KeypadEnter] = 0x0d,
};
// Windows scan codes (set 1) for the lParam of key messages
static uint8_t scan_of(uint8_t vk) {
    if (vk >= 'A' && vk <= 'Z') {
        static const uint8_t s[26] = {0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                      0x31, 0x18, 0x19, 0x10, 0x13, 0x1f, 0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15, 0x2c};
        return s[vk - 'A'];
    }
    if (vk >= '1' && vk <= '9') return (uint8_t)(2 + vk - '1');
    switch (vk) {
    case '0': return 0x0b;
    case 0x1b: return 0x01;
    case 0x0d: return 0x1c;
    case 0x20: return 0x39;
    case 0x08: return 0x0e;
    case 0x09: return 0x0f;
    case 0x10: return 0x2a;
    case 0x11: return 0x1d;
    case 0x12: return 0x38;
    case 0xc0: return 0x29;
    default: return vk >= 0x70 && vk <= 0x79 ? (uint8_t)(0x3b + vk - 0x70) : 0;
    }
}

static uint32_t game_hwnd(NSWindow *nw) { return [nw isKindOfClass:[WinWindow class]] ? ((WinWindow *)nw).hwnd : 0; }

static void key_msg(uint32_t h, uint8_t vk, bool down, bool repeat) {
    bool alt = key_state[0x12] & 0x80;
    uint32_t lp = 1u | (uint32_t)scan_of(vk) << 16 | (alt ? 1u << 29 : 0) | (repeat ? 1u << 30 : 0) | (down ? 0 : 3u << 30);
    if (down) {
        if (!(key_state[vk] & 0x80)) key_state[vk] ^= 1;
        key_state[vk] |= 0x80;
    } else
        key_state[vk] &= 0x7f;
    bool sys = alt && vk != 0x12 ? true : (vk == 0x12 || vk == 0x79);
    post(h, sys ? (down ? WM_SYSKEYDOWN : WM_SYSKEYUP) : (down ? WM_KEYDOWN : WM_KEYUP), vk, lp);
}

static uint32_t mouse_keys(void) {
    uint32_t k = 0;
    NSUInteger b = [NSEvent pressedMouseButtons];
    if (b & 1) k |= 1;
    if (b & 2) k |= 2;
    if (b & 4) k |= 0x10;
    if (key_state[0x10] & 0x80) k |= 4;
    if (key_state[0x11] & 0x80) k |= 8;
    return k;
}

// --- DirectInput mouse (dinput.c) ---------------------------------------------------------------------------------
// Movement since the last read and a queue of events (offsets as in DIMOUSESTATE: 0 x, 4 y,
// 8 wheel, 12.. buttons). The mouse is captured (cursor hidden, movement not bound to the
// screen) while a DirectInput mouse is acquired and Direct3D's cursor is hidden.
struct win_di_event {
    uint32_t ofs, data, time, seq;
};
static struct win_di_event di_q[512];
static int di_qn;
static uint32_t di_seq;
static int32_t di_dx, di_dy, di_dz;
static double di_fx, di_fy;
static uint8_t di_buttons[8];
static bool di_acquired, d3d_cursor_hidden = true, di_hid_cursor;
static uint32_t msg_time(void);

static void di_event(uint32_t ofs, int32_t data) {
    if (!di_acquired) return;
    if (di_qn == 512) memmove(di_q, di_q + 1, sizeof *di_q * (size_t)--di_qn);
    di_q[di_qn++] = (struct win_di_event){ofs, (uint32_t)data, msg_time(), di_seq++};
}
static void di_move(double dx, double dy) {
    di_fx += dx, di_fy += dy;
    int32_t ix = (int32_t)di_fx, iy = (int32_t)di_fy; // whole counts; the rest stays for the next event
    di_fx -= ix, di_fy -= iy;
    di_dx += ix, di_dy += iy;
    if (ix) di_event(0, ix);
    if (iy) di_event(4, iy);
}
static void di_button(int b, bool down) {
    if (b < 0 || b > 7) return;
    di_buttons[b] = down ? 0x80 : 0;
    di_event(12 + (uint32_t)b, down ? 0x80 : 0);
}
static void update_relative(void);
void win_di_mouse_acquire(bool on) {
    di_acquired = on;
    if (!on) di_qn = 0, di_dx = di_dy = di_dz = 0;
    update_relative();
}
void win_d3d_cursor(bool shown) {
    d3d_cursor_hidden = !shown;
    update_relative();
}
// Movement since the last call and the button states (0x80: down).
void win_di_mouse_state(int32_t *dx, int32_t *dy, int32_t *dz, uint8_t buttons[8]) {
    *dx = di_dx, *dy = di_dy, *dz = di_dz;
    di_dx = di_dy = di_dz = 0;
    memcpy(buttons, di_buttons, 8);
}
// Queued events, oldest first; returns how many were copied.
int win_di_mouse_events(struct win_di_event *out, int max, bool peek) {
    int n = di_qn < max ? di_qn : max;
    if (out) memcpy(out, di_q, sizeof *di_q * (size_t)n);
    if (!peek) {
        memmove(di_q, di_q + n, sizeof *di_q * (size_t)(di_qn - n));
        di_qn -= n;
    }
    return n;
}

static void update_relative(void) {
    struct wnd *w = wnd_get(active_hwnd);
    bool key = w && w->ns && w->ns.isKeyWindow;
    bool capture = di_acquired && d3d_cursor_hidden && key;
    bool want = (cursor_count < 0 && key) || capture;
    if (capture != di_hid_cursor) {
        di_hid_cursor = capture;
        if (capture) [NSCursor hide];
        else [NSCursor unhide];
    }
    if (want != relative_mouse) {
        relative_mouse = want;
        CGAssociateMouseAndMouseCursorPosition(!want);
    }
}

static void mouse_msg(NSEvent *e, uint32_t m, uint32_t wp_extra) {
    uint32_t h = capture_hwnd ? capture_hwnd : game_hwnd(e.window);
    if (!h) h = active_hwnd;
    struct wnd *w = wnd_get(h);
    if (!w) return;
    if (scripted_cursor) return; // testing: the script owns the cursor
    if (relative_mouse) {
        if (m == WM_MOUSEMOVE) cur_x += (int32_t)lround(e.deltaX), cur_y += (int32_t)lround(e.deltaY);
    } else {
        NSPoint p = [NSEvent mouseLocation];
        cur_x = (int32_t)p.x, cur_y = screen_h() - (int32_t)p.y;
        host_to_guest(&cur_x, &cur_y);
    }
    int32_t ox, oy;
    origin(w, &ox, &oy);
    int32_t cx = cur_x - ox, cy = cur_y - oy;
    post(h, m, mouse_keys() | wp_extra, (uint32_t)(cy & 0xffff) << 16 | (cx & 0xffff));
}

static void handle_event(NSEvent *e) {
    uint32_t h = game_hwnd(e.window);
    if (!h) h = focus_hwnd ? focus_hwnd : active_hwnd;
    switch (e.type) {
    case NSEventTypeKeyDown:
    case NSEventTypeKeyUp: {
        if (e.type == NSEventTypeKeyDown && (e.modifierFlags & NSEventModifierFlagCommand)) {
            if ([e.charactersIgnoringModifiers isEqualToString:@"q"]) post(active_hwnd, WM_CLOSE, 0, 0);
            if ([e.charactersIgnoringModifiers isEqualToString:@"f"]) [e.window toggleFullScreen:nil];
            return;
        }
        uint8_t vk = e.keyCode < 128 ? vk_of[e.keyCode] : 0;
        bool down = e.type == NSEventTypeKeyDown;
        if (vk) key_msg(h, vk, down, down && e.isARepeat);
        if (down) {
            NSString *chars = e.characters;
            for (NSUInteger i = 0; i < chars.length; i++) {
                unichar ch = [chars characterAtIndex:i];
                if (ch >= 0xf700 && ch <= 0xf8ff) continue; // function keys
                if (ch == 0x7f) ch = 8;                      // backspace
                if (ch == 3) ch = 13;                        // keypad enter
                post(h, (key_state[0x12] & 0x80) ? WM_SYSCHAR : WM_CHAR, ch, 1);
            }
        }
        return;
    }
    case NSEventTypeFlagsChanged: {
        NSEventModifierFlags f = e.modifierFlags;
        struct { uint8_t vk; NSEventModifierFlags flag; } mods[] = {{0x10, NSEventModifierFlagShift},
                                                                     {0x11, NSEventModifierFlagControl},
                                                                     {0x12, NSEventModifierFlagOption}};
        for (int i = 0; i < 3; i++) {
            bool down = (f & mods[i].flag) != 0;
            if (down != ((key_state[mods[i].vk] & 0x80) != 0)) key_msg(h, mods[i].vk, down, false);
        }
        bool caps = (f & NSEventModifierFlagCapsLock) != 0;
        if (caps != ((key_state[0x14] & 1) != 0)) {
            key_msg(h, 0x14, true, false);
            key_msg(h, 0x14, false, false);
        }
        return;
    }
    case NSEventTypeMouseMoved:
    case NSEventTypeLeftMouseDragged:
    case NSEventTypeRightMouseDragged:
    case NSEventTypeOtherMouseDragged:
        di_move(e.deltaX, e.deltaY);
        mouse_msg(e, WM_MOUSEMOVE, 0);
        break;
    case NSEventTypeLeftMouseDown: di_button(0, true), mouse_msg(e, WM_LBUTTONDOWN, 1); break;
    case NSEventTypeLeftMouseUp: di_button(0, false), mouse_msg(e, WM_LBUTTONUP, 0); break;
    case NSEventTypeRightMouseDown: di_button(1, true), mouse_msg(e, WM_RBUTTONDOWN, 2); break;
    case NSEventTypeRightMouseUp: di_button(1, false), mouse_msg(e, WM_RBUTTONUP, 0); break;
    case NSEventTypeOtherMouseDown: di_button((int)e.buttonNumber, true), mouse_msg(e, WM_MBUTTONDOWN, 0x10); break;
    case NSEventTypeOtherMouseUp: di_button((int)e.buttonNumber, false), mouse_msg(e, WM_MBUTTONUP, 0); break;
    case NSEventTypeScrollWheel: {
        double dy = e.hasPreciseScrollingDeltas ? e.scrollingDeltaY / 10.0 : e.scrollingDeltaY;
        int32_t delta = (int32_t)lround(dy * 120);
        if (!delta) break;
        di_dz += delta;
        di_event(8, delta);
        uint32_t target = active_hwnd ? active_hwnd : h;
        post(target, WM_MOUSEWHEEL, (uint32_t)(delta & 0xffff) << 16 | mouse_keys(),
             (uint32_t)(cur_y & 0xffff) << 16 | (cur_x & 0xffff));
        break;
    }
    default: break;
    }
}

// DXH_WIN_INPUT="<sec>:key:<vk>,<sec>:click:<x>:<y>,<sec>:text:<chars>,<sec>:move:<dx>:<dy>,
// <sec>:down:<vk>,<sec>:up:<vk>,<sec>:button:<n>:<0|1>,...": synthetic input to the active
// window, seconds after the first message pump (testing). move and button are DirectInput
// mouse input. A game that restarts itself (DXH_WIN_GEN counts the program starts, the first
// is 0) reads DXH_WIN_INPUT_<n> from its third program on.
static void scripted_input(void) {
    static const char *script;
    static bool init;
    static uint64_t t0;
    static size_t pos;
    if (!init) {
        init = true;
        int gen = getenv("DXH_WIN_GEN") ? atoi(getenv("DXH_WIN_GEN")) : 0;
        char name[32];
        snprintf(name, sizeof name, gen >= 2 ? "DXH_WIN_INPUT_%d" : "DXH_WIN_INPUT", gen);
        script = getenv(name);
        t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    }
    if (!script || !script[pos]) return;
    double now = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e9;
    char *end;
    double at = strtod(script + pos, &end);
    if (now < at || *end != ':') return;
    const char *act = end + 1;
    const char *next = strchr(act, ',');
    size_t len = next ? (size_t)(next - act) : strlen(act);
    char buf[256];
    snprintf(buf, sizeof buf, "%.*s", (int)(len < 255 ? len : 255), act);
    pos = next ? (size_t)(next + 1 - script) : strlen(script);
    uint32_t h = active_hwnd;
    if (!strncmp(buf, "key:", 4)) {
        uint8_t vk = (uint8_t)strtoul(buf + 4, NULL, 0);
        key_msg(h, vk, true, false);
        if (vk == 0x0d || vk == 0x1b || vk == 0x20 || (vk >= '0' && vk <= 'Z')) post(h, WM_CHAR, vk, 1);
        key_msg(h, vk, false, false);
    } else if (!strncmp(buf, "click:", 6)) {
        int x = 0, y = 0;
        sscanf(buf + 6, "%d:%d", &x, &y);
        struct wnd *w = wnd_get(h);
        if (w) {
            int32_t ox, oy;
            origin(w, &ox, &oy);
            cur_x = ox + x, cur_y = oy + y;
            scripted_cursor = true;
        }
        uint32_t lp = (uint32_t)(y & 0xffff) << 16 | (x & 0xffff);
        // games that move their own cursor by mouse deltas: far right/down,
        // then to the corner (clamps at 0,0), then by (x, y) to the target
        post(h, WM_MOUSEMOVE, 0, (uint32_t)(3000 << 16 | 3000));
        post(h, WM_MOUSEMOVE, 0, 0);
        post(h, WM_MOUSEMOVE, 0, lp);
        post(h, WM_LBUTTONDOWN, 1, lp);
        post(h, WM_LBUTTONUP, 0, lp);
    } else if (!strncmp(buf, "move:", 5)) {
        int dx = 0, dy = 0;
        sscanf(buf + 5, "%d:%d", &dx, &dy);
        di_move(dx, dy);
    } else if (!strncmp(buf, "button:", 7)) {
        int b = 0, down = 0;
        sscanf(buf + 7, "%d:%d", &b, &down);
        di_button(b, down);
    } else if (!strncmp(buf, "down:", 5)) {
        key_msg(h, (uint8_t)strtoul(buf + 5, NULL, 0), true, false);
    } else if (!strncmp(buf, "up:", 3)) {
        key_msg(h, (uint8_t)strtoul(buf + 3, NULL, 0), false, false);
    } else if (!strncmp(buf, "text:", 5)) {
        for (const char *c = buf + 5; *c; c++) post(h, WM_CHAR, (uint8_t)*c, 1);
    }
    LOGI("user32: scripted input %s at %.1f s", buf, now);
}

// SIGTERM / SIGINT: ask the game to close its main window (it then writes its
// logs and settings like on Windows); a second signal ends the process.
static volatile sig_atomic_t close_requested;
static void on_term(int sig) {
    if (close_requested) _exit(128 + sig);
    close_requested = 1;
}

// Convert pending Cocoa events (waiting up to `wait` seconds for the first).
static void pump(double wait) {
    if (!pthread_main_np()) { // other threads have no Cocoa events: wait for posted messages
        if (wait > 0) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            long ns = ts.tv_nsec + (long)(wait * 1e9);
            ts.tv_sec += ns / 1000000000, ts.tv_nsec = ns % 1000000000;
            pthread_mutex_lock(&qlock);
            pthread_cond_timedwait(&qcond, &qlock, &ts);
            pthread_mutex_unlock(&qlock);
        }
        return;
    }
    @autoreleasepool {
        NSDate *until = wait > 0 ? [NSDate dateWithTimeIntervalSinceNow:wait] : [NSDate distantPast];
        for (;;) {
            NSEvent *e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:until inMode:NSDefaultRunLoopMode
                                              dequeue:YES];
            if (!e) break;
            until = [NSDate distantPast];
            bool key = e.type == NSEventTypeKeyDown || e.type == NSEventTypeKeyUp;
            if (e.window == nil || game_hwnd(e.window) || key) handle_event(e);
            // keys go only to the game (no system beep); the rest also to Cocoa (window dragging, menus)
            if (!key || (e.modifierFlags & NSEventModifierFlagCommand)) [NSApp sendEvent:e];
        }
        scripted_input();
        if (close_requested == 1) {
            close_requested = 2;
            LOGI("user32: termination requested, closing window %#x", active_hwnd);
            post(active_hwnd, WM_CLOSE, 0, 0);
        }
        update_relative();
    }
}

// --- timers -----------------------------------------------------------------------------------------------------
struct timer {
    uint32_t hwnd, id, ms, proc;
    uint32_t due;
    bool used;
};
static struct timer timers[64];
WAPI(user32, SetTimer, 4) {
    uint32_t id = ARG(1);
    struct timer *t = NULL;
    for (int i = 0; i < 64 && !t; i++)
        if (timers[i].used && timers[i].hwnd == ARG(0) && timers[i].id == id) t = &timers[i];
    for (int i = 0; i < 64 && !t; i++)
        if (!timers[i].used) t = &timers[i];
    if (!t) RET(0);
    if (!ARG(0) && !id) id = 0x7000 + (uint32_t)(t - timers);
    *t = (struct timer){ARG(0), id, ARG(2) ? ARG(2) : 1, ARG(3), msg_time() + ARG(2), true};
    RET(id);
}
WAPI(user32, KillTimer, 2) {
    for (int i = 0; i < 64; i++)
        if (timers[i].used && timers[i].hwnd == ARG(0) && timers[i].id == ARG(1)) timers[i].used = false;
    RET(1);
}

// --- message retrieval -----------------------------------------------------------------------------------------
static bool msg_matches(const struct msg *m, uint32_t hwnd, uint32_t lo, uint32_t hi) {
    if (hwnd && hwnd != 0xffffffff && m->hwnd != hwnd) return false;
    if (hwnd == 0xffffffff && m->hwnd) return false;
    if (lo || hi) return m->message >= lo && m->message <= hi;
    return true;
}

static void write_msg(gaddr_t p, const struct msg *m) {
    gwrite32(p, m->hwnd);
    gwrite32(p + 4, m->message);
    gwrite32(p + 8, m->wparam);
    gwrite32(p + 12, m->lparam);
    gwrite32(p + 16, m->time);
    gwrite32(p + 20, (uint32_t)m->x);
    gwrite32(p + 24, (uint32_t)m->y);
}

// Find a message; remove it if asked. Returns false if none.
static bool peek(gaddr_t out, uint32_t hwnd, uint32_t lo, uint32_t hi, bool remove) {
    uint32_t tid = win_thread_id();
    bool main = tid == main_tid;
    pthread_mutex_lock(&qlock);
    for (uint32_t i = qhead; i != qtail; i++) {
        struct msg *m = &queue[i % QCAP];
        if (m->tid != tid || !msg_matches(m, hwnd, lo, hi)) continue;
        struct msg copy = *m;
        if (remove) {
            for (uint32_t j = i; j + 1 != qtail; j++) queue[j % QCAP] = queue[(j + 1) % QCAP];
            qtail--;
        }
        pthread_mutex_unlock(&qlock);
        write_msg(out, &copy);
        return true;
    }
    pthread_mutex_unlock(&qlock);
    if (!main) return false;
    if (quit_posted && (!(lo || hi) || (lo <= WM_QUIT && WM_QUIT <= hi))) {
        struct msg q = {0, WM_QUIT, quit_code, 0, msg_time(), cur_x, cur_y};
        if (remove) quit_posted = false;
        write_msg(out, &q);
        return true;
    }
    uint32_t now = msg_time();
    for (int i = 0; i < 64; i++) {
        struct timer *t = &timers[i];
        if (!t->used || (int32_t)(now - t->due) < 0) continue;
        struct msg tm = {t->hwnd, WM_TIMER, t->id, t->proc, now, cur_x, cur_y};
        if (!msg_matches(&tm, hwnd, lo, hi)) continue;
        if (remove) t->due = now + t->ms;
        write_msg(out, &tm);
        return true;
    }
    for (int i = 0; i < MAX_WND; i++) {
        struct wnd *w = wtab[i];
        if (!w || w->destroyed || !w->invalid || !w->visible) continue;
        struct msg pm = {w->hwnd, WM_PAINT, 0, 0, now, cur_x, cur_y};
        if (!msg_matches(&pm, hwnd, lo, hi)) continue;
        write_msg(out, &pm);
        return true;
    }
    return false;
}

WAPI(user32, PeekMessageA, 5) {
    pump(0);
    RET(peek(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4) & 1));
}
WAPI(user32, PeekMessageW, 5) {
    pump(0);
    RET(peek(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4) & 1));
}
static uint32_t get_message(struct guest_regs *r) {
    for (int waited = 0;; waited++) {
        pump(0);
        if (peek(ARG(0), ARG(1), ARG(2), ARG(3), true)) return gread32(ARG(0) + 4) != WM_QUIT;
        // A game that blocks here for seconds looks hung: say where it waits.
        if (waited == 300)
            LOGI("user32: GetMessage waits for 3 s (called from %#x, stack %#x %#x %#x %#x, active window %#x)",
                 gread32(r->esp), gread32(r->esp + 20), gread32(r->esp + 24), gread32(r->esp + 28), gread32(r->esp + 32),
                 active_hwnd);
        pump(0.01);
    }
}
WAPI(user32, GetMessageA, 4) { RET(get_message(r)); }
WAPI(user32, GetMessageW, 4) { RET(get_message(r)); }
WAPI(user32, WaitMessage, 0) {
    pump(0.01);
    RET(1);
}
WAPI(user32, TranslateMessage, 1) { RET(0); } // WM_CHAR is generated from Cocoa's text already
WAPI(user32, TranslateAcceleratorA, 3) { RET(0); }
WAPI(user32, TranslateAcceleratorW, 3) { RET(0); }
WAPI(user32, IsDialogMessageA, 2) { RET(0); }
WAPI(user32, IsDialogMessageW, 2) { RET(0); }

static uint32_t dispatch(gaddr_t m) {
    uint32_t h = gread32(m), msg = gread32(m + 4), wp = gread32(m + 8), lp = gread32(m + 12);
    if (msg == WM_TIMER && lp) {
        uint32_t a[4] = {h, msg, wp, msg_time()};
        return (uint32_t)cpu_call(lp, 4, a);
    }
    if (msg == WM_PAINT) {
        struct wnd *w = wnd_get(h);
        uint32_t rc = wsend(h, msg, wp, lp);
        if (w) w->invalid = false; // the game may not call BeginPaint
        return rc;
    }
    return wsend(h, msg, wp, lp);
}
WAPI(user32, DispatchMessageA, 1) { RET(dispatch(ARG(0))); }
WAPI(user32, DispatchMessageW, 1) { RET(dispatch(ARG(0))); }
WAPI(user32, GetMessageTime, 0) { RET(msg_time()); }
WAPI(user32, GetMessagePos, 0) { RET((uint32_t)(cur_y & 0xffff) << 16 | (cur_x & 0xffff)); }
WAPI(user32, GetQueueStatus, 1) {
    pump(0);
    pthread_mutex_lock(&qlock);
    uint32_t n = qtail - qhead;
    pthread_mutex_unlock(&qlock);
    RET(n ? 0x00ff00ffu : 0);
}
WAPI(user32, MsgWaitForMultipleObjects, 5) {
    pump(ARG(3) == 0xffffffff ? 0.01 : ARG(3) / 1000.0);
    RET(ARG(0)); // WAIT_OBJECT_0 + n: input available
}

// --- painting ----------------------------------------------------------------------------------------------------
WAPI(user32, InvalidateRect, 3) {
    struct wnd *w = wnd_get(ARG(0));
    if (w) w->invalid = true;
    RET(1);
}
WAPI(user32, ValidateRect, 2) {
    struct wnd *w = wnd_get(ARG(0));
    if (w) w->invalid = false;
    RET(1);
}
WAPI(user32, UpdateWindow, 1) {
    struct wnd *w = wnd_get(ARG(0));
    if (w && w->invalid && w->visible) {
        w->invalid = false;
        wsend(w->hwnd, WM_PAINT, 0, 0);
    }
    RET(1);
}
WAPI(user32, GetUpdateRect, 3) {
    struct wnd *w = wnd_get(ARG(0));
    if (ARG(1)) put_rect(ARG(1), 0, 0, w ? w->w : 0, w ? w->h : 0);
    RET(w && w->invalid);
}
extern uint32_t win_window_dc(uint32_t hwnd);
// BeginPaint(hwnd, PAINTSTRUCT*): hdc, fErase, rcPaint, ...
WAPI(user32, BeginPaint, 2) {
    struct wnd *w = wnd_get(ARG(0));
    gaddr_t ps = ARG(1);
    memset(g2h(ps), 0, 64);
    uint32_t dc = win_window_dc(ARG(0));
    gwrite32(ps, dc);
    if (w) {
        put_rect(ps + 8, 0, 0, w->w, w->h);
        w->invalid = false;
    }
    RET(dc);
}
WAPI(user32, EndPaint, 2) { RET(1); }
WAPI(user32, GetDC, 1) { RET(win_window_dc(ARG(0))); }
WAPI(user32, GetWindowDC, 1) { RET(win_window_dc(ARG(0))); }
WAPI(user32, GetDCEx, 3) { RET(win_window_dc(ARG(0))); }
WAPI(user32, ReleaseDC, 2) { RET(1); }
WAPI(user32, FillRect, 3) { RET(1); }
WAPI(user32, FrameRect, 3) { RET(1); }
WAPI(user32, DrawEdge, 4) { RET(1); }
WAPI(user32, DrawIcon, 4) { RET(1); }
WAPI(user32, DrawTextA, 5) { RET(16); }
WAPI(user32, DrawTextW, 5) { RET(16); }
WAPI(user32, DrawTextExA, 6) { RET(16); }
WAPI(user32, DrawTextExW, 6) { RET(16); }

// --- focus, capture, cursor -----------------------------------------------------------------------------------------
WAPI(user32, SetFocus, 1) {
    uint32_t old = focus_hwnd;
    focus_hwnd = ARG(0);
    RET(old);
}
WAPI(user32, GetFocus, 0) { RET(focus_hwnd); }
WAPI(user32, SetActiveWindow, 1) {
    uint32_t old = active_hwnd;
    struct wnd *w = wnd_get(ARG(0));
    if (w && w->ns) [w->ns makeKeyAndOrderFront:nil];
    active_hwnd = ARG(0);
    RET(old);
}
WAPI(user32, GetActiveWindow, 0) { RET(active_hwnd); }
WAPI(user32, SetForegroundWindow, 1) {
    struct wnd *w = wnd_get(ARG(0));
    if (w && w->ns) {
        [NSApp activateIgnoringOtherApps:YES];
        [w->ns makeKeyAndOrderFront:nil];
    }
    RET(1);
}
WAPI(user32, GetForegroundWindow, 0) { RET(active_hwnd); }
WAPI(user32, BringWindowToTop, 1) { RET(1); }
WAPI(user32, GetWindowThreadProcessId, 2) {
    if (ARG(1)) gwrite32(ARG(1), (uint32_t)getpid());
    RET(win_thread_id());
}
WAPI(user32, SetCapture, 1) {
    uint32_t old = capture_hwnd;
    capture_hwnd = ARG(0);
    RET(old);
}
WAPI(user32, ReleaseCapture, 0) {
    capture_hwnd = 0;
    RET(1);
}
WAPI(user32, GetCapture, 0) { RET(capture_hwnd); }

WAPI(user32, ShowCursor, 1) {
    int before = cursor_count;
    cursor_count += ARG(0) ? 1 : -1;
    if (before >= 0 && cursor_count < 0) [NSCursor hide];
    if (before < 0 && cursor_count >= 0) [NSCursor unhide];
    update_relative();
    RET((uint32_t)cursor_count);
}
WAPI(user32, SetCursorPos, 2) {
    cur_x = ARGI(0), cur_y = ARGI(1);
    if (!relative_mouse) {
        int32_t hx = cur_x, hy = cur_y;
        guest_to_host(&hx, &hy);
        CGWarpMouseCursorPosition(CGPointMake(hx, hy));
    }
    RET(1);
}
WAPI(user32, GetCursorPos, 1) {
    if (!relative_mouse && !scripted_cursor) {
        NSPoint p = [NSEvent mouseLocation];
        cur_x = (int32_t)p.x, cur_y = screen_h() - (int32_t)p.y;
        host_to_guest(&cur_x, &cur_y);
    }
    gwrite32(ARG(0), (uint32_t)cur_x);
    gwrite32(ARG(0) + 4, (uint32_t)cur_y);
    RET(1);
}
WAPI(user32, ClipCursor, 1) { RET(1); }
WAPI(user32, SetCursor, 1) {
    static uint32_t cur;
    uint32_t old = cur;
    cur = ARG(0);
    RET(old);
}
WAPI(user32, LoadCursorA, 2) { RET(0x30000 + (ARG(1) & 0xffff)); }
WAPI(user32, LoadCursorW, 2) { RET(0x30000 + (ARG(1) & 0xffff)); }
WAPI(user32, LoadIconA, 2) { RET(0x31000 + (ARG(1) & 0xfff)); }
WAPI(user32, LoadIconW, 2) { RET(0x31000 + (ARG(1) & 0xfff)); }
WAPI(user32, GetIconInfo, 2) {
    memset(g2h(ARG(1)), 0, 20);
    gwrite32(ARG(1), 1);
    RET(1);
}

WAPI(user32, GetKeyState, 1) {
    uint8_t s = key_state[ARG(0) & 0xff];
    RET((s & 0x80 ? 0xff80u : 0) | (s & 1));
}
WAPI(user32, GetAsyncKeyState, 1) {
    uint32_t vk = ARG(0) & 0xff;
    uint8_t s = key_state[vk];
    if (vk >= 1 && vk <= 6) { // mouse buttons
        NSUInteger b = [NSEvent pressedMouseButtons];
        bool down = vk == 1 ? (b & 1) : vk == 2 ? (b & 2) : vk == 4 ? (b & 4) : false;
        RET(down ? 0x8000 : 0);
    }
    RET(s & 0x80 ? 0x8000 : 0);
}
WAPI(user32, GetKeyboardState, 1) {
    memcpy(g2h(ARG(0)), key_state, 256);
    RET(1);
}
WAPI(user32, MapVirtualKeyA, 2) { RET(ARG(1) == 0 ? scan_of((uint8_t)ARG(0)) : 0); }
WAPI(user32, MapVirtualKeyW, 2) { RET(ARG(1) == 0 ? scan_of((uint8_t)ARG(0)) : 0); }

// --- metrics, display modes ---------------------------------------------------------------------------------------------
WAPI(user32, GetSystemMetrics, 1) {
    switch (ARG(0)) {
    case 0: case 16: case 78: RET(screen_w()); // SM_CXSCREEN, SM_CXFULLSCREEN, SM_CXVIRTUALSCREEN
    case 1: case 17: case 79: RET(screen_h());
    case 43: RET(3); // SM_CMOUSEBUTTONS
    case 19: RET(1); // SM_MOUSEPRESENT
    case 75: RET(1); // SM_MOUSEWHEELPRESENT
    case 80: RET(1); // SM_CMONITORS
    default: RET(0);
    }
}

// SystemParametersInfo(action, param, pv, flags)
static uint32_t spi(uint32_t action, gaddr_t pv) {
    switch (action) {
    case 0x30: // SPI_GETWORKAREA
        if (pv) put_rect(pv, 0, 0, screen_w(), screen_h());
        return 1;
    case 3: // SPI_GETMOUSE
        if (pv) memset(g2h(pv), 0, 12);
        return 1;
    case 0x10: // SPI_GETSCREENSAVEACTIVE
    case 0x68: // SPI_GETMOUSEHOVERWIDTH
        if (pv) gwrite32(pv, 0);
        return 1;
    default: return 1;
    }
}
WAPI(user32, SystemParametersInfoA, 4) { RET(spi(ARG(0), ARG(2))); }
WAPI(user32, SystemParametersInfoW, 4) { RET(spi(ARG(0), ARG(2))); }

static const int modes[][2] = {{640, 480},   {800, 600},   {1024, 768},  {1152, 864},  {1280, 720},  {1280, 800},
                               {1280, 960},  {1280, 1024}, {1366, 768},  {1440, 900},  {1600, 900},  {1600, 1200},
                               {1680, 1050}, {1920, 1080}, {1920, 1200}, {2560, 1440}};
#define NMODES (int)(sizeof modes / sizeof *modes)
// EnumDisplaySettings(device, mode, DEVMODE*)
static uint32_t enum_settings(int32_t n, gaddr_t dm, bool wide) {
    int w, h;
    if (n < 0) w = screen_w(), h = screen_h(); // ENUM_CURRENT_SETTINGS / ENUM_REGISTRY_SETTINGS
    else if (n < NMODES) w = modes[n][0], h = modes[n][1];
    else return 0;
    uint32_t base = wide ? 32 : 0; // the W structure's device name is 32 bytes longer (form name: 64)
    gwrite16(dm + 36 + base, (uint16_t)(wide ? 220 : 156)); // dmSize
    gwrite32(dm + 40 + base, 0x5c0000);                      // dmFields: bits, width, height, frequency
    uint32_t o = wide ? 168 : 104;                           // dmBitsPerPel
    gwrite32(dm + o, 32);
    gwrite32(dm + o + 4, (uint32_t)w);
    gwrite32(dm + o + 8, (uint32_t)h);
    gwrite32(dm + o + 12, 0);
    gwrite32(dm + o + 16, 60);
    return 1;
}
WAPI(user32, EnumDisplaySettingsA, 3) { RET(enum_settings(ARGI(1), ARG(2), false)); }
WAPI(user32, EnumDisplaySettingsW, 3) { RET(enum_settings(ARGI(1), ARG(2), true)); }
WAPI(user32, ChangeDisplaySettingsA, 2) { RET(0); } // DISP_CHANGE_SUCCESSFUL: the window gets the size instead
WAPI(user32, ChangeDisplaySettingsW, 2) { RET(0); }

// --- message boxes, dialogs, menus -------------------------------------------------------------------------------------
static uint32_t message_box(char *text, char *caption, uint32_t type) {
    LOGE("user32: MessageBox \"%s\": %s", caption ? caption : "", text ? text : "");
    uint32_t rc = 1; // IDOK
    if (!getenv("DXH_WIN_NO_ALERTS")) {
        NSAlert *a = [[NSAlert alloc] init];
        a.messageText = [NSString stringWithUTF8String:caption ? caption : ""];
        a.informativeText = [NSString stringWithUTF8String:text ? text : ""];
        uint32_t kind = type & 0xf;
        if (kind == 4 || kind == 3) { // MB_YESNO(CANCEL)
            [a addButtonWithTitle:@"Yes"];
            [a addButtonWithTitle:@"No"];
            if (kind == 3) [a addButtonWithTitle:@"Cancel"];
            NSModalResponse res = [a runModal];
            rc = res == NSAlertFirstButtonReturn ? 6 : res == NSAlertSecondButtonReturn ? 7 : 2;
        } else if (kind == 1) { // MB_OKCANCEL
            [a addButtonWithTitle:@"OK"];
            [a addButtonWithTitle:@"Cancel"];
            rc = [a runModal] == NSAlertFirstButtonReturn ? 1 : 2;
        } else
            [a runModal];
        [a release];
    } else if ((type & 0xf) == 4 || (type & 0xf) == 3)
        rc = 6; // IDYES
    free(text);
    free(caption);
    return rc;
}
WAPI(user32, MessageBoxA, 4) { RET(message_box(win_astr(ARG(1)), win_astr(ARG(2)), ARG(3))); }
WAPI(user32, MessageBoxW, 4) { RET(message_box(win_wstr(ARG(1)), win_wstr(ARG(2)), ARG(3))); }

WAPI(user32, DialogBoxParamA, 5) {
    LOGE("user32: DialogBoxParamA(%#x) not supported", ARG(1));
    RET(0xffffffff);
}
WAPI(user32, DialogBoxParamW, 5) {
    LOGE("user32: DialogBoxParamW(%#x) not supported", ARG(1));
    RET(0xffffffff);
}
WAPI(user32, CreateDialogParamA, 5) {
    LOGE("user32: CreateDialogParamA(%#x) not supported", ARG(1));
    RET(0);
}
WAPI(user32, CreateDialogParamW, 5) {
    LOGE("user32: CreateDialogParamW(%#x) not supported", ARG(1));
    RET(0);
}
WAPI(user32, EndDialog, 2) { RET(1); }
WAPI(user32, GetDlgItem, 2) {
    for (int i = 0; i < MAX_WND; i++)
        if (wtab[i] && !wtab[i]->destroyed && wtab[i]->parent == ARG(0) && wtab[i]->id == ARG(1)) RET(wtab[i]->hwnd);
    RET(0);
}

// EnumChildWindows(parent, proc, lparam)
WAPI(user32, EnumChildWindows, 3) {
    for (int i = 0; i < MAX_WND; i++)
        if (wtab[i] && !wtab[i]->destroyed && wtab[i]->parent == ARG(0)) {
            uint32_t a[2] = {wtab[i]->hwnd, ARG(2)};
            if (!cpu_call(ARG(1), 2, a)) break;
        }
    RET(1);
}
WAPI(user32, FindWindowA, 2) { RET(0); }
WAPI(user32, FindWindowW, 2) { RET(0); }
WAPI(user32, FindWindowExA, 4) { RET(0); }
WAPI(user32, FindWindowExW, 4) { RET(0); }
WAPI(user32, GetParent, 1) {
    struct wnd *w = wnd_get(ARG(0));
    RET(w ? (w->style & WS_CHILD ? w->parent : w->owner) : 0);
}
WAPI(user32, SetParent, 2) {
    struct wnd *w = wnd_get(ARG(0));
    if (!w) RET(0);
    uint32_t old = w->parent;
    w->parent = ARG(1);
    RET(old);
}
WAPI(user32, GetWindow, 2) { RET(0); }
WAPI(user32, IsChild, 2) {
    struct wnd *w = wnd_get(ARG(1));
    while (w && (w->style & WS_CHILD)) {
        if (w->parent == ARG(0)) RET(1);
        w = wnd_get(w->parent);
    }
    RET(0);
}

static uint32_t next_menu = 0x50000;
WAPI(user32, LoadMenuA, 2) { RET(next_menu += 4); }
WAPI(user32, LoadMenuW, 2) { RET(next_menu += 4); }
WAPI(user32, CreateMenu, 0) { RET(next_menu += 4); }
WAPI(user32, CreatePopupMenu, 0) { RET(next_menu += 4); }
WAPI(user32, DestroyMenu, 1) { RET(1); }
WAPI(user32, GetMenu, 1) {
    struct wnd *w = wnd_get(ARG(0));
    RET(w ? w->menu : 0);
}
WAPI(user32, SetMenu, 2) {
    struct wnd *w = wnd_get(ARG(0));
    if (w) w->menu = ARG(1);
    RET(1);
}
WAPI(user32, GetSubMenu, 2) { RET(0); }
WAPI(user32, GetMenuItemCount, 1) { RET(0); }
WAPI(user32, GetMenuItemInfoA, 4) { RET(0); }
WAPI(user32, GetMenuItemInfoW, 4) { RET(0); }
WAPI(user32, SetMenuItemInfoA, 4) { RET(1); }
WAPI(user32, SetMenuItemInfoW, 4) { RET(1); }
WAPI(user32, GetMenuState, 3) { RET(0); }
WAPI(user32, CheckMenuItem, 3) { RET(0); }
WAPI(user32, EnableMenuItem, 3) { RET(0); }
WAPI(user32, AppendMenuA, 4) { RET(1); }
WAPI(user32, AppendMenuW, 4) { RET(1); }
WAPI(user32, InsertMenuA, 5) { RET(1); }
WAPI(user32, InsertMenuW, 5) { RET(1); }
WAPI(user32, DeleteMenu, 3) { RET(1); }
WAPI(user32, DrawMenuBar, 1) { RET(1); }
WAPI(user32, TrackPopupMenu, 7) { RET(0); }

// clipboard (text only, the game's own clipboard)
WAPI(user32, OpenClipboard, 1) { RET(1); }
WAPI(user32, CloseClipboard, 0) { RET(1); }
WAPI(user32, EmptyClipboard, 0) { RET(1); }
WAPI(user32, SetClipboardData, 2) { RET(ARG(1)); }
WAPI(user32, GetClipboardData, 1) { RET(0); }
WAPI(user32, IsClipboardFormatAvailable, 1) { RET(0); }

WAPI(user32, RegisterWindowMessageA, 1) {
    static uint32_t next = 0xc200;
    RET(next++);
}
WAPI(user32, RegisterWindowMessageW, 1) {
    static uint32_t next = 0xc300;
    RET(next++);
}
WAPI(user32, RegisterHotKey, 4) { RET(1); }
WAPI(user32, UnregisterHotKey, 2) { RET(1); }
WAPI(user32, MessageBeep, 1) { RET(1); }
WAPI(user32, GetSysColor, 1) { RET(0xc0c0c0); }
WAPI(user32, GetSysColorBrush, 1) { RET(0x60000 + ARG(0)); }
WAPI(user32, CharUpperW, 1) {
    if (ARG(0) < 0x10000) RET(towupper(ARG(0)));
    for (gaddr_t p = ARG(0); gread16(p); p += 2) gwrite16(p, (uint16_t)towupper(gread16(p)));
    RET(ARG(0));
}
WAPI(user32, CharLowerW, 1) {
    if (ARG(0) < 0x10000) RET(towlower(ARG(0)));
    for (gaddr_t p = ARG(0); gread16(p); p += 2) gwrite16(p, (uint16_t)towlower(gread16(p)));
    RET(ARG(0));
}

// wsprintf (cdecl): %s %d %i %u %x %X %c %%, widths and '-', 'l'/'h' ignored; W: %s wide, %S narrow
static uint32_t wsprintf_impl(struct guest_regs *r, bool wide) {
    gaddr_t out = ARG(0), fmt = ARG(1);
    int arg = 2;
    char buf[4096];
    size_t n = 0;
    char *f = wide ? win_wstr(fmt) : win_astr(fmt);
    for (const char *p = f; *p && n < sizeof buf - 64; p++) {
        if (*p != '%') {
            buf[n++] = *p;
            continue;
        }
        char spec[16] = "%";
        int k = 1;
        p++;
        while (*p && strchr("-+ #0123456789.", *p) && k < 12) spec[k++] = *p++;
        bool narrow = false, widearg = wide;
        while (*p == 'l' || *p == 'h') {
            if (*p == 'h') narrow = true;
            if (*p == 'l') widearg = true;
            p++;
        }
        char c = *p;
        if (!c) break;
        if (c == 's' || c == 'S') {
            bool w = c == 'S' ? !wide : (narrow ? false : widearg);
            gaddr_t s = ARG(arg++);
            char *str = s ? (w ? win_wstr(s) : win_astr(s)) : strdup("(null)");
            spec[k++] = 's';
            spec[k] = 0;
            n += (size_t)snprintf(buf + n, sizeof buf - n, spec, str);
            free(str);
        } else if (c == 'c' || c == 'C') {
            buf[n++] = (char)ARG(arg++);
        } else if (strchr("diuxX", c)) {
            spec[k++] = c;
            spec[k] = 0;
            n += (size_t)snprintf(buf + n, sizeof buf - n, spec, ARG(arg++));
        } else
            buf[n++] = c;
        if (n >= sizeof buf) n = sizeof buf - 1;
    }
    buf[n] = 0;
    free(f);
    return wide ? win_put_wstr(out, 1024, buf) : win_put_astr(out, 1024, buf);
}
WAPI_C(user32, wsprintfA) { RET(wsprintf_impl(r, false)); }
WAPI_C(user32, wsprintfW) { RET(wsprintf_impl(r, true)); }

// --- init ------------------------------------------------------------------------------------------------------------
void win_user_init(void) {
    // Tests: a game that starts itself again (a new process) is found through this file.
    const char *pidfile = getenv("DXH_PIDFILE");
    if (pidfile && *pidfile) {
        FILE *f = fopen(pidfile, "w");
        if (f) fprintf(f, "%d\n", (int)getpid()), fclose(f);
    }
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    NSMenu *bar = [[NSMenu alloc] init];
    NSMenuItem *app = [[NSMenuItem alloc] init];
    [bar addItem:app];
    NSMenu *am = [[NSMenu alloc] init];
    [am addItemWithTitle:@"Quit" action:@selector(terminate:) keyEquivalent:@"q"];
    app.submenu = am;
    NSApp.mainMenu = bar;
    [NSApp finishLaunching];
    def_window_proc_addr = hostsym_lookup("user32.dll!DefWindowProcW");
    const char *builtin[] = {"edit", "button", "static", "listbox", "combobox", "scrollbar", "richedit", "richedit20a",
                             "richedit20w", "msctls_progress32", "msctls_trackbar32", "msctls_updown32", "systreeview32",
                             "syslistview32", "systabcontrol32", "tooltips_class32", "mdiclient",
                             "#32770"};
    for (size_t i = 0; i < sizeof builtin / sizeof *builtin; i++) register_builtin(builtin[i]);
    NSPoint p = [NSEvent mouseLocation];
    cur_x = (int32_t)p.x, cur_y = screen_h() - (int32_t)p.y;
    main_tid = win_thread_id();
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
}
