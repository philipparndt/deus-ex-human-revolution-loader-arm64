// Files and directories: path mapping (drive C: = game root) and the kernel32
// file functions on top of POSIX file descriptors.
#include "win.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

uint32_t win_errno_to_error(int e) {
    switch (e) {
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES:
    case EPERM:
    case EISDIR: return ERROR_ACCESS_DENIED;
    case EEXIST: return ERROR_ALREADY_EXISTS;
    case ENOMEM: return ERROR_NOT_ENOUGH_MEMORY;
    case EBADF: return ERROR_INVALID_HANDLE;
    default: return ERROR_INVALID_FUNCTION;
    }
}

// Resolve one path component case-insensitively in dir (Windows file names
// are case-insensitive; the host file system may not be).
static bool fix_case(const char *dir, char *comp) {
    DIR *d = opendir(*dir ? dir : ".");
    if (!d) return false;
    struct dirent *e;
    bool found = false;
    while ((e = readdir(d)))
        if (!strcasecmp(e->d_name, comp)) {
            strcpy(comp, e->d_name);
            found = true;
            break;
        }
    closedir(d);
    return found;
}

// Host folder of the Windows user profile (C:\Users\Player, C:\Documents and
// Settings\Player): DXH_WIN_PROFILE, else ~/Library/Application Support/dxhost/windows-profile.
static char profile_root[PATH_MAX];
static void profile_root_init(void) {
    const char *e = getenv("DXH_WIN_PROFILE");
    if (e && *e) strlcpy(profile_root, e, sizeof profile_root);
    else snprintf(profile_root, sizeof profile_root, "%s/Library/Application Support/dxhost/windows-profile", getenv("HOME") ? getenv("HOME") : "/tmp");
    char tmp[PATH_MAX];
    strlcpy(tmp, profile_root, sizeof tmp);
    for (char *q = tmp + 1; *q; q++)
        if (*q == '/') *q = 0, mkdir(tmp, 0755), *q = '/';
    mkdir(tmp, 0755);
}
const char *win_profile_root(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, profile_root_init);
    return profile_root;
}

char *win_host_path(const char *w) {
    if (!w) return NULL;
    char out[PATH_MAX];
    size_t n = 0;
    out[0] = 0;
    const char *p = w;
    if (!strncmp(p, "\\\\?\\", 4)) p += 4;
    if (((p[0] | 0x20) >= 'a' && (p[0] | 0x20) <= 'z') && p[1] == ':') {
        // The user's profile (AppData, documents: settings and saves) lives
        // outside the game folder.
        static const char *const profiles[] = {"\\Users\\Player", "\\Documents and Settings\\Player",
                                               "/Users/Player", "/Documents and Settings/Player"};
        const char *rest = NULL;
        for (size_t i = 0; i < sizeof profiles / sizeof *profiles && !rest; i++) {
            size_t l = strlen(profiles[i]);
            if (!strncasecmp(p + 2, profiles[i], l) && (!p[2 + l] || p[2 + l] == '\\' || p[2 + l] == '/')) rest = p + 2 + l;
        }
        if (rest) {
            strlcpy(out, win_profile_root(), sizeof out);
            n = strlen(out);
            p = rest;
        } else {
            strlcpy(out, win_game_root(), sizeof out);
            n = strlen(out);
            p += 2;
        }
        if (*p != '\\' && *p != '/') out[n++] = '/', out[n] = 0; // "C:file" = relative to the root
    } else if ((p[0] == '\\' && p[1] != '\\') || (p[0] == '/' && access(p, F_OK) != 0)) {
        // "\Content\x": the root of the current drive (a host path is left alone)
        strlcpy(out, win_game_root(), sizeof out);
        n = strlen(out);
    }
    for (; *p && n + 1 < sizeof out; p++) out[n++] = *p == '\\' ? '/' : *p;
    out[n] = 0;
    // collapse "//" and fix the case of components that do not exist as written
    struct stat st;
    if (stat(out, &st) != 0) {
        char fixed[PATH_MAX] = "", comp[NAME_MAX + 1];
        const char *s = out;
        if (*s == '/') strcpy(fixed, "/"), s++;
        while (*s) {
            const char *e = strchr(s, '/');
            size_t len = e ? (size_t)(e - s) : strlen(s);
            if (len && len <= NAME_MAX) {
                memcpy(comp, s, len);
                comp[len] = 0;
                char probe[PATH_MAX];
                snprintf(probe, sizeof probe, "%s%s", fixed, comp);
                if (strcmp(comp, ".") && strcmp(comp, "..") && stat(probe, &st) != 0) {
                    char dir[PATH_MAX];
                    strlcpy(dir, fixed, sizeof dir);
                    size_t dl = strlen(dir);
                    if (dl > 1 && dir[dl - 1] == '/') dir[dl - 1] = 0;
                    fix_case(dir, comp);
                }
                strlcat(fixed, comp, sizeof fixed);
                if (e) strlcat(fixed, "/", sizeof fixed);
            }
            s += len;
            if (*s == '/') s++;
        }
        strlcpy(out, fixed, sizeof out);
    }
    return strdup(out);
}

const char *win_win_path(const char *host, char *buf, size_t len) {
    char abs[PATH_MAX];
    if (!realpath(host, abs)) strlcpy(abs, host, sizeof abs);
    const char *root = win_game_root();
    size_t rl = strlen(root);
    if (!strncmp(abs, root, rl) && (abs[rl] == '/' || !abs[rl])) snprintf(buf, len, "C:%s", abs[rl] ? abs + rl : "/");
    else snprintf(buf, len, "Z:%s", abs);
    for (char *p = buf; *p; p++)
        if (*p == '/') *p = '\\';
    return buf;
}

// --- file handles ---------------------------------------------------------------------------------------------
struct wfile {
    struct win_object base;
    int fd;
    char *path;
    bool delete_on_close;
};

static void wfile_destroy(struct win_object *o) {
    struct wfile *f = (struct wfile *)o;
    if (f->fd > 2) close(f->fd);
    if (f->delete_on_close) unlink(f->path);
    free(f->path);
    free(f);
}

static uint32_t std_handles[3];
static uint32_t std_handle(int fd) {
    if (!std_handles[fd]) {
        struct wfile *f = calloc(1, sizeof *f);
        f->base.type = WH_FILE;
        f->base.refs = 1000000; // never destroyed
        f->fd = fd;
        f->path = strdup("CON");
        std_handles[fd] = win_handle_new(&f->base);
    }
    return std_handles[fd];
}

WAPI(kernel32, GetStdHandle, 1) {
    switch (ARGI(0)) {
    case -10: RET(std_handle(0));
    case -11: RET(std_handle(1));
    case -12: RET(std_handle(2));
    default: RET(WIN_INVALID_HANDLE);
    }
}
WAPI(kernel32, SetStdHandle, 2) { RET(1); }

static struct wfile *file_of(uint32_t h) { return (struct wfile *)win_handle_get(h, WH_FILE); }
int win_file_fd(uint32_t h) {
    struct wfile *f = file_of(h);
    return f ? f->fd : -1;
}

// CreateFile(name, access, share, sa, disposition, flags, template)
static uint32_t create_file(char *wpath, uint32_t access, uint32_t disp, uint32_t flags) {
    if (!wpath) {
        win_set_last_error(ERROR_INVALID_PARAMETER);
        return WIN_INVALID_HANDLE;
    }
    if (!strcasecmp(wpath, "CONOUT$") || !strcasecmp(wpath, "CONIN$")) {
        int fd = (wpath[3] | 0x20) == 'o' ? 1 : 0;
        free(wpath);
        return std_handle(fd);
    }
    char *path = win_host_path(wpath);
    int oflags = 0;
    bool w = (access & 0x40000000u) || (access & 0x10000000u); // GENERIC_WRITE / GENERIC_ALL
    bool rd = (access & 0x80000000u) || (access & 0x10000000u) || !w;
    oflags = w ? (rd ? O_RDWR : O_WRONLY) : O_RDONLY;
    switch (disp) {
    case 1: oflags |= O_CREAT | O_EXCL; break;  // CREATE_NEW
    case 2: oflags |= O_CREAT | O_TRUNC; break; // CREATE_ALWAYS
    case 3: break;                              // OPEN_EXISTING
    case 4: oflags |= O_CREAT; break;           // OPEN_ALWAYS
    case 5: oflags |= O_TRUNC; break;           // TRUNCATE_EXISTING
    }
    struct stat st;
    bool existed = stat(path, &st) == 0;
    if (existed && S_ISDIR(st.st_mode)) {
        // directory handles (FILE_FLAG_BACKUP_SEMANTICS): open read-only
        oflags = O_RDONLY;
    }
    int fd = open(path, oflags | O_CLOEXEC, 0644);
    if (fd < 0) {
        LOGD("win: CreateFile(%s -> %s) failed: %s", wpath, path, strerror(errno));
        win_set_last_error(errno == EEXIST ? ERROR_FILE_EXISTS : win_errno_to_error(errno));
        free(wpath);
        free(path);
        return WIN_INVALID_HANDLE;
    }
    LOGD("win: CreateFile(%s) = fd %d", wpath, fd);
    struct wfile *f = calloc(1, sizeof *f);
    f->base.type = WH_FILE;
    f->base.destroy = wfile_destroy;
    f->fd = fd;
    f->path = path;
    f->delete_on_close = (flags & 0x04000000u) != 0;
    free(wpath);
    win_set_last_error(existed && (disp == 2 || disp == 4) ? ERROR_ALREADY_EXISTS : 0);
    return win_handle_new(&f->base);
}
WAPI(kernel32, CreateFileA, 7) { RET(create_file(win_astr(ARG(0)), ARG(1), ARG(4), ARG(5))); }
WAPI(kernel32, CreateFileW, 7) { RET(create_file(win_wstr(ARG(0)), ARG(1), ARG(4), ARG(5))); }

// ReadFile(h, buf, n, *read, overlapped)
WAPI(kernel32, ReadFile, 5) {
    struct wfile *f = file_of(ARG(0));
    if (ARG(3)) gwrite32(ARG(3), 0);
    if (!f) {
        win_set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
    }
    uint32_t n = ARG(2), done = 0;
    while (done < n) {
        ssize_t k = read(f->fd, (uint8_t *)g2h(ARG(1)) + done, n - done);
        if (k < 0 && errno == EINTR) continue;
        if (k < 0) {
            win_set_last_error(win_errno_to_error(errno));
            RET(0);
        }
        if (k == 0) break;
        done += (uint32_t)k;
    }
    if (ARG(3)) gwrite32(ARG(3), done);
    RET(1);
}

WAPI(kernel32, WriteFile, 5) {
    struct wfile *f = file_of(ARG(0));
    if (ARG(3)) gwrite32(ARG(3), 0);
    if (!f) {
        win_set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
    }
    uint32_t n = ARG(2), done = 0;
    while (done < n) {
        ssize_t k = write(f->fd, (uint8_t *)g2h(ARG(1)) + done, n - done);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) {
            win_set_last_error(win_errno_to_error(errno));
            RET(0);
        }
        done += (uint32_t)k;
    }
    if (ARG(3)) gwrite32(ARG(3), done);
    RET(1);
}

// SetFilePointer(h, lo, *hi, method)
WAPI(kernel32, SetFilePointer, 4) {
    struct wfile *f = file_of(ARG(0));
    if (!f) {
        win_set_last_error(ERROR_INVALID_HANDLE);
        RET(0xffffffff);
    }
    int64_t off = ARG(2) ? (int64_t)((uint64_t)gread32(ARG(2)) << 32 | ARG(1)) : (int64_t)ARGI(1);
    off_t pos = lseek(f->fd, off, ARG(3) == 0 ? SEEK_SET : ARG(3) == 1 ? SEEK_CUR : SEEK_END);
    if (pos < 0) {
        win_set_last_error(ERROR_INVALID_PARAMETER);
        RET(0xffffffff);
    }
    if (ARG(2)) gwrite32(ARG(2), (uint32_t)((uint64_t)pos >> 32));
    win_set_last_error(0);
    RET((uint32_t)pos);
}

WAPI(kernel32, SetEndOfFile, 1) {
    struct wfile *f = file_of(ARG(0));
    if (!f) RET(0);
    off_t pos = lseek(f->fd, 0, SEEK_CUR);
    RET(ftruncate(f->fd, pos) == 0);
}

WAPI(kernel32, FlushFileBuffers, 1) {
    struct wfile *f = file_of(ARG(0));
    RET(f && (f->fd <= 2 || fsync(f->fd) == 0));
}

WAPI(kernel32, GetFileSize, 2) {
    struct wfile *f = file_of(ARG(0));
    struct stat st;
    if (!f || fstat(f->fd, &st)) RET(0xffffffff);
    if (ARG(1)) gwrite32(ARG(1), (uint32_t)((uint64_t)st.st_size >> 32));
    RET((uint32_t)st.st_size);
}

WAPI(kernel32, GetFileType, 1) {
    struct wfile *f = file_of(ARG(0));
    if (!f) RET(0);
    RET(f->fd <= 2 ? 2 : 1); // FILE_TYPE_CHAR / FILE_TYPE_DISK
}

// FILETIME: 100 ns since 1601
static uint64_t unix_to_filetime(time_t s, long ns) { return ((uint64_t)s + 11644473600ull) * 10000000ull + (uint64_t)ns / 100; }
static void put_ft(gaddr_t p, uint64_t ft) {
    if (!p) return;
    gwrite32(p, (uint32_t)ft);
    gwrite32(p + 4, (uint32_t)(ft >> 32));
}

static uint32_t attrs_of(const struct stat *st, const char *name) {
    uint32_t a = S_ISDIR(st->st_mode) ? 0x10 : 0x20; // DIRECTORY / ARCHIVE
    if (!(st->st_mode & S_IWUSR)) a |= 1;           // READONLY
    if (name && name[0] == '.' && strcmp(name, ".") && strcmp(name, "..")) a |= 2; // HIDDEN
    return a;
}

// GetFileInformationByHandle(h, BY_HANDLE_FILE_INFORMATION*)
WAPI(kernel32, GetFileInformationByHandle, 2) {
    struct wfile *f = file_of(ARG(0));
    struct stat st;
    if (!f || fstat(f->fd, &st)) RET(0);
    gaddr_t p = ARG(1);
    gwrite32(p, attrs_of(&st, NULL));
    put_ft(p + 4, unix_to_filetime(st.st_birthtimespec.tv_sec, st.st_birthtimespec.tv_nsec));
    put_ft(p + 12, unix_to_filetime(st.st_atimespec.tv_sec, st.st_atimespec.tv_nsec));
    put_ft(p + 20, unix_to_filetime(st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec));
    gwrite32(p + 28, (uint32_t)st.st_dev);
    gwrite32(p + 32, (uint32_t)((uint64_t)st.st_size >> 32));
    gwrite32(p + 36, (uint32_t)st.st_size);
    gwrite32(p + 40, (uint32_t)st.st_nlink);
    gwrite32(p + 44, (uint32_t)((uint64_t)st.st_ino >> 32));
    gwrite32(p + 48, (uint32_t)st.st_ino);
    RET(1);
}

WAPI(kernel32, GetFileTime, 4) {
    struct wfile *f = file_of(ARG(0));
    struct stat st;
    if (!f || fstat(f->fd, &st)) RET(0);
    put_ft(ARG(1), unix_to_filetime(st.st_birthtimespec.tv_sec, st.st_birthtimespec.tv_nsec));
    put_ft(ARG(2), unix_to_filetime(st.st_atimespec.tv_sec, st.st_atimespec.tv_nsec));
    put_ft(ARG(3), unix_to_filetime(st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec));
    RET(1);
}

WAPI(kernel32, SetFileTime, 4) {
    struct wfile *f = file_of(ARG(0));
    if (!f) RET(0);
    if (ARG(3)) {
        uint64_t ft = (uint64_t)gread32(ARG(3) + 4) << 32 | gread32(ARG(3));
        struct timespec ts[2];
        uint64_t s = ft / 10000000ull - 11644473600ull;
        ts[0].tv_sec = ts[1].tv_sec = (time_t)s;
        ts[0].tv_nsec = ts[1].tv_nsec = (long)(ft % 10000000ull) * 100;
        futimens(f->fd, ts);
    }
    RET(1);
}

WAPI(kernel32, LockFile, 5) { RET(1); }
WAPI(kernel32, UnlockFile, 5) { RET(1); }

// --- attributes, directories ------------------------------------------------------------------------------------
static uint32_t get_attrs(char *wpath) {
    char *p = win_host_path(wpath);
    struct stat st;
    uint32_t a = 0xffffffff;
    if (p && stat(p, &st) == 0) {
        const char *b = strrchr(p, '/');
        a = attrs_of(&st, b ? b + 1 : p);
    } else win_set_last_error(win_errno_to_error(errno));
    free(p);
    free(wpath);
    return a;
}
WAPI(kernel32, GetFileAttributesA, 1) { RET(get_attrs(win_astr(ARG(0)))); }
WAPI(kernel32, GetFileAttributesW, 1) { RET(get_attrs(win_wstr(ARG(0)))); }

static uint32_t set_attrs(char *wpath, uint32_t a) {
    char *p = win_host_path(wpath);
    struct stat st;
    uint32_t ok = 0;
    if (p && stat(p, &st) == 0) {
        mode_t m = st.st_mode & 07777;
        m = (a & 1) ? (m & ~(mode_t)0222) : (m | S_IWUSR);
        ok = chmod(p, m) == 0;
    }
    free(p);
    free(wpath);
    return ok;
}
WAPI(kernel32, SetFileAttributesA, 2) { RET(set_attrs(win_astr(ARG(0)), ARG(1))); }
WAPI(kernel32, SetFileAttributesW, 2) { RET(set_attrs(win_wstr(ARG(0)), ARG(1))); }

static uint32_t path_op(char *a, char *b, int op) {
    char *pa = win_host_path(a), *pb = b ? win_host_path(b) : NULL;
    int rc;
    switch (op) {
    case 0: rc = mkdir(pa, 0755); break;
    case 1: rc = rmdir(pa); break;
    case 2: rc = unlink(pa); break;
    default: rc = rename(pa, pb); break;
    }
    if (rc) win_set_last_error(errno == EEXIST ? ERROR_ALREADY_EXISTS : win_errno_to_error(errno));
    free(pa);
    free(pb);
    free(a);
    free(b);
    return rc == 0;
}
WAPI(kernel32, CreateDirectoryA, 2) { RET(path_op(win_astr(ARG(0)), NULL, 0)); }
WAPI(kernel32, CreateDirectoryW, 2) { RET(path_op(win_wstr(ARG(0)), NULL, 0)); }
WAPI(kernel32, RemoveDirectoryA, 1) { RET(path_op(win_astr(ARG(0)), NULL, 1)); }
WAPI(kernel32, RemoveDirectoryW, 1) { RET(path_op(win_wstr(ARG(0)), NULL, 1)); }
WAPI(kernel32, DeleteFileA, 1) { RET(path_op(win_astr(ARG(0)), NULL, 2)); }
WAPI(kernel32, DeleteFileW, 1) { RET(path_op(win_wstr(ARG(0)), NULL, 2)); }
WAPI(kernel32, MoveFileA, 2) { RET(path_op(win_astr(ARG(0)), win_astr(ARG(1)), 3)); }
WAPI(kernel32, MoveFileW, 2) { RET(path_op(win_wstr(ARG(0)), win_wstr(ARG(1)), 3)); }
WAPI(kernel32, MoveFileExA, 3) { RET(path_op(win_astr(ARG(0)), win_astr(ARG(1)), 3)); }
WAPI(kernel32, MoveFileExW, 3) { RET(path_op(win_wstr(ARG(0)), win_wstr(ARG(1)), 3)); }

static uint32_t copy_file(char *a, char *b, bool fail_if_exists) {
    char *pa = win_host_path(a), *pb = win_host_path(b);
    uint32_t ok = 0;
    int in = open(pa, O_RDONLY), out = -1;
    if (in >= 0) out = open(pb, O_WRONLY | O_CREAT | O_TRUNC | (fail_if_exists ? O_EXCL : 0), 0644);
    if (in >= 0 && out >= 0) {
        char buf[65536];
        ssize_t k;
        ok = 1;
        while ((k = read(in, buf, sizeof buf)) > 0)
            if (write(out, buf, (size_t)k) != k) ok = 0;
    } else win_set_last_error(win_errno_to_error(errno));
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    free(pa), free(pb), free(a), free(b);
    return ok;
}
WAPI(kernel32, CopyFileA, 3) { RET(copy_file(win_astr(ARG(0)), win_astr(ARG(1)), ARG(2))); }
WAPI(kernel32, CopyFileW, 3) { RET(copy_file(win_wstr(ARG(0)), win_wstr(ARG(1)), ARG(2))); }

// current directory (host cwd, reported as a Windows path)
static uint32_t get_cwd(gaddr_t buf, uint32_t cap, bool wide) {
    char host[PATH_MAX], w[PATH_MAX];
    if (!getcwd(host, sizeof host)) return 0;
    win_win_path(host, w, sizeof w);
    uint32_t need = wide ? win_wlen_utf8(w) : (uint32_t)strlen(w);
    if (cap <= need) return need + 1;
    return wide ? win_put_wstr(buf, cap, w) : win_put_astr(buf, cap, w);
}
WAPI(kernel32, GetCurrentDirectoryA, 2) { RET(get_cwd(ARG(1), ARG(0), false)); }
WAPI(kernel32, GetCurrentDirectoryW, 2) { RET(get_cwd(ARG(1), ARG(0), true)); }

static uint32_t set_cwd(char *w) {
    char *p = win_host_path(w);
    int rc = p ? chdir(p) : -1;
    if (rc) win_set_last_error(win_errno_to_error(errno));
    free(p);
    free(w);
    return rc == 0;
}
WAPI(kernel32, SetCurrentDirectoryA, 1) { RET(set_cwd(win_astr(ARG(0)))); }
WAPI(kernel32, SetCurrentDirectoryW, 1) { RET(set_cwd(win_wstr(ARG(0)))); }

// GetFullPathName(name, cap, buf, *filepart)
static uint32_t full_path(char *name, uint32_t cap, gaddr_t buf, gaddr_t filepart, bool wide) {
    char full[PATH_MAX * 2];
    if (!name) return 0;
    if (((name[0] | 0x20) >= 'a' && (name[0] | 0x20) <= 'z' && name[1] == ':') || (name[0] == '\\' && name[1] == '\\'))
        strlcpy(full, name, sizeof full);
    else {
        char host[PATH_MAX], cwd[PATH_MAX];
        if (!getcwd(host, sizeof host)) return 0;
        win_win_path(host, cwd, sizeof cwd);
        if (name[0] == '\\' || name[0] == '/') snprintf(full, sizeof full, "C:%s", name);
        else snprintf(full, sizeof full, "%s%s%s", cwd, cwd[strlen(cwd) - 1] == '\\' ? "" : "\\", name);
    }
    for (char *p = full; *p; p++)
        if (*p == '/') *p = '\\';
    // normalise "." and ".." components
    char out[PATH_MAX * 2];
    size_t n = 0;
    char *save = NULL;
    char *tok = strtok_r(full, "\\", &save);
    while (tok) {
        if (!strcmp(tok, ".")) {
        } else if (!strcmp(tok, "..")) {
            char *last = n > 3 ? strrchr(out, '\\') : NULL;
            if (last && last - out >= 2) n = (size_t)(last - out), out[n] = 0;
        } else {
            if (n) out[n++] = '\\';
            n += (size_t)snprintf(out + n, sizeof out - n, "%s", tok);
        }
        tok = strtok_r(NULL, "\\", &save);
    }
    out[n] = 0;
    if (n == 2) strlcat(out, "\\", sizeof out); // "C:" -> "C:\"
    free(name);
    uint32_t need = wide ? win_wlen_utf8(out) : (uint32_t)strlen(out);
    if (cap <= need) return need + 1;
    uint32_t k = wide ? win_put_wstr(buf, cap, out) : win_put_astr(buf, cap, out);
    if (filepart) {
        char *b = strrchr(out, '\\');
        uint32_t off = b ? (wide ? win_wlen_utf8(b + 1) : (uint32_t)strlen(b + 1)) : 0;
        gwrite32(filepart, buf + (k - off) * (wide ? 2 : 1));
    }
    return k;
}
WAPI(kernel32, GetFullPathNameA, 4) { RET(full_path(win_astr(ARG(0)), ARG(1), ARG(2), ARG(3), false)); }
WAPI(kernel32, GetFullPathNameW, 4) { RET(full_path(win_wstr(ARG(0)), ARG(1), ARG(2), ARG(3), true)); }

WAPI(kernel32, GetDriveTypeA, 1) { RET(3); } // DRIVE_FIXED
WAPI(kernel32, GetDriveTypeW, 1) { RET(3); }
WAPI(kernel32, GetLogicalDrives, 0) { RET(1u << 2); } // C:
// GetVolumeInformation(root, name, name size, *serial, *max component length, *flags, fs name, fs name size)
WAPI(kernel32, GetVolumeInformationA, 8) {
    if (ARG(1) && ARG(2)) gwrite8(ARG(1), 0);
    if (ARG(3)) gwrite32(ARG(3), 0x4e455244);
    if (ARG(4)) gwrite32(ARG(4), 255);
    if (ARG(5)) gwrite32(ARG(5), 0x3); // case sensitive search, case preserved names
    if (ARG(6) && ARG(7) >= 5) memcpy(g2h(ARG(6)), "NTFS", 5);
    RET(1);
}

// GetDiskFreeSpace(root, *sectorsPerCluster, *bytesPerSector, *freeClusters, *totalClusters)
static uint32_t disk_free(gaddr_t spc, gaddr_t bps, gaddr_t fc, gaddr_t tc) {
    struct statvfs v;
    uint64_t freeb = 1ull << 31, total = 1ull << 32;
    if (statvfs(win_game_root(), &v) == 0) freeb = (uint64_t)v.f_bavail * v.f_frsize, total = (uint64_t)v.f_blocks * v.f_frsize;
    // old APIs: cap at 2 GB like Windows 9x did for compatibility
    if (freeb > 0x7fff8000ull) freeb = 0x7fff8000ull;
    if (total > 0x7fff8000ull) total = 0x7fff8000ull;
    if (spc) gwrite32(spc, 8);
    if (bps) gwrite32(bps, 512);
    if (fc) gwrite32(fc, (uint32_t)(freeb / 4096));
    if (tc) gwrite32(tc, (uint32_t)(total / 4096));
    return 1;
}
WAPI(kernel32, GetDiskFreeSpaceA, 5) { RET(disk_free(ARG(1), ARG(2), ARG(3), ARG(4))); }
WAPI(kernel32, GetDiskFreeSpaceW, 5) { RET(disk_free(ARG(1), ARG(2), ARG(3), ARG(4))); }

// --- FindFirstFile / FindNextFile -----------------------------------------------------------------------------------
struct wfind {
    struct win_object base;
    DIR *dir;
    char *dirpath;
    char *pattern;
};

static void wfind_destroy(struct win_object *o) {
    struct wfind *f = (struct wfind *)o;
    if (f->dir) closedir(f->dir);
    free(f->dirpath);
    free(f->pattern);
    free(f);
}

// Windows wildcard match: '*' and '?', case-insensitive; "*.*" matches names without a dot too.
static bool wild_match(const char *pat, const char *name) {
    if (!strcmp(pat, "*.*") || !strcmp(pat, "*")) return true;
    return fnmatch(pat, name, FNM_CASEFOLD) == 0;
}

// WIN32_FIND_DATA: attrs, 3 FILETIMEs, sizeHigh, sizeLow, res0, res1, cFileName[260], cAlternateFileName[14]
static void fill_find_data(gaddr_t p, const char *dir, const char *name, bool wide) {
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    struct stat st;
    memset(g2h(p), 0, wide ? 592 : 320);
    if (stat(path, &st) == 0) {
        gwrite32(p, attrs_of(&st, name));
        put_ft(p + 4, unix_to_filetime(st.st_birthtimespec.tv_sec, st.st_birthtimespec.tv_nsec));
        put_ft(p + 12, unix_to_filetime(st.st_atimespec.tv_sec, st.st_atimespec.tv_nsec));
        put_ft(p + 20, unix_to_filetime(st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec));
        gwrite32(p + 28, (uint32_t)((uint64_t)st.st_size >> 32));
        gwrite32(p + 32, (uint32_t)st.st_size);
    }
    if (wide) win_put_wstr(p + 44, 260, name);
    else win_put_astr(p + 44, 260, name);
}

static bool find_next(struct wfind *f, gaddr_t data, bool wide) {
    struct dirent *e;
    while ((e = readdir(f->dir)))
        if (wild_match(f->pattern, e->d_name)) {
            fill_find_data(data, f->dirpath, e->d_name, wide);
            return true;
        }
    return false;
}

static uint32_t find_first(char *wpat, gaddr_t data, bool wide) {
    if (!wpat) return WIN_INVALID_HANDLE;
    char *hp = win_host_path(wpat);
    free(wpat);
    // the host path's last component is the pattern; fix the directory part's case
    char *slash = strrchr(hp, '/');
    struct wfind *f = calloc(1, sizeof *f);
    f->base.type = WH_FIND;
    f->base.destroy = wfind_destroy;
    if (slash) {
        *slash = 0;
        f->dirpath = strdup(*hp ? hp : "/");
        f->pattern = strdup(slash + 1);
    } else {
        f->dirpath = strdup(".");
        f->pattern = strdup(hp);
    }
    free(hp);
    f->dir = opendir(f->dirpath);
    if (!f->dir || !find_next(f, data, wide)) {
        win_set_last_error(f->dir ? ERROR_FILE_NOT_FOUND : ERROR_PATH_NOT_FOUND);
        wfind_destroy(&f->base);
        return WIN_INVALID_HANDLE;
    }
    return win_handle_new(&f->base);
}
WAPI(kernel32, FindFirstFileA, 2) { RET(find_first(win_astr(ARG(0)), ARG(1), false)); }
WAPI(kernel32, FindFirstFileW, 2) { RET(find_first(win_wstr(ARG(0)), ARG(1), true)); }
// FindFirstFileEx(name, info level, data, search op, filter, flags): as FindFirstFile
WAPI(kernel32, FindFirstFileExA, 6) { RET(find_first(win_astr(ARG(0)), ARG(2), false)); }
WAPI(kernel32, FindFirstFileExW, 6) { RET(find_first(win_wstr(ARG(0)), ARG(2), true)); }

static uint32_t find_next_h(uint32_t h, gaddr_t data, bool wide) {
    struct wfind *f = (struct wfind *)win_handle_get(h, WH_FIND);
    if (!f) {
        win_set_last_error(ERROR_INVALID_HANDLE);
        return 0;
    }
    if (find_next(f, data, wide)) return 1;
    win_set_last_error(ERROR_NO_MORE_FILES);
    return 0;
}
WAPI(kernel32, FindNextFileA, 2) { RET(find_next_h(ARG(0), ARG(1), false)); }
WAPI(kernel32, FindNextFileW, 2) { RET(find_next_h(ARG(0), ARG(1), true)); }
WAPI(kernel32, FindClose, 1) { RET(win_handle_close(ARG(0))); }

// --- pipes / console (not used by the games in a meaningful way) --------------------------------------------------
WAPI(kernel32, CreatePipe, 4) {
    win_set_last_error(ERROR_NOT_SUPPORTED);
    RET(0);
}
WAPI(kernel32, PeekNamedPipe, 6) { RET(0); }
WAPI(kernel32, GetConsoleMode, 2) { RET(0); }
WAPI(kernel32, SetConsoleMode, 2) { RET(0); }
WAPI(kernel32, SetConsoleCtrlHandler, 2) { RET(1); }
WAPI(kernel32, GetNumberOfConsoleInputEvents, 2) {
    if (ARG(1)) gwrite32(ARG(1), 0);
    RET(1);
}
WAPI(kernel32, PeekConsoleInputA, 4) {
    if (ARG(3)) gwrite32(ARG(3), 0);
    RET(1);
}
WAPI(kernel32, ReadConsoleInputA, 4) {
    if (ARG(3)) gwrite32(ARG(3), 0);
    RET(0);
}
WAPI(kernel32, ReadConsoleA, 5) {
    if (ARG(3)) gwrite32(ARG(3), 0);
    RET(0);
}
WAPI(kernel32, WriteConsoleA, 5) {
    fwrite(g2h(ARG(1)), 1, ARG(2), stdout);
    if (ARG(3)) gwrite32(ARG(3), ARG(2));
    RET(1);
}
WAPI(kernel32, WriteConsoleW, 5) {
    char *s = malloc(ARG(2) * 3 + 1);
    (void)s;
    free(s);
    if (ARG(3)) gwrite32(ARG(3), ARG(2));
    RET(1);
}
WAPI(kernel32, SetHandleCount, 1) { RET(ARG(0)); }
