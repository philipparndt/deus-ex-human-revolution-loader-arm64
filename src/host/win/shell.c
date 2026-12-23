// Small Win32 functions Invisible War imports: shell folders, profile strings,
// temporary files, monitor information.
#include "com.h"

#include "../gmem.h"

#include <CoreGraphics/CoreGraphics.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static const char *special_folder(uint32_t csidl) {
    switch (csidl & 0xff) {
    case 0x05: return "C:\\Documents and Settings\\Player\\My Documents"; // CSIDL_PERSONAL
    case 0x1a: return "C:\\Documents and Settings\\Player\\Application Data";
    case 0x1c: return "C:\\Documents and Settings\\Player\\Local Settings\\Application Data";
    case 0x23: return "C:\\Documents and Settings\\All Users\\Application Data";
    case 0x00: case 0x10: return "C:\\Documents and Settings\\Player\\Desktop";
    default: return "C:\\Documents and Settings\\Player";
    }
}
static void make_folder(const char *win) {
    char *host = win_host_path(win);
    if (!host) return;
    for (char *q = host + 1; *q; q++)
        if (*q == '/') *q = 0, mkdir(host, 0755), *q = '/';
    mkdir(host, 0755);
    free(host);
}
// SHGetSpecialFolderPathA(hwnd, path, csidl, create)
WAPI(shell32, SHGetSpecialFolderPathA, 4) {
    const char *p = special_folder(ARG(2));
    make_folder(p);
    win_put_astr(ARG(1), 260, p);
    RET(1);
}
// SHGetFolderPathA(hwnd, csidl, token, flags, path)
WAPI(shell32, SHGetFolderPathA, 5) {
    const char *p = special_folder(ARG(1));
    make_folder(p);
    win_put_astr(ARG(4), 260, p);
    RET(0);
}
// Item id lists are the path as a string here.
// SHGetSpecialFolderLocation(hwnd, csidl, pidl*)
WAPI(shell32, SHGetSpecialFolderLocation, 3) {
    const char *p = special_folder(ARG(1));
    make_folder(p);
    gwrite32(ARG(2), gheap_strdup(p));
    RET(0);
}
// SHGetPathFromIDListA(pidl, path)
WAPI(shell32, SHGetPathFromIDListA, 2) {
    if (!ARG(0)) RET(0);
    win_put_astr(ARG(1), 260, (const char *)g2h(ARG(0)));
    RET(1);
}

// IMalloc on the guest heap
static void malloc_alloc(struct guest_regs *r) { RET(gheap_alloc(ARG(1))); }
static void malloc_realloc(struct guest_regs *r) { RET(gheap_realloc(ARG(1), ARG(2))); }
static void malloc_free(struct guest_regs *r) {
    if (ARG(1)) gheap_free(ARG(1));
    RET(0);
}
static void malloc_get_size(struct guest_regs *r) { RET(ARG(1) ? gheap_size(ARG(1)) : 0); }
static const struct com_method malloc_methods[] = {
    COM_UNKNOWN,
    {"Alloc", 2, malloc_alloc, 0},
    {"Realloc", 3, malloc_realloc, 0},
    {"Free", 2, malloc_free, 0},
    {"GetSize", 2, malloc_get_size, 0},
    {"DidAlloc", 2, NULL, 1},
    {"HeapMinimize", 1, NULL, 0},
};
static COM_IFACE(IMalloc, malloc_methods);
// SHGetMalloc(IMalloc**)
WAPI(shell32, SHGetMalloc, 1) {
    static gaddr_t obj;
    if (!obj) obj = com_new(&IMalloc, NULL);
    gwrite32(obj + 4, gread32(obj + 4) + 1);
    gwrite32(ARG(0), obj);
    RET(0);
}

// GetProfileStringA(app, key, default, buffer, size): win.ini has nothing
WAPI(kernel32, GetProfileStringA, 5) {
    if (!ARG(3) || !ARG(4)) RET(0);
    RET(win_put_astr(ARG(3), ARG(4), ARG(2) ? (const char *)g2h(ARG(2)) : ""));
}
// GetTempFileNameA(path, prefix, unique, out)
WAPI(kernel32, GetTempFileNameA, 4) {
    static uint32_t next;
    if (!next) next = (uint32_t)getpid() & 0xffff;
    uint32_t u = ARG(2);
    char name[300];
    make_folder(g2h(ARG(0))); // the temporary folder itself may not be there yet
    for (int tries = 0; tries < 0x10000; tries++) {
        uint32_t id = u ? u : (++next & 0xffff ? next & 0xffff : ++next & 0xffff);
        snprintf(name, sizeof name, "%s%s%.3s%04x.tmp", (const char *)g2h(ARG(0)),
                 strlen(g2h(ARG(0))) && ((const char *)g2h(ARG(0)))[strlen(g2h(ARG(0))) - 1] != '\\' ? "\\" : "",
                 ARG(1) ? (const char *)g2h(ARG(1)) : "", id);
        if (u) break;
        char *host = win_host_path(name);
        int fd = host ? open(host, O_CREAT | O_EXCL | O_WRONLY, 0644) : -1;
        free(host);
        if (fd >= 0) {
            close(fd);
            u = id;
            break;
        }
    }
    win_put_astr(ARG(3), 260, name);
    RET(u);
}
WAPI(kernel32, GetDiskFreeSpaceExA, 4) {
    for (int i = 1; i < 4; i++)
        if (ARG(i)) gwrite32(ARG(i), 0), gwrite32(ARG(i) + 4, 16); // 64 GB
    RET(1);
}
WAPI(kernel32, GlobalDeleteAtom, 1) { RET(0); }
WAPI(kernel32, LocalHandle, 1) { RET(ARG(0)); }

// ChangeDisplaySettingsExA(device, DEVMODE*, hwnd, flags, param): the window gets the size instead
WAPI(user32, ChangeDisplaySettingsExA, 5) { RET(0); }
WAPI(user32, GetDoubleClickTime, 0) { RET(500); }
// GetMonitorInfoA(monitor, MONITORINFO*): cbSize, rcMonitor, rcWork, dwFlags
WAPI(user32, GetMonitorInfoA, 2) {
    CGDirectDisplayID d = CGMainDisplayID();
    uint32_t w = (uint32_t)CGDisplayPixelsWide(d), h = (uint32_t)CGDisplayPixelsHigh(d);
    if (!w || !h) w = 1920, h = 1080;
    gaddr_t p = ARG(1);
    for (int i = 0; i < 2; i++) {
        gwrite32(p + 4 + 16 * i, 0), gwrite32(p + 8 + 16 * i, 0);
        gwrite32(p + 12 + 16 * i, w), gwrite32(p + 16 + 16 * i, h);
    }
    gwrite32(p + 36, 1); // MONITORINFOF_PRIMARY
    RET(1);
}
WAPI(user32, DrawFocusRect, 2) { RET(1); }
WAPI(user32, GetScrollPos, 2) { RET(0); }
WAPI(user32, SetScrollPos, 4) { RET(0); }
WAPI(user32, GetScrollRange, 4) {
    if (ARG(2)) gwrite32(ARG(2), 0);
    if (ARG(3)) gwrite32(ARG(3), 0);
    RET(1);
}
WAPI(user32, SetKeyboardState, 1) { RET(1); }
// timeGetSystemTime(MMTIME*, size): wType TIME_MS, milliseconds
WAPI(winmm, timeGetSystemTime, 2) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    gwrite32(ARG(0), 1);
    gwrite32(ARG(0) + 4, (uint32_t)(tv.tv_sec * 1000 + tv.tv_usec / 1000));
    RET(0);
}
