// Time, environment, registry (advapi32) and other small kernel32 functions.
#include <spawn.h>
#include "win.h"

#include <limits.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

// --- time -----------------------------------------------------------------------------------------------------
static uint64_t mono_ns(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return mach_absolute_time() * tb.numer / tb.denom;
}
// Tick counts start at a few minutes of "uptime" (some code dislikes 0).
static uint64_t ms_since_boot(void) { return mono_ns() / 1000000 + 300000; }

uint32_t win_tick_count(void) { return (uint32_t)ms_since_boot(); }
WAPI(kernel32, GetTickCount, 0) { RET((uint32_t)ms_since_boot()); }
WAPI(winmm, timeGetTime, 0) { RET((uint32_t)ms_since_boot()); }
WAPI(winmm, timeBeginPeriod, 1) { RET(0); }
WAPI(winmm, timeEndPeriod, 1) { RET(0); }
WAPI(winmm, timeGetDevCaps, 2) {
    gwrite32(ARG(0), 1);
    gwrite32(ARG(0) + 4, 1000000);
    RET(0);
}

// 10 MHz like current Windows
WAPI(kernel32, QueryPerformanceFrequency, 1) {
    gwrite32(ARG(0), 10000000);
    gwrite32(ARG(0) + 4, 0);
    RET(1);
}
WAPI(kernel32, QueryPerformanceCounter, 1) {
    uint64_t v = mono_ns() / 100;
    gwrite32(ARG(0), (uint32_t)v);
    gwrite32(ARG(0) + 4, (uint32_t)(v >> 32));
    RET(1);
}

static uint64_t now_filetime(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return ((uint64_t)tv.tv_sec + 11644473600ull) * 10000000ull + (uint64_t)tv.tv_usec * 10;
}
static uint64_t read_ft(gaddr_t p) { return (uint64_t)gread32(p + 4) << 32 | gread32(p); }
static void write_ft(gaddr_t p, uint64_t v) {
    gwrite32(p, (uint32_t)v);
    gwrite32(p + 4, (uint32_t)(v >> 32));
}

// SYSTEMTIME: wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds
static void ft_to_systemtime(uint64_t ft, gaddr_t st) {
    time_t s = (time_t)(ft / 10000000ull - 11644473600ull);
    struct tm tm;
    gmtime_r(&s, &tm);
    gwrite16(st, (uint16_t)(tm.tm_year + 1900));
    gwrite16(st + 2, (uint16_t)(tm.tm_mon + 1));
    gwrite16(st + 4, (uint16_t)tm.tm_wday);
    gwrite16(st + 6, (uint16_t)tm.tm_mday);
    gwrite16(st + 8, (uint16_t)tm.tm_hour);
    gwrite16(st + 10, (uint16_t)tm.tm_min);
    gwrite16(st + 12, (uint16_t)tm.tm_sec);
    gwrite16(st + 14, (uint16_t)((ft / 10000) % 1000));
}
static uint64_t systemtime_to_ft(gaddr_t st) {
    struct tm tm = {0};
    tm.tm_year = gread16(st) - 1900;
    tm.tm_mon = gread16(st + 2) - 1;
    tm.tm_mday = gread16(st + 6);
    tm.tm_hour = gread16(st + 8);
    tm.tm_min = gread16(st + 10);
    tm.tm_sec = gread16(st + 12);
    time_t s = timegm(&tm);
    return ((uint64_t)s + 11644473600ull) * 10000000ull + (uint64_t)gread16(st + 14) * 10000;
}
static int64_t utc_offset_100ns(void) {
    time_t t = time(NULL);
    struct tm lt;
    localtime_r(&t, &lt);
    return (int64_t)lt.tm_gmtoff * 10000000;
}

WAPI(kernel32, GetSystemTimeAsFileTime, 1) { write_ft(ARG(0), now_filetime()); }
WAPI(kernel32, GetSystemTime, 1) { ft_to_systemtime(now_filetime(), ARG(0)); }
WAPI(kernel32, GetLocalTime, 1) { ft_to_systemtime(now_filetime() + (uint64_t)utc_offset_100ns(), ARG(0)); }
WAPI(kernel32, SetLocalTime, 1) { RET(0); }
WAPI(kernel32, FileTimeToSystemTime, 2) {
    ft_to_systemtime(read_ft(ARG(0)), ARG(1));
    RET(1);
}
WAPI(kernel32, SystemTimeToFileTime, 2) {
    write_ft(ARG(1), systemtime_to_ft(ARG(0)));
    RET(1);
}
WAPI(kernel32, FileTimeToLocalFileTime, 2) {
    write_ft(ARG(1), read_ft(ARG(0)) + (uint64_t)utc_offset_100ns());
    RET(1);
}
WAPI(kernel32, LocalFileTimeToFileTime, 2) {
    write_ft(ARG(1), read_ft(ARG(0)) - (uint64_t)utc_offset_100ns());
    RET(1);
}
WAPI(kernel32, CompareFileTime, 2) {
    uint64_t a = read_ft(ARG(0)), b = read_ft(ARG(1));
    RET(a < b ? (uint32_t)-1 : a > b);
}
// TIME_ZONE_INFORMATION (172 bytes): Bias in minutes (UTC = local + bias)
WAPI(kernel32, GetTimeZoneInformation, 1) {
    memset(g2h(ARG(0)), 0, 172);
    gwrite32(ARG(0), (uint32_t)(int32_t)(-utc_offset_100ns() / 600000000));
    RET(0); // TIME_ZONE_ID_UNKNOWN
}

// --- environment --------------------------------------------------------------------------------------------------
// A small Windows-like environment instead of the host's.
static char **env;
static int nenv;
static pthread_mutex_t env_lock = PTHREAD_MUTEX_INITIALIZER;

static int env_find(const char *name);
static void env_init(void) {
    if (env) return;
    static const char *const defaults[] = {"ALLUSERSPROFILE=C:\\Documents and Settings\\All Users",
                                           "COMPUTERNAME=MAC",
                                           "OS=Windows_NT",
                                           "PATH=C:\\WINDOWS\\system32;C:\\WINDOWS",
                                           "SystemRoot=C:\\WINDOWS",
                                           "TEMP=C:\\Temp",
                                           "TMP=C:\\Temp",
                                           "USERNAME=Player",
                                           "USERPROFILE=C:\\Documents and Settings\\Player",
                                           "windir=C:\\WINDOWS",
                                           // Mono (Unity games): null checks in generated code instead
                                           // of access violations, which guest code cannot catch yet
                                           "MONO_DEBUG=explicit-null-checks"};
    int n = sizeof defaults / sizeof *defaults;
    env = calloc(256, sizeof *env);
    for (int i = 0; i < n; i++) env[nenv++] = strdup(defaults[i]);
    // DXH_WINENV_<name>=<value> on the host sets <name> for the guest (e.g. GC_DONT_GC for Mono's GC)
    extern char **environ;
    for (char **e = environ; *e && nenv < 255; e++)
        if (!strncmp(*e, "DXH_WINENV_", 11) && strchr(*e, '=')) {
            char name[256];
            snprintf(name, sizeof name, "%.*s", (int)(strchr(*e, '=') - (*e + 11)), *e + 11);
            int i = env_find(name);
            if (i >= 0) free(env[i]), env[i] = env[--nenv];
            env[nenv++] = strdup(*e + 11);
        }
}

static int env_find(const char *name) {
    size_t l = strlen(name);
    for (int i = 0; i < nenv; i++)
        if (!strncasecmp(env[i], name, l) && env[i][l] == '=') return i;
    return -1;
}

static const char *env_get(const char *name) {
    env_init();
    int i = env_find(name);
    return i >= 0 ? strchr(env[i], '=') + 1 : NULL;
}

static uint32_t env_set(char *name, char *value) {
    pthread_mutex_lock(&env_lock);
    env_init();
    int i = env_find(name);
    if (i >= 0) {
        free(env[i]);
        env[i] = env[--nenv];
    }
    if (value && nenv < 255) {
        char *e = malloc(strlen(name) + strlen(value) + 2);
        sprintf(e, "%s=%s", name, value);
        env[nenv++] = e;
    }
    pthread_mutex_unlock(&env_lock);
    free(name);
    free(value);
    return 1;
}
WAPI(kernel32, SetEnvironmentVariableA, 2) { RET(env_set(win_astr(ARG(0)), win_astr(ARG(1)))); }
WAPI(kernel32, SetEnvironmentVariableW, 2) { RET(env_set(win_wstr(ARG(0)), win_wstr(ARG(1)))); }

static uint32_t env_var(char *name, gaddr_t buf, uint32_t cap, bool wide) {
    pthread_mutex_lock(&env_lock);
    const char *v = env_get(name);
    free(name);
    if (!v) {
        pthread_mutex_unlock(&env_lock);
        win_set_last_error(ERROR_ENVVAR_NOT_FOUND);
        return 0;
    }
    uint32_t need = wide ? win_wlen_utf8(v) : (uint32_t)strlen(v), k = need + 1;
    if (cap > need) k = wide ? win_put_wstr(buf, cap, v) : win_put_astr(buf, cap, v);
    pthread_mutex_unlock(&env_lock);
    return k;
}
WAPI(kernel32, GetEnvironmentVariableA, 3) { RET(env_var(win_astr(ARG(0)), ARG(1), ARG(2), false)); }
WAPI(kernel32, GetEnvironmentVariableW, 3) { RET(env_var(win_wstr(ARG(0)), ARG(1), ARG(2), true)); }

static gaddr_t env_block(bool wide) {
    pthread_mutex_lock(&env_lock);
    env_init();
    uint32_t units = 1;
    for (int i = 0; i < nenv; i++) units += (wide ? win_wlen_utf8(env[i]) : (uint32_t)strlen(env[i])) + 1;
    gaddr_t b = gheap_alloc(units * (wide ? 2 : 1)), p = b;
    for (int i = 0; i < nenv; i++)
        p += ((wide ? win_put_wstr(p, units, env[i]) : win_put_astr(p, units, env[i])) + 1) * (wide ? 2 : 1);
    if (wide) gwrite16(p, 0);
    else gwrite8(p, 0);
    pthread_mutex_unlock(&env_lock);
    return b;
}
WAPI(kernel32, GetEnvironmentStrings, 0) { RET(env_block(false)); }
WAPI(kernel32, GetEnvironmentStringsA, 0) { RET(env_block(false)); }
WAPI(kernel32, GetEnvironmentStringsW, 0) { RET(env_block(true)); }
WAPI(kernel32, FreeEnvironmentStringsA, 1) {
    gheap_free(ARG(0));
    RET(1);
}
WAPI(kernel32, FreeEnvironmentStringsW, 1) {
    gheap_free(ARG(0));
    RET(1);
}

static uint32_t name_query(const char *v, gaddr_t buf, gaddr_t psize, bool wide, bool count_nul) {
    uint32_t cap = gread32(psize), need = (wide ? win_wlen_utf8(v) : (uint32_t)strlen(v)) + 1;
    if (cap < need) {
        gwrite32(psize, need);
        win_set_last_error(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    if (wide) win_put_wstr(buf, cap, v);
    else win_put_astr(buf, cap, v);
    gwrite32(psize, count_nul ? need : need - 1);
    return 1;
}
WAPI(kernel32, GetComputerNameA, 2) { RET(name_query("MAC", ARG(0), ARG(1), false, false)); }
WAPI(kernel32, GetComputerNameW, 2) { RET(name_query("MAC", ARG(0), ARG(1), true, false)); }
WAPI(advapi32, GetUserNameA, 2) { RET(name_query("Player", ARG(0), ARG(1), false, true)); }
WAPI(advapi32, GetUserNameW, 2) { RET(name_query("Player", ARG(0), ARG(1), true, true)); }

// --- registry: empty and write-only ------------------------------------------------------------------------------------
WAPI(advapi32, RegOpenKeyExA, 5) { RET(ERROR_FILE_NOT_FOUND); }
WAPI(advapi32, RegOpenKeyExW, 5) { RET(ERROR_FILE_NOT_FOUND); }
WAPI(advapi32, RegOpenKeyA, 3) { RET(ERROR_FILE_NOT_FOUND); }
WAPI(advapi32, RegOpenKeyW, 3) { RET(ERROR_FILE_NOT_FOUND); }
// RegCreateKeyEx(key, subkey, reserved, class, options, sam, sa, *result, *disposition)
static uint32_t reg_create(gaddr_t result, gaddr_t disp) {
    if (result) gwrite32(result, 0x80001000);
    if (disp) gwrite32(disp, 1); // REG_CREATED_NEW_KEY
    return 0;
}
WAPI(advapi32, RegCreateKeyExA, 9) { RET(reg_create(ARG(7), ARG(8))); }
WAPI(advapi32, RegCreateKeyExW, 9) { RET(reg_create(ARG(7), ARG(8))); }
WAPI(advapi32, RegCreateKeyA, 3) { RET(reg_create(ARG(2), 0)); }
WAPI(advapi32, RegCreateKeyW, 3) { RET(reg_create(ARG(2), 0)); }
WAPI(advapi32, RegSetValueExA, 6) { RET(0); }
WAPI(advapi32, RegSetValueExW, 6) { RET(0); }
WAPI(advapi32, RegQueryValueExA, 6) { RET(ERROR_FILE_NOT_FOUND); }
WAPI(advapi32, RegQueryValueExW, 6) { RET(ERROR_FILE_NOT_FOUND); }
WAPI(advapi32, RegCloseKey, 1) { RET(0); }
WAPI(advapi32, RegDeleteKeyA, 2) { RET(0); }
WAPI(advapi32, RegDeleteKeyW, 2) { RET(0); }
WAPI(advapi32, RegEnumKeyExA, 8) { RET(ERROR_NO_MORE_ITEMS); }
WAPI(advapi32, RegEnumKeyExW, 8) { RET(ERROR_NO_MORE_ITEMS); }
WAPI(advapi32, RegEnumValueA, 8) { RET(ERROR_NO_MORE_ITEMS); }
WAPI(advapi32, RegEnumValueW, 8) { RET(ERROR_NO_MORE_ITEMS); }

// --- misc -----------------------------------------------------------------------------------------------------------
WAPI(kernel32, Beep, 2) { RET(1); }

WAPI(kernel32, GlobalAddAtomW, 1) {
    static uint32_t next = 0xc000;
    RET(__atomic_add_fetch(&next, 1, __ATOMIC_RELAXED));
}
WAPI(kernel32, GlobalAddAtomA, 1) {
    static uint32_t next = 0xd000;
    RET(__atomic_add_fetch(&next, 1, __ATOMIC_RELAXED));
}

// FormatMessage(flags, source, id, lang, buf, size, args)
static uint32_t format_message(uint32_t flags, uint32_t id, gaddr_t buf, uint32_t size, bool wide) {
    char msg[64];
    snprintf(msg, sizeof msg, "Error %u.\r\n", id);
    uint32_t n = (uint32_t)strlen(msg);
    if (flags & 0x100) { // FORMAT_MESSAGE_ALLOCATE_BUFFER: buf receives a LocalAlloc'd pointer
        gaddr_t p = gheap_alloc((n + 1) * (wide ? 2 : 1));
        if (wide) win_put_wstr(p, n + 1, msg);
        else win_put_astr(p, n + 1, msg);
        gwrite32(buf, p);
        return n;
    }
    return wide ? win_put_wstr(buf, size, msg) : win_put_astr(buf, size, msg);
}
WAPI(kernel32, FormatMessageA, 7) { RET(format_message(ARG(0), ARG(2), ARG(4), ARG(5), false)); }
WAPI(kernel32, FormatMessageW, 7) { RET(format_message(ARG(0), ARG(2), ARG(4), ARG(5), true)); }

WAPI(kernel32, CreateProcessA, 10) {
    LOGE("win: CreateProcessA(%s, %s) not supported", ARG(0) ? ARGS(0) : "", ARG(1) ? ARGS(1) : "");
    win_set_last_error(ERROR_NOT_SUPPORTED);
    RET(0);
}
WAPI(kernel32, CreateProcessW, 10) {
    char *a = win_wstr(ARG(0)), *c = win_wstr(ARG(1));
    LOGE("win: CreateProcessW(%s, %s) not supported", a ? a : "", c ? c : "");
    free(a), free(c);
    win_set_last_error(ERROR_NOT_SUPPORTED);
    RET(0);
}

// GetProcAddress-only helpers some runtimes probe for
WAPI(kernel32, GetSystemDirectoryA, 2) { RET(win_put_astr(ARG(0), ARG(1), "C:\\WINDOWS\\system32")); }
WAPI(kernel32, GetSystemDirectoryW, 2) { RET(win_put_wstr(ARG(0), ARG(1), "C:\\WINDOWS\\system32")); }
WAPI(kernel32, GetWindowsDirectoryA, 2) { RET(win_put_astr(ARG(0), ARG(1), "C:\\WINDOWS")); }
WAPI(kernel32, GetWindowsDirectoryW, 2) { RET(win_put_wstr(ARG(0), ARG(1), "C:\\WINDOWS")); }
WAPI(kernel32, GetTempPathA, 2) { RET(win_put_astr(ARG(1), ARG(0), "C:\\Temp\\")); }
WAPI(kernel32, GetTempPathW, 2) { RET(win_put_wstr(ARG(1), ARG(0), "C:\\Temp\\")); }

// --- comctl32, comdlg32, shell32, ole32 ---------------------------------------------------------------------------
static void init_common_controls(struct guest_regs *r) { r->pop = 0; }
THUNK_AS(w_comctl32_17, "comctl32.dll!#17") { init_common_controls(r); }
THUNK_AS(w_comctl32_InitCommonControls, "comctl32.dll!InitCommonControls") { init_common_controls(r); }
WAPI(comctl32, InitCommonControlsEx, 1) { RET(1); }
WAPI(comdlg32, ChooseColorA, 1) { RET(0); }
WAPI(comdlg32, GetOpenFileNameA, 1) { RET(0); }
WAPI(comdlg32, GetOpenFileNameW, 1) { RET(0); }
WAPI(comdlg32, GetSaveFileNameA, 1) { RET(0); }
WAPI(comdlg32, GetSaveFileNameW, 1) { RET(0); }
WAPI(comdlg32, CommDlgExtendedError, 0) { RET(0); }

// ShellExecute(hwnd, op, file, params, dir, show): URLs open in the browser
static uint32_t shell_execute(char *file) {
    LOGI("win: ShellExecute(%s)", file ? file : "");
    if (file && (!strncasecmp(file, "http://", 7) || !strncasecmp(file, "https://", 8))) {
        pid_t pid = fork();
        if (pid == 0) {
            execl("/usr/bin/open", "open", file, (char *)NULL);
            _exit(1);
        }
    }
    free(file);
    return 42; // > 32: success
}
// ShellExecuteExA(SHELLEXECUTEINFOA*): a program of the game (a starter running
// the main executable) replaces this process.
WAPI(shell32, ShellExecuteExA, 1) {
    gaddr_t i = ARG(0);
    char *file = win_astr(gread32(i + 16)), *params = win_astr(gread32(i + 20)), *dir = win_astr(gread32(i + 24));
    LOGI("win: ShellExecuteEx(%s, %s, dir %s)", file ? file : "", params ? params : "", dir ? dir : "");
    size_t fl = file ? strlen(file) : 0;
    // Invisible War changes maps by restarting itself through "Ion Launcher.exe <exe> <display>
    // "<title>" <arguments>". The launcher synchronizes with the running game through named
    // mutexes and a process handle; here the new program replaces the process, so the game
    // is started directly with the arguments.
    if (fl >= 16 && !strcasecmp(file + fl - 16, "Ion Launcher.exe") && params) {
        char exe[256] = "";
        const char *p = params;
        while (*p == ' ') p++;
        size_t n = strcspn(p, " ");
        snprintf(exe, sizeof exe, "%.*s", (int)n, p);
        p += n;
        while (*p == ' ') p++;
        if (*p != '"') { // display name (empty here)
            p += strcspn(p, " ");
            while (*p == ' ') p++;
        }
        if (*p == '"') { // title
            p++;
            p += strcspn(p, "\"");
            if (*p) p++;
            while (*p == ' ') p++;
        }
        char *np = strdup(p);
        memcpy(file + fl - 16, "", 1);
        char *nf = malloc(fl + sizeof exe);
        sprintf(nf, "%s%s", file, exe);
        LOGI("win: Ion Launcher: starting %s %s", nf, np);
        free(file), free(params);
        file = nf, params = np;
        fl = strlen(file);
    }
    if (fl > 4 && !strcasecmp(file + fl - 4, ".exe")) {
        char win[1024];
        bool absolute = file[0] == '\\' || (file[0] && file[1] == ':');
        if (dir && *dir && !absolute) snprintf(win, sizeof win, "%s\\%s", dir, file);
        else snprintf(win, sizeof win, "%s", file);
        char *host = win_host_path(win);
        char self[PATH_MAX];
        uint32_t size = sizeof self;
        if (host && access(host, R_OK) == 0 && _NSGetExecutablePath(self, &size) == 0) {
            LOGI("win: starting %s", host);
            setenv("DXH_WIN_CMDLINE_TAIL", params ? params : "", 1);
            char gen[16];
            snprintf(gen, sizeof gen, "%d", (getenv("DXH_WIN_GEN") ? atoi(getenv("DXH_WIN_GEN")) : 0) + 1);
            setenv("DXH_WIN_GEN", gen, 1);
            fflush(NULL);
            // A new process, not exec: after exec the process stays known to the window server
            // as the old application and cannot become active again (the game then waits for
            // its activation forever, with a black window).
            extern char **environ;
            char *argv[] = {self, host, NULL};
            pid_t child;
            if (posix_spawn(&child, self, NULL, NULL, argv, environ) == 0) {
                LOGI("win: the game continues as process %d", (int)child);
                fflush(NULL);
                _exit(0);
            }
        }
        LOGE("win: ShellExecuteEx: cannot start %s", host ? host : win);
        free(host);
    } else if (file)
        shell_execute(strdup(file));
    free(file), free(params), free(dir);
    gwrite32(i + 32, 42); // hInstApp > 32: success
    RET(1);
}
WAPI(shell32, ShellExecuteA, 6) { RET(shell_execute(win_astr(ARG(2)))); }
WAPI(shell32, ShellExecuteW, 6) { RET(shell_execute(win_wstr(ARG(2)))); }
WAPI(shell32, Shell_NotifyIconA, 2) { RET(1); }
WAPI(shell32, Shell_NotifyIconW, 2) { RET(1); }

WAPI(ole32, CoInitialize, 1) { RET(0); }
WAPI(ole32, CoInitializeEx, 2) { RET(0); }
WAPI(ole32, CoUninitialize, 0) {}
// CoCreateInstance(clsid, outer, ctx, iid, out): no COM servers
WAPI(ole32, CoCreateInstance, 5) {
    if (ARG(4)) gwrite32(ARG(4), 0);
    RET(0x80040154); // REGDB_E_CLASSNOTREG
}
WAPI(ole32, CoCreateGuid, 1) {
    for (int i = 0; i < 16; i++) gwrite8(ARG(0) + (uint32_t)i, (uint8_t)arc4random());
    RET(0);
}
WAPI(ole32, CoTaskMemAlloc, 1) { RET(gheap_alloc(ARG(0) ? ARG(0) : 1)); }
WAPI(ole32, CoTaskMemFree, 1) {
    if (ARG(0)) gheap_free(ARG(0));
}
