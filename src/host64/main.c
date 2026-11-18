// dxhost64: runs a 64-bit x86_64 macOS game (Mankind Divided) natively on
// arm64 with dxcpu's x86_64 core.
//
//   dxhost64 "<path>/Deus Ex Mankind Divided.app" [game args]
//
// The process re-executes itself from inside the bundle (Contents/MacOS) so
// that the main bundle (NSBundle, CFBundle) is the game's.
#include "x64.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int g_argc;
char **g_argv, **g_envp;
extern char **environ;

static char *bundle_executable(const char *app) {
    char plist[2048];
    snprintf(plist, sizeof plist, "%s/Contents/Info.plist", app);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)plist, strlen(plist), false);
    CFReadStreamRef rs = CFReadStreamCreateWithFile(NULL, url);
    CFRelease(url);
    if (!rs || !CFReadStreamOpen(rs))
        return NULL;
    CFPropertyListRef pl = CFPropertyListCreateWithStream(NULL, rs, 0, kCFPropertyListImmutable, NULL, NULL);
    CFReadStreamClose(rs);
    CFRelease(rs);
    if (!pl)
        return NULL;
    CFStringRef s = CFDictionaryGetValue(pl, CFSTR("CFBundleExecutable"));
    char buf[512];
    if (!s || !CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8))
        return NULL;
    CFRelease(pl);
    return strdup(buf);
}

int main(int argc, char **argv) {
    char self[PATH_MAX], real_self[PATH_MAX];
    uint32_t sz = sizeof self;
    _NSGetExecutablePath(self, &sz);
    realpath(self, real_self);

    const char *app = argc > 1 ? argv[1] : getenv("DX64_APP");
    if (!app) {
        fprintf(stderr, "usage: %s <Game.app> [args]\n", argv[0]);
        return 1;
    }
    char app_real[PATH_MAX];
    if (!realpath(app, app_real)) {
        perror(app);
        return 1;
    }

    // Relaunch from inside the bundle so that the main bundle is the game's.
    char inside[PATH_MAX];
    snprintf(inside, sizeof inside, "%s/Contents/MacOS/dxhost64", app_real);
    if (strcmp(real_self, inside)) {
        if (!getenv("DX64_LIBDIR")) {
            char libdir[PATH_MAX];
            snprintf(libdir, sizeof libdir, "%s", real_self);
            *strrchr(libdir, '/') = 0;
            strncat(libdir, "/../guest64/lib", sizeof libdir - strlen(libdir) - 1);
            char r[PATH_MAX];
            if (realpath(libdir, r))
                setenv("DX64_LIBDIR", r, 1);
        }
        unlink(inside);
        if (link(real_self, inside)) {
            char cmd[3 * PATH_MAX];
            snprintf(cmd, sizeof cmd, "cp '%s' '%s'", real_self, inside);
            if (system(cmd)) {
                perror("copy into bundle");
                return 1;
            }
        }
        argv[1] = app_real;
        execv(inside, argv);
        perror("execv");
        return 1;
    }

    const char *libdir = getenv("DX64_LIBDIR");
    if (!libdir) {
        fprintf(stderr, "dxhost64: DX64_LIBDIR (build/guest64/lib) not set\n");
        return 1;
    }
    snprintf(g_guest_libdir, sizeof g_guest_libdir, "%s", libdir);
    snprintf(g_app_dir, sizeof g_app_dir, "%s/Contents", app_real);
    char *exe = bundle_executable(app_real);
    if (!exe) {
        fprintf(stderr, "dxhost64: no CFBundleExecutable in %s\n", app_real);
        return 1;
    }
    snprintf(g_exe_path, sizeof g_exe_path, "%s/MacOS/%s", g_app_dir, exe);

    // Guest argv: the game's executable path, then the remaining arguments.
    g_argc = argc - 1;
    g_argv = calloc(argc + 1, sizeof(char *));
    g_argv[0] = g_exe_path;
    for (int i = 2; i < argc; i++)
        g_argv[i - 1] = argv[i];
    g_envp = environ;

    bridge_init();
    struct img64 *main_img = img_load(g_exe_path);
    if (!main_img)
        return 1;
    // Guest builds of libc++/libc++abi/libunwind stand in for the system ones.
    struct img64 *sys[3] = {
        img_open_guest("/usr/lib/system/libunwind.dylib"),
        img_open_guest("/usr/lib/libc++abi.dylib"),
        img_open_guest("/usr/lib/libc++.1.dylib"),
    };
    for (int i = 0; i < 3; i++)
        if (!sys[i]) {
            fprintf(stderr, "dxhost64: guest runtime libraries missing in %s (tools/build_guest_libcxx64.sh)\n",
                    g_guest_libdir);
            return 1;
        }
    img_link(main_img);
    img_weak_bind_all();
    if (getenv("DX64_WATCH"))
        dxcpu64_set_watch(main_img->base + strtoull(getenv("DX64_WATCH"), NULL, 16));
    dlog("dxhost64: %d images linked\n", g_nimgs);
    if (getenv("DX64_LINK_ONLY"))
        return 0;

    for (int i = 0; i < 3; i++)
        img_run_initializers(sys[i]);
    img_run_initializers(main_img);

    dlog("dxhost64: entering main at %#llx\n", (unsigned long long)main_img->entry);
    static const char *apple[] = {"executable_path=", NULL};
    uint64_t args[4] = {(uint64_t)g_argc, (uint64_t)g_argv, (uint64_t)g_envp, (uint64_t)apple};
    uint64_t r = guest_call(main_img->entry, 4, args);
    dlog("dxhost64: main returned %d\n", (int)r);
    exit((int)r);
}
