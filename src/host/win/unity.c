// Windows functions first needed by the Unity 4 player and its Mono runtime
// (Deus Ex: The Fall, DeusEx_steam.exe): small kernel32 / advapi32 / user32
// additions and the system DLLs only Unity imports (version, psapi, imm32,
// hid, shlwapi, iphlpapi, dnsapi, winhttp, msacm32, xinput). Most are stubs
// that report "nothing there"; the player falls back on its own.
#include "win.h"

#include "../pe.h"

#include <ctype.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

// --- kernel32 -----------------------------------------------------------------------------------------------
WAPI(kernel32, HeapSetInformation, 4) { RET(1); }
WAPI(kernel32, GetProcessAffinityMask, 3) {
    if (ARG(1)) gwrite32(ARG(1), 1);
    if (ARG(2)) gwrite32(ARG(2), 1);
    RET(1);
}
WAPI(kernel32, GetUserDefaultLangID, 0) { RET(0x409); }
WAPI(kernel32, DebugBreak, 0) { LOGE("win: DebugBreak"); }
WAPI(kernel32, FreeConsole, 0) { RET(1); }
WAPI(kernel32, GetConsoleCP, 0) { RET(437); }
WAPI(kernel32, FlushConsoleInputBuffer, 1) { RET(1); }
WAPI(kernel32, CancelIo, 1) { RET(1); }
WAPI(kernel32, GetOverlappedResult, 4) {
    win_set_last_error(ERROR_INVALID_FUNCTION);
    RET(0);
}

// GlobalMemoryStatusEx(MEMORYSTATUSEX*): 2 GB of a 32-bit process
WAPI(kernel32, GlobalMemoryStatusEx, 1) {
    gaddr_t p = ARG(0);
    uint64_t phys = 0;
    size_t len = sizeof phys;
    sysctlbyname("hw.memsize", &phys, &len, NULL, 0);
    gwrite32(p + 4, 30); // dwMemoryLoad
    uint64_t v[6] = {phys, phys / 2, phys * 2, phys, 0x7ffe0000ull, 0x60000000ull};
    for (int i = 0; i < 6; i++) {
        gwrite32(p + 8 + 8 * (uint32_t)i, (uint32_t)v[i]);
        gwrite32(p + 12 + 8 * (uint32_t)i, (uint32_t)(v[i] >> 32));
    }
    gwrite32(p + 56, 0), gwrite32(p + 60, 0);
    RET(1);
}

WAPI(kernel32, GetProcessTimes, 5) {
    for (int i = 1; i < 5; i++)
        if (ARG(i)) gwrite32(ARG(i), 0), gwrite32(ARG(i) + 4, 0);
    RET(1);
}

WAPI(kernel32, lstrlenA, 1) { RET(ARG(0) ? strlen(ARGS(0)) : 0); }
WAPI(kernel32, lstrcpyA, 2) {
    strcpy(g2h(ARG(0)), ARGS(1));
    RET(ARG(0));
}
WAPI(kernel32, lstrcpynA, 3) {
    uint32_t n = ARG(2);
    if (n) {
        strncpy(g2h(ARG(0)), ARGS(1), n - 1);
        ((char *)g2h(ARG(0)))[n - 1] = 0;
    }
    RET(ARG(0));
}
WAPI(kernel32, lstrcpynW, 3) {
    uint32_t n = ARG(2), i = 0;
    if (!n) RET(ARG(0));
    for (; i + 1 < n; i++) {
        uint16_t c = gread16(ARG(1) + 2 * i);
        if (!c) break;
        gwrite16(ARG(0) + 2 * i, c);
    }
    gwrite16(ARG(0) + 2 * i, 0);
    RET(ARG(0));
}
WAPI(kernel32, lstrcmpiA, 2) { RET((uint32_t)strcasecmp(ARGS(0), ARGS(1))); }

// File mappings: page-file backed ones are plain memory; views of files are
// copies read when mapped (writes do not reach the file).
struct fmapping {
    struct win_object obj;
    int fd; // dup of the file's descriptor, -1 for page-file backed
    uint64_t size;
    gaddr_t anon; // page-file backed: the one shared view
};
static uint32_t create_mapping(uint32_t file, uint32_t size_hi, uint32_t size_lo) {
    struct fmapping *m = calloc(1, sizeof *m);
    m->obj.type = WH_OTHER;
    m->fd = -1;
    m->size = (uint64_t)size_hi << 32 | size_lo;
    if (file != WIN_INVALID_HANDLE) {
        int fd = win_file_fd(file);
        struct stat st;
        if (fd < 0 || fstat(fd, &st)) {
            free(m);
            win_set_last_error(ERROR_INVALID_HANDLE);
            return 0;
        }
        m->fd = dup(fd);
        if (!m->size) m->size = (uint64_t)st.st_size;
    }
    return win_handle_new(&m->obj);
}
WAPI(kernel32, CreateFileMappingA, 6) { RET(create_mapping(ARG(0), ARG(3), ARG(4))); }
WAPI(kernel32, CreateFileMappingW, 6) { RET(create_mapping(ARG(0), ARG(3), ARG(4))); }
// MapViewOfFile(mapping, access, offset hi, offset lo, size)
WAPI(kernel32, MapViewOfFile, 5) {
    struct fmapping *m = (struct fmapping *)win_handle_get(ARG(0), WH_OTHER);
    if (!m) RET(0);
    uint64_t off = (uint64_t)ARG(2) << 32 | ARG(3);
    uint64_t len = ARG(4) ? ARG(4) : m->size - off;
    if (m->fd < 0) {
        if (!m->anon) {
            m->anon = gmem_map_anywhere((uint32_t)((m->size + GPAGE_SIZE - 1) & ~(uint64_t)(GPAGE_SIZE - 1)), GPROT_RW, 0x10000);
            if (m->anon) memset(g2h(m->anon), 0, (size_t)m->size);
        }
        RET(m->anon ? m->anon + (uint32_t)off : 0);
    }
    gaddr_t v = gmem_map_anywhere((uint32_t)((len + GPAGE_SIZE - 1) & ~(uint64_t)(GPAGE_SIZE - 1)), GPROT_RW, 0x10000);
    if (!v) {
        win_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        RET(0);
    }
    ssize_t n = pread(m->fd, g2h(v), (size_t)len, (off_t)off);
    if (n < (ssize_t)len) memset((uint8_t *)g2h(v) + (n > 0 ? n : 0), 0, (size_t)(len - (uint64_t)(n > 0 ? n : 0)));
    LOGD("win: MapViewOfFile(%#x, %#llx bytes at %#llx) = %#x", ARG(0), (unsigned long long)len, (unsigned long long)off, v);
    RET(v);
}
WAPI(kernel32, UnmapViewOfFile, 1) { RET(1); } // views stay (address space is plentiful for now)

WAPI(kernel32, OpenEventA, 3) {
    win_set_last_error(ERROR_FILE_NOT_FOUND);
    RET(0);
}
WAPI(kernel32, OpenEventW, 3) {
    win_set_last_error(ERROR_FILE_NOT_FOUND);
    RET(0);
}
WAPI(kernel32, OpenMutexW, 3) {
    win_set_last_error(ERROR_FILE_NOT_FOUND);
    RET(0);
}
WAPI(kernel32, OpenSemaphoreW, 3) {
    win_set_last_error(ERROR_FILE_NOT_FOUND);
    RET(0);
}
WAPI(kernel32, OpenProcess, 3) {
    win_set_last_error(ERROR_ACCESS_DENIED);
    RET(0);
}

WAPI(kernel32, ExpandEnvironmentStringsA, 3) {
    // no expansion: copy
    const char *s = ARGS(0);
    uint32_t n = (uint32_t)strlen(s) + 1;
    if (ARG(2) >= n) strcpy(g2h(ARG(1)), s);
    RET(n);
}

WAPI(kernel32, GetDiskFreeSpaceExW, 4) {
    for (int i = 1; i < 4; i++)
        if (ARG(i)) gwrite32(ARG(i), 0), gwrite32(ARG(i) + 4, 16); // 64 GB
    RET(1);
}
WAPI(kernel32, GetLogicalDriveStringsW, 2) {
    if (ARG(0) < 5) RET(5);
    win_put_wstr(ARG(1), 4, "C:\\");
    gwrite16(ARG(1) + 8, 0);
    RET(4);
}
WAPI(kernel32, GetVolumeInformationW, 8) {
    if (ARG(1)) win_put_wstr(ARG(1), ARG(2), "MAC");
    if (ARG(3)) gwrite32(ARG(3), 0x12345678);
    if (ARG(4)) gwrite32(ARG(4), 255);
    if (ARG(5)) gwrite32(ARG(5), 3);
    if (ARG(6)) win_put_wstr(ARG(6), ARG(7), "NTFS");
    RET(1);
}

// GetFileAttributesExW(name, level, WIN32_FILE_ATTRIBUTE_DATA*)
WAPI(kernel32, GetFileAttributesExW, 3) {
    char *w = win_wstr(ARG(0));
    char *h = win_host_path(w);
    struct stat st;
    int rc = h ? stat(h, &st) : -1;
    free(w), free(h);
    if (rc) {
        win_set_last_error(ERROR_FILE_NOT_FOUND);
        RET(0);
    }
    gaddr_t p = ARG(2);
    gwrite32(p, S_ISDIR(st.st_mode) ? 0x10 : 0x80);
    uint64_t ft = ((uint64_t)st.st_mtime + 11644473600ull) * 10000000ull;
    for (int i = 0; i < 3; i++) gwrite32(p + 4 + 8 * (uint32_t)i, (uint32_t)ft), gwrite32(p + 8 + 8 * (uint32_t)i, (uint32_t)(ft >> 32));
    gwrite32(p + 28, (uint32_t)((uint64_t)st.st_size >> 32));
    gwrite32(p + 32, (uint32_t)st.st_size);
    RET(1);
}

WAPI(kernel32, WritePrivateProfileStringW, 4) { RET(1); }
WAPI(kernel32, ReplaceFileW, 6) {
    win_set_last_error(ERROR_NOT_SUPPORTED);
    RET(0);
}
WAPI(kernel32, VerLanguageNameW, 3) { RET(win_put_wstr(ARG(1), ARG(2), "English (United States)")); }

// SYSTEMTIME -> "MM/dd/yy", "HH:mm:ss" (format strings ignored)
WAPI(kernel32, GetDateFormatA, 6) {
    char b[32] = "01/01/14";
    gaddr_t st = ARG(2);
    if (st) snprintf(b, sizeof b, "%02u/%02u/%02u", gread16(st + 2), gread16(st + 6), gread16(st) % 100);
    if (!ARG(5)) RET(strlen(b) + 1);
    RET(win_put_astr(ARG(4), ARG(5), b) + 1);
}
WAPI(kernel32, GetTimeFormatA, 6) {
    char b[32] = "00:00:00";
    gaddr_t st = ARG(2);
    if (st) snprintf(b, sizeof b, "%02u:%02u:%02u", gread16(st + 8), gread16(st + 10), gread16(st + 12));
    if (!ARG(5)) RET(strlen(b) + 1);
    RET(win_put_astr(ARG(4), ARG(5), b) + 1);
}
// FileTimeToDosDateTime(ft, *date, *time)
WAPI(kernel32, FileTimeToDosDateTime, 3) {
    gwrite16(ARG(1), (34 << 9) | (1 << 5) | 1); // 2014-01-01
    gwrite16(ARG(2), 0);
    RET(1);
}

// --- advapi32 ---------------------------------------------------------------------------------------------------
WAPI(advapi32, RegDeleteValueA, 2) { RET(0); }
WAPI(advapi32, RegisterEventSourceA, 2) { RET(0x5000); }
WAPI(advapi32, DeregisterEventSource, 1) { RET(1); }
WAPI(advapi32, ReportEventA, 9) { RET(1); }
WAPI(advapi32, OpenProcessToken, 3) {
    win_set_last_error(ERROR_ACCESS_DENIED);
    RET(0);
}
WAPI(advapi32, OpenThreadToken, 4) {
    win_set_last_error(ERROR_ACCESS_DENIED);
    RET(0);
}
WAPI(advapi32, RevertToSelf, 0) { RET(1); }
WAPI(advapi32, ImpersonateLoggedOnUser, 1) { RET(0); }
WAPI(advapi32, CryptAcquireContextA, 5) {
    gwrite32(ARG(0), 0xc0de);
    RET(1);
}
WAPI(advapi32, CryptAcquireContextW, 5) {
    gwrite32(ARG(0), 0xc0de);
    RET(1);
}
WAPI(advapi32, CryptReleaseContext, 2) { RET(1); }
WAPI(advapi32, CryptGenRandom, 3) {
    arc4random_buf(g2h(ARG(2)), ARG(1));
    RET(1);
}
WSTUB(advapi32, CryptCreateHash, 5, 0)
WSTUB(advapi32, CryptHashData, 4, 0)
WSTUB(advapi32, CryptGetHashParam, 5, 0)
WSTUB(advapi32, CryptDestroyHash, 1, 1)
WSTUB(advapi32, CryptDestroyKey, 1, 1)
WSTUB(advapi32, CryptImportKey, 6, 0)
WSTUB(advapi32, CryptVerifySignatureA, 6, 0)

// --- user32 -------------------------------------------------------------------------------------------------------
WAPI(user32, CopyRect, 2) {
    if (!ARG(0) || !ARG(1)) RET(0);
    memcpy(g2h(ARG(0)), g2h(ARG(1)), 16);
    RET(1);
}
WAPI(user32, OffsetRect, 3) {
    gaddr_t p = ARG(0);
    gwrite32(p, gread32(p) + ARG(1));
    gwrite32(p + 4, gread32(p + 4) + ARG(2));
    gwrite32(p + 8, gread32(p + 8) + ARG(1));
    gwrite32(p + 12, gread32(p + 12) + ARG(2));
    RET(1);
}
WAPI(user32, GetCaretBlinkTime, 0) { RET(530); }
WAPI(user32, MonitorFromWindow, 2) { RET(0x10001); }
WAPI(user32, WindowFromPoint, 2) { RET(0); }
WAPI(user32, GetAncestor, 2) { RET(ARG(0)); }
WAPI(user32, EnumWindows, 2) { RET(1); }
WAPI(user32, GetProcessWindowStation, 0) { RET(0x7001); }
WAPI(user32, GetThreadDesktop, 1) { RET(0x7002); }
// GetUserObjectInformation(obj, index, buf, len, *needed): UOI_FLAGS -> visible
static uint32_t user_object_info(gaddr_t r_index, gaddr_t buf, uint32_t len, gaddr_t needed) {
    if (r_index == 1 && len >= 12) { // UOI_FLAGS
        gwrite32(buf, 0), gwrite32(buf + 4, 0), gwrite32(buf + 8, 1); // WSF_VISIBLE
        if (needed) gwrite32(needed, 12);
        return 1;
    }
    if (needed) gwrite32(needed, 0);
    return 0;
}
WAPI(user32, GetUserObjectInformationA, 5) { RET(user_object_info(ARG(1), ARG(2), ARG(3), ARG(4))); }
WAPI(user32, GetUserObjectInformationW, 5) { RET(user_object_info(ARG(1), ARG(2), ARG(3), ARG(4))); }
WAPI(user32, EnumDisplayDevicesA, 4) { RET(0); }
WAPI(user32, RegisterRawInputDevices, 3) { RET(1); }
WAPI(user32, GetRawInputDeviceList, 3) {
    if (ARG(1)) gwrite32(ARG(1), 0);
    RET(0);
}
WAPI(user32, GetRawInputDeviceInfoW, 4) { RET(0xffffffff); }
WAPI(user32, GetRawInputData, 5) { RET(0xffffffff); }
WAPI(user32, RegisterDeviceNotificationW, 3) { RET(0x7003); }
WAPI(user32, UnregisterDeviceNotification, 1) { RET(1); }
WAPI(user32, CreateIconIndirect, 1) { RET(0x7004); }
WAPI(user32, DestroyCursor, 1) { RET(1); }
WAPI(user32, LoadImageA, 6) { RET(0x7005); }
WAPI(user32, CheckDlgButton, 3) { RET(1); }
WAPI(user32, IsDlgButtonChecked, 2) { RET(0); }
WAPI(user32, SetDlgItemTextA, 3) { RET(1); }
WAPI(user32, SetDlgItemTextW, 3) { RET(1); }
WAPI(user32, SendDlgItemMessageW, 5) { RET(0); }
WAPI(user32, SendMessageTimeoutA, 7) {
    if (ARG(6)) gwrite32(ARG(6), 0);
    RET(1);
}
WAPI(user32, SendMessageTimeoutW, 7) {
    if (ARG(6)) gwrite32(ARG(6), 0);
    RET(1);
}
WAPI(user32, WaitForInputIdle, 2) { RET(0); }

// --- imm32 --------------------------------------------------------------------------------------------------------
WAPI(imm32, ImmGetContext, 1) { RET(0); }
WAPI(imm32, ImmReleaseContext, 2) { RET(1); }
WAPI(imm32, ImmAssociateContext, 2) { RET(0); }
WAPI(imm32, ImmAssociateContextEx, 3) { RET(1); }
WAPI(imm32, ImmGetCompositionStringW, 4) { RET(0); }
WAPI(imm32, ImmSetCompositionStringW, 6) { RET(0); }
WAPI(imm32, ImmGetConversionStatus, 3) { RET(0); }
WAPI(imm32, ImmSetOpenStatus, 2) { RET(1); }

// --- shell32 / shlwapi ----------------------------------------------------------------------------------------------
// SHGetFolderPathW(hwnd, csidl, token, flags, path)
WAPI(shell32, SHGetFolderPathW, 5) {
    const char *p;
    switch (ARG(1) & 0xff) {
    case 0x05: p = "C:\\Documents and Settings\\Player\\My Documents"; break;      // CSIDL_PERSONAL
    case 0x1a: p = "C:\\Documents and Settings\\Player\\Application Data"; break;  // CSIDL_APPDATA
    case 0x1c: p = "C:\\Documents and Settings\\Player\\Local Settings\\Application Data"; break;
    case 0x23: p = "C:\\Documents and Settings\\All Users\\Application Data"; break;
    default: p = "C:\\Documents and Settings\\Player"; break;
    }
    win_put_wstr(ARG(4), 260, p);
    RET(0);
}
// CommandLineToArgvW(cmdline, *argc): returns one LocalAlloc block (pointers + strings)
WAPI(shell32, CommandLineToArgvW, 2) {
    char *s = win_wstr(ARG(0));
    char *argv[256];
    int argc = 0;
    char *p = s;
    while (*p && argc < 256) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        char *out = p, *start = p;
        bool q = false;
        while (*p && (q || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') q = !q, p++;
            else *out++ = *p++;
        }
        if (*p) p++;
        *out = 0;
        argv[argc++] = start;
    }
    uint32_t size = 4 * (uint32_t)(argc + 1);
    for (int i = 0; i < argc; i++) size += 2 * (win_wlen_utf8(argv[i]) + 1);
    gaddr_t b = gheap_alloc(size), str = b + 4 * (uint32_t)(argc + 1);
    for (int i = 0; i < argc; i++) {
        gwrite32(b + 4 * (uint32_t)i, str);
        str += 2 * (win_put_wstr(str, 0x10000, argv[i]) + 1);
    }
    gwrite32(b + 4 * (uint32_t)argc, 0);
    gwrite32(ARG(1), (uint32_t)argc);
    free(s);
    RET(b);
}
WSTUB(shell32, ShellExecuteExW, 1, 0)
static uint32_t path_test(gaddr_t w, bool dir) {
    char *s = win_wstr(w), *h = win_host_path(s);
    struct stat st;
    bool ok = h && stat(h, &st) == 0 && (!dir || S_ISDIR(st.st_mode));
    free(s), free(h);
    return ok;
}
WAPI(shlwapi, PathFileExistsW, 1) { RET(path_test(ARG(0), false)); }
WAPI(shlwapi, PathIsDirectoryW, 1) { RET(path_test(ARG(0), true) ? 0x10 : 0); }
WAPI(shlwapi, SHDeleteKeyA, 2) { RET(0); }

// --- version --------------------------------------------------------------------------------------------------------
WAPI(version, GetFileVersionInfoSizeA, 2) { RET(0); }
WAPI(version, GetFileVersionInfoSizeW, 2) { RET(0); }
WAPI(version, GetFileVersionInfoA, 4) { RET(0); }
WAPI(version, GetFileVersionInfoW, 4) { RET(0); }
WAPI(version, VerQueryValueA, 4) { RET(0); }
WAPI(version, VerQueryValueW, 4) { RET(0); }

// --- psapi ----------------------------------------------------------------------------------------------------------
WAPI(psapi, EnumProcesses, 3) {
    if (ARG(1) >= 4) gwrite32(ARG(0), (uint32_t)getpid());
    gwrite32(ARG(2), 4);
    RET(1);
}
WSTUB(psapi, EnumProcessModules, 4, 0)
WSTUB(psapi, GetModuleBaseNameW, 4, 0)
WAPI(psapi, GetModuleFileNameExW, 4) {
    char buf[PATH_MAX];
    win_module_path(ARG(1), buf, sizeof buf);
    RET(win_put_wstr(ARG(2), ARG(3), buf));
}
// GetModuleInformation(process, module, MODULEINFO*, size)
WAPI(psapi, GetModuleInformation, 4) {
    struct pe_image *img = win_module_image(ARG(1));
    if (!img || ARG(3) < 12) RET(0);
    gwrite32(ARG(2), img->base);
    gwrite32(ARG(2) + 4, img->size);
    gwrite32(ARG(2) + 8, img->entry);
    RET(1);
}

// --- network helpers, HID, audio compression, XInput -------------------------------------------------------------
WAPI(iphlpapi, GetIpAddrTable, 3) { RET(50); } // ERROR_NOT_SUPPORTED
WAPI(dnsapi, DnsQuery_A, 6) { RET(9003); }     // DNS_ERROR_RCODE_NAME_ERROR
WAPI(dnsapi, DnsFree, 2) {}
WAPI(winhttp, WinHttpGetIEProxyConfigForCurrentUser, 1) {
    memset(g2h(ARG(0)), 0, 16);
    RET(1);
}
WAPI(hid, HidD_GetHidGuid, 1) { memset(g2h(ARG(0)), 0, 16); }
WSTUB(hid, HidD_GetPreparsedData, 2, 0)
WSTUB(hid, HidD_FreePreparsedData, 1, 1)
WSTUB(hid, HidD_GetProductString, 3, 0)
WSTUB(hid, HidP_GetCaps, 2, 0xc0110001)
WSTUB(hid, HidP_GetButtonCaps, 4, 0xc0110001)
WSTUB(hid, HidP_GetValueCaps, 4, 0xc0110001)
WSTUB(hid, HidP_GetData, 6, 0xc0110001)
WSTUB(hid, HidP_MaxDataListLength, 2, 0)
WSTUB(msacm32, acmFormatSuggest, 5, 1)
WSTUB(msacm32, acmStreamOpen, 8, 1)
WSTUB(msacm32, acmStreamSize, 4, 1)
WSTUB(msacm32, acmStreamPrepareHeader, 3, 1)
WSTUB(msacm32, acmStreamUnprepareHeader, 3, 1)
WSTUB(msacm32, acmStreamConvert, 3, 1)
// XInputGetState (#2) / XInputSetState (#3) / XInputGetCapabilities (#4): no controller
THUNK_AS(w_xinput1_3_2, "xinput1_3.dll!#2") {
    r->pop = 8;
    RET(1167); // ERROR_DEVICE_NOT_CONNECTED
}
THUNK_AS(w_xinput1_3_3, "xinput1_3.dll!#3") {
    r->pop = 8;
    RET(1167);
}
THUNK_AS(w_xinput1_3_4, "xinput1_3.dll!#4") {
    r->pop = 12;
    RET(1167);
}

// --- vectored exception handlers ---------------------------------------------------------------------------------
// Registered only: guest faults are not delivered to them yet (see
// win_vectored_handlers for the list).
static gaddr_t veh[16];
static int nveh;
gaddr_t win_vectored_handler(int i) { return i < nveh ? veh[i] : 0; }
WAPI(kernel32, AddVectoredExceptionHandler, 2) {
    if (nveh == 16) RET(0);
    if (ARG(0)) {
        memmove(veh + 1, veh, sizeof(gaddr_t) * (size_t)nveh);
        veh[0] = ARG(1);
    } else
        veh[nveh] = ARG(1);
    nveh++;
    LOGI("win: vectored exception handler %#x registered", ARG(1));
    RET(ARG(1));
}
WAPI(kernel32, RemoveVectoredExceptionHandler, 1) {
    for (int i = 0; i < nveh; i++)
        if (veh[i] == ARG(0)) {
            memmove(veh + i, veh + i + 1, sizeof(gaddr_t) * (size_t)(nveh - i - 1));
            nveh--;
            RET(1);
        }
    RET(0);
}
// Windows 7 SP1 exception policy (Mono probes it with GetProcAddress)
WAPI(kernel32, GetProcessUserModeExceptionPolicy, 1) { RET(0); }
WAPI(kernel32, SetProcessUserModeExceptionPolicy, 1) { RET(1); }
// GetLogicalProcessorInformation(buf, *len): one core, as GetSystemInfo reports
// (SYSTEM_LOGICAL_PROCESSOR_INFORMATION: mask, relationship, 16-byte union)
WAPI(kernel32, GetLogicalProcessorInformation, 2) {
    uint32_t need = 24;
    if (!ARG(0) || gread32(ARG(1)) < need) {
        gwrite32(ARG(1), need);
        win_set_last_error(ERROR_INSUFFICIENT_BUFFER);
        RET(0);
    }
    memset(g2h(ARG(0)), 0, need);
    gwrite32(ARG(0), 1); // ProcessorMask
    gwrite32(ARG(0) + 4, 0); // RelationProcessorCore
    gwrite32(ARG(1), need);
    RET(1);
}

// --- probed with GetProcAddress -----------------------------------------------------------------------------------
WAPI(kernel32, IsWow64Process, 2) {
    if (ARG(1)) gwrite32(ARG(1), 0);
    RET(1);
}
WAPI(kernel32, SetThreadStackGuarantee, 1) {
    if (ARG(0)) gwrite32(ARG(0), 0);
    RET(1);
}
WAPI(kernel32, GetProcessId, 1) { RET(ARG(0) == 0xffffffff ? (uint32_t)getpid() : 0); }
WAPI(kernel32, CreateToolhelp32Snapshot, 2) { RET(WIN_INVALID_HANDLE); }
WAPI(psapi, GetModuleBaseNameA, 4) { RET(0); }
WAPI(psapi, GetModuleFileNameExA, 4) {
    char buf[PATH_MAX];
    win_module_path(ARG(1), buf, sizeof buf);
    RET(win_put_astr(ARG(2), ARG(3), buf));
}
WAPI(user32, GetCursorInfo, 1) {
    gaddr_t p = ARG(0);
    gwrite32(p + 4, 1);   // CURSOR_SHOWING
    gwrite32(p + 8, 0x7006);
    gwrite32(p + 12, 0), gwrite32(p + 16, 0);
    RET(1);
}
WAPI(user32, GetLastActivePopup, 1) { RET(ARG(0)); }
// ntdll: NTSTATUS STATUS_NOT_IMPLEMENTED for the information queries
WAPI(ntdll, NtQueryInformationProcess, 5) { RET(0xc0000002); }
WAPI(ntdll, NtQueryInformationThread, 5) { RET(0xc0000002); }
WAPI(ntdll, RtlNtStatusToDosError, 1) { RET(ARG(0) ? ERROR_INVALID_FUNCTION : 0); }

// SHGetKnownFolderPath(rfid, flags, token, PWSTR *path): a CoTaskMemAlloc'd path
WAPI(shell32, SHGetKnownFolderPath, 4) {
    static const struct {
        uint32_t d1;
        const char *path;
    } known[] = {
        {0xa520a1a4, "C:\\Users\\Player\\AppData\\LocalLow"},     // FOLDERID_LocalAppDataLow
        {0xf1b32785, "C:\\Users\\Player\\AppData\\Local"},        // FOLDERID_LocalAppData
        {0x3eb685db, "C:\\Users\\Player\\AppData\\Roaming"},      // FOLDERID_RoamingAppData
        {0xfdd39ad0, "C:\\Users\\Player\\Documents"},             // FOLDERID_Documents
        {0x4c5c32ff, "C:\\Users\\Player\\Saved Games"},           // FOLDERID_SavedGames
        {0x5e6c858f, "C:\\Users\\Player"},                        // FOLDERID_Profile
        {0x62ab5d82, "C:\\ProgramData"},                          // FOLDERID_ProgramData
    };
    uint32_t d1 = gread32(ARG(0));
    for (size_t i = 0; i < sizeof known / sizeof *known; i++)
        if (known[i].d1 == d1) {
            uint32_t n = win_wlen_utf8(known[i].path) + 1;
            gaddr_t s = gheap_alloc(2 * n);
            win_put_wstr(s, n, known[i].path);
            gwrite32(ARG(3), s);
            RET(0);
        }
    LOGI("win: SHGetKnownFolderPath(%08x-...): unknown folder", d1);
    gwrite32(ARG(3), 0);
    RET(0x80070002); // HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)
}
// QueueUserAPC(fn, thread, data): there are no alertable waits that would run it
// (Mono interrupts threads with it at shutdown); report success.
WAPI(kernel32, QueueUserAPC, 3) { RET(1); }
