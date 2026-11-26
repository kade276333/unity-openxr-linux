/* unity-openxr-linux working-directory guard (LD_PRELOAD in the editor).
 *
 * Unity resolves its own relative paths ("Assets/...", "Temp/...") against the process working directory.
 * If anything in the editor process moves it, an asset refresh scans the wrong folder: it leaves stray
 * Temp/ADB-Refresh* dirs inside Assets/ and can drop every folder but Assets/XR from the asset database
 * (XR settings code recreates that one), or crash mid-write ("Failed to create temporary cache directory").
 *
 * Traced on 2026-11-21: in normal operation the main editor process calls chdir exactly once, to the
 * project root at launch. Every other chdir is in forked children before exec. So once the main editor
 * process is in its project root, any further chdir/fchdir away from it is refused (EACCES) and logged
 * with a backtrace to $UOX_CWD_LOG. Children and other processes are passed through untouched.
 *
 * Env (set by unity-wrapper.sh): UOX_EDITOR_PID, UOX_CWD_PROJECT, UOX_CWD_LOG.
 * UOX_CWD_GUARD=0 keeps logging but stops refusing. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---- Async-signal-safe hooks outside the editor (added 2026-11-25) ----
 * Every process Unity starts inherits LD_PRELOAD, so these hooks also run in its children. Chromium/Electron
 * (VS Code) calls chdir inside a raw clone() child of its zygote, where only plain syscalls are safe. The old hooks
 * did a lazy dlsym() and atoi(getenv()) on every call there, and VS Code died at startup with
 * "zygote_host_impl_linux.cc:221 Check failed: Invalid argument". So the editor pid and every real function
 * are resolved once in a constructor (normal context, before main), and outside the editor a hook only compares
 * a static int with getpid() and calls the pre-resolved function. Do not add libc calls before the
 * is_main_editor() check of a hook. */
static int editor_pid;
static int (*pre_chdir)(const char *);
static int (*pre_fchdir)(int);
static int (*pre_mkdir)(const char *, mode_t);
static int (*pre_mkdirat)(int, const char *, mode_t);
static long (*pre_syscall)(long, ...);

__attribute__((constructor(101))) static void resolve_hooks(void) {
    pre_chdir = (int (*)(const char *))dlsym(RTLD_NEXT, "chdir");
    pre_fchdir = (int (*)(int))dlsym(RTLD_NEXT, "fchdir");
    pre_mkdir = (int (*)(const char *, mode_t))dlsym(RTLD_NEXT, "mkdir");
    pre_mkdirat = (int (*)(int, const char *, mode_t))dlsym(RTLD_NEXT, "mkdirat");
    pre_syscall = (long (*)(long, ...))dlsym(RTLD_NEXT, "syscall");
    const char *s = getenv("UOX_EDITOR_PID");
    editor_pid = s ? atoi(s) : 0;
}

static int is_main_editor(void) {
    return editor_pid > 0 && editor_pid == (int)getpid();
}

static void log_event(const char *verdict, const char *what, const char *arg, const char *target,
                      void *ra, int rc, int with_backtrace) {
    const char *path = getenv("UOX_CWD_LOG");
    if (!path) return;
    int saved = errno;
    Dl_info di = {0};
    int ok = ra && dladdr(ra, &di);
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, "?");
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    char ts[32];
    strftime(ts, sizeof ts, "%F %T", &tm);
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (fd >= 0) {
        dprintf(fd, "%s pid=%d tid=%d %s %s(%s) target=%s rc=%d cwd-now=%s caller=%s!%s\n", ts, (int)getpid(),
                (int)gettid(), verdict, what, arg, target, rc, cwd, ok && di.dli_fname ? di.dli_fname : "?",
                ok && di.dli_sname ? di.dli_sname : "?");
        if (with_backtrace) {
            void *frames[40];
            int nf = backtrace(frames, 40);
            for (int i = 1; i < nf; i++) {
                Dl_info fi = {0};
                if (dladdr(frames[i], &fi) && fi.dli_fname)
                    dprintf(fd, "    #%d %s!%s+0x%lx\n", i, fi.dli_fname, fi.dli_sname ? fi.dli_sname : "?",
                            (unsigned long)((char *)frames[i] - (char *)(fi.dli_saddr ? fi.dli_saddr : fi.dli_fbase)));
                else
                    dprintf(fd, "    #%d %p\n", i, frames[i]);
            }
        }
        close(fd);
    }
    errno = saved;
}

/* 1 = refuse: main editor, currently in the project root, and the target is somewhere else. */
static int should_refuse(const char *target) {
    const char *proj = getenv("UOX_CWD_PROJECT");
    if (!proj || !*proj) return 0;
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd) || strcmp(cwd, proj) != 0) return 0; /* not pinned yet (startup) */
    return !target || strcmp(target, proj) != 0;
}

static int guard_on(void) {
    const char *g = getenv("UOX_CWD_GUARD");
    return !(g && strcmp(g, "0") == 0);
}

/* ---- Children sharing the editor's cwd (added 2026-11-22, evening) ----
 * The watchdog caught 9 drifts in the first minute after a launch, with no chdir/fchdir/syscall hook firing in the
 * editor itself. Children of the editor call chdir right after being created (process launcher), and a child
 * created with CLONE_FS shares the editor's fs_struct: its chdir moves the editor too, and the hooks skipped it
 * because its pid differs. kcmp(KCMP_FS) tells whether this task shares the editor's fs; if so, log it and
 * unshare(CLONE_FS) before the chdir so the child only moves itself. Only syscalls are used here (vfork children). */
#include <sched.h>
#include <linux/kcmp.h>
#include <sys/syscall.h>
static int shares_editor_fs(void) {
    int ed = editor_pid;
    if (ed <= 0 || ed == (int)getpid()) return 0;
    return syscall(SYS_kcmp, (pid_t)getpid(), (pid_t)ed, KCMP_FS, 0, 0) == 0;
}
static void detach_from_editor_fs(const char *what, const char *arg, void *ra) {
    if (!shares_editor_fs()) return;
    int fixed = guard_on() && unshare(CLONE_FS) == 0;
    log_event(fixed ? "SHARED-FS(unshared)" : "SHARED-FS(guard off)", what, arg, "child of editor", ra, 0, 0);
}

int chdir(const char *p) {
    static int (*real)(const char *);
    if (!real) real = pre_chdir ? pre_chdir : (int (*)(const char *))dlsym(RTLD_NEXT, "chdir");
    if (!is_main_editor()) {
        detach_from_editor_fs("chdir", p ? p : "(null)", __builtin_return_address(0));
        return real(p);
    }

    char target[PATH_MAX];
    const char *resolved = p && realpath(p, target) ? target : NULL;
    void *ra = __builtin_return_address(0);
    if (should_refuse(resolved)) {
        int refuse = guard_on();
        log_event(refuse ? "REFUSED" : "ALLOWED(guard off)", "chdir", p ? p : "(null)",
                  resolved ? resolved : "?", ra, refuse ? -1 : 0, 1);
        if (refuse) {
            errno = EACCES;
            return -1;
        }
        return real(p);
    }
    int rc = real(p);
    log_event("ok", "chdir", p ? p : "(null)", resolved ? resolved : "?", ra, rc, 0);
    return rc;
}

/* Stray Temp/ADB-Refresh* guard (added 2026-11-22).
 * On 2026-11-21 20:55, with the chdir guard active and no chdir logged in the editor, ADB-Refresh dirs were
 * still created inside Assets/Font/static and Assets/TextMesh Pro/Fonts. The asset DB's folder child lists
 * lost entries in that period (Assets/Scenes lost Main, Assets/XR lost Loaders), which hid them from
 * AssetDatabase.FindAssets. So something resolves "Temp/..." against the wrong base without chdir: a dirfd
 * (mkdirat), a raw-syscall cwd change, or a path Unity builds itself.
 * Every mkdir/mkdirat in the main editor whose resolved path has a "Temp/ADB-Refresh" component outside
 * <project>/Temp is logged as STRAY with a backtrace, the cwd, and the dirfd target, then redirected to
 * <project>/Temp/... . If the cwd itself has drifted, it is logged as DRIFT and put back to the project root. */
static const char *project_root(void) {
    const char *p = getenv("UOX_CWD_PROJECT");
    return p && *p ? p : NULL;
}

static void fix_drift(void *ra) {
    const char *proj = project_root();
    if (!proj) return;
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof cwd) && strcmp(cwd, proj) == 0) return;
    static int (*real_chdir)(const char *);
    if (!real_chdir) real_chdir = (int (*)(const char *))dlsym(RTLD_NEXT, "chdir");
    log_event("DRIFT", "cwd", cwd, proj, ra, 0, 1);
    if (guard_on()) real_chdir(proj);
}

/* Resolve (dirfd, path) to an absolute path in out. Returns 0 on success. */
static int resolve_at(int dirfd, const char *path, char *out, size_t outsz, char *base, size_t basesz) {
    if (!path) return -1;
    if (path[0] == '/') {
        snprintf(base, basesz, "/");
        snprintf(out, outsz, "%s", path);
        return 0;
    }
    if (dirfd == AT_FDCWD) {
        if (!getcwd(base, basesz)) return -1;
    } else {
        char link[64];
        snprintf(link, sizeof link, "/proc/self/fd/%d", dirfd);
        ssize_t n = readlink(link, base, basesz - 1);
        if (n <= 0) return -1;
        base[n] = 0;
    }
    snprintf(out, outsz, "%s/%s", base, path);
    return 0;
}

/* If abs has a Temp/ADB-Refresh component outside <project>/Temp, write the redirected path to fixed. */
static int stray_temp(const char *abs, char *fixed, size_t fixedsz) {
    const char *proj = project_root();
    if (!proj) return 0;
    const char *hit = strstr(abs, "/Temp/ADB-Refresh");
    if (!hit) return 0;
    size_t plen = strlen(proj);
    if ((size_t)(hit - abs) == plen && strncmp(abs, proj, plen) == 0) return 0; /* already <project>/Temp */
    snprintf(fixed, fixedsz, "%s%s", proj, hit);
    return 1;
}

static int guarded_mkdirat(int dirfd, const char *path, mode_t mode, void *ra, const char *what,
                           int (*real_at)(int, const char *, mode_t), int (*real_mk)(const char *, mode_t)) {
    if (path && path[0] != '/' && dirfd == AT_FDCWD) fix_drift(ra);
    char abs[PATH_MAX * 2], base[PATH_MAX], fixed[PATH_MAX * 2];
    if (resolve_at(dirfd, path, abs, sizeof abs, base, sizeof base) == 0 && stray_temp(abs, fixed, sizeof fixed)) {
        char arg[PATH_MAX + 64];
        snprintf(arg, sizeof arg, "%s base=%s", path, base);
        int redirect = guard_on();
        log_event(redirect ? "STRAY(redirected)" : "STRAY(guard off)", what, arg, redirect ? fixed : abs, ra, 0, 1);
        if (redirect) return real_mk ? real_mk(fixed, mode) : real_at(AT_FDCWD, fixed, mode);
    }
    return real_mk ? real_mk(path, mode) : real_at(dirfd, path, mode);
}

int mkdir(const char *path, mode_t mode) {
    static int (*real)(const char *, mode_t);
    if (!real) real = pre_mkdir ? pre_mkdir : (int (*)(const char *, mode_t))dlsym(RTLD_NEXT, "mkdir");
    if (!is_main_editor()) return real(path, mode);
    return guarded_mkdirat(AT_FDCWD, path, mode, __builtin_return_address(0), "mkdir", NULL, real);
}

int mkdirat(int dirfd, const char *path, mode_t mode) {
    static int (*real)(int, const char *, mode_t);
    if (!real) real = pre_mkdirat ? pre_mkdirat : (int (*)(int, const char *, mode_t))dlsym(RTLD_NEXT, "mkdirat");
    if (!is_main_editor()) return real(dirfd, path, mode);
    return guarded_mkdirat(dirfd, path, mode, __builtin_return_address(0), "mkdirat", real, NULL);
}

int fchdir(int fd) {
    static int (*real)(int);
    if (!real) real = pre_fchdir ? pre_fchdir : (int (*)(int))dlsym(RTLD_NEXT, "fchdir");
    if (!is_main_editor()) {
        detach_from_editor_fs("fchdir", "fd", __builtin_return_address(0));
        return real(fd);
    }

    char link[64], target[PATH_MAX], arg[32];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, target, sizeof target - 1);
    target[n > 0 ? n : 0] = 0;
    snprintf(arg, sizeof arg, "fd %d", fd);
    void *ra = __builtin_return_address(0);
    if (should_refuse(n > 0 ? target : NULL)) {
        int refuse = guard_on();
        log_event(refuse ? "REFUSED" : "ALLOWED(guard off)", "fchdir", arg, n > 0 ? target : "?", ra,
                  refuse ? -1 : 0, 1);
        if (refuse) {
            errno = EACCES;
            return -1;
        }
        return real(fd);
    }
    int rc = real(fd);
    log_event("ok", "fchdir", arg, n > 0 ? target : "?", ra, rc, 0);
    return rc;
}

/* ---- Raw-syscall chdir + cwd watchdog (added 2026-11-22, evening) ----
 * On 2026-11-22 ~19:3x the editor died with Unity's own "working directory was changed ... to
 * Assets/__PortalBakeTemp" (a folder AssetDatabase.CreateFolder had just made), and cwd.log had NO chdir/fchdir
 * entry for it. Unity.uox-real and libmonobdwgc both import syscall(), so a syscall(SYS_chdir/SYS_fchdir) skips
 * the libc hooks above. Hook syscall() for those numbers (same refuse/log rules), and run a watchdog thread that
 * notices any other drift within a few ms, logs which threads were busy in the kernel at that moment
 * (/proc/self/task/<tid>/comm + syscall), and puts the cwd back. UOX_CWD_WATCHDOG=0 disables the thread. */
#include <pthread.h>
#include <stdarg.h>
#include <sys/syscall.h>
#include <dirent.h>

long syscall(long n, ...) {
    static long (*real)(long, ...);
    if (!real) real = pre_syscall ? pre_syscall : (long (*)(long, ...))dlsym(RTLD_NEXT, "syscall");
    va_list ap;
    va_start(ap, n);
    long a0 = va_arg(ap, long), a1 = va_arg(ap, long), a2 = va_arg(ap, long);
    long a3 = va_arg(ap, long), a4 = va_arg(ap, long), a5 = va_arg(ap, long);
    va_end(ap);
    if ((n == SYS_chdir || n == SYS_fchdir) && !is_main_editor())
        detach_from_editor_fs(n == SYS_chdir ? "syscall(SYS_chdir)" : "syscall(SYS_fchdir)", "raw",
                              __builtin_return_address(0));
    if ((n == SYS_chdir || n == SYS_fchdir) && is_main_editor()) {
        char target[PATH_MAX];
        const char *resolved = NULL;
        char arg[64];
        if (n == SYS_chdir) {
            resolved = a0 && realpath((const char *)a0, target) ? target : NULL;
            snprintf(arg, sizeof arg, "%.60s", a0 ? (const char *)a0 : "(null)");
        } else {
            char link[64];
            snprintf(link, sizeof link, "/proc/self/fd/%d", (int)a0);
            ssize_t k = readlink(link, target, sizeof target - 1);
            if (k > 0) { target[k] = 0; resolved = target; }
            snprintf(arg, sizeof arg, "fd %d", (int)a0);
        }
        void *ra = __builtin_return_address(0);
        const char *what = n == SYS_chdir ? "syscall(SYS_chdir)" : "syscall(SYS_fchdir)";
        if (should_refuse(resolved)) {
            int refuse = guard_on();
            log_event(refuse ? "REFUSED" : "ALLOWED(guard off)", what, arg, resolved ? resolved : "?", ra,
                      refuse ? -1 : 0, 1);
            if (refuse) {
                errno = EACCES;
                return -1;
            }
        } else {
            log_event("ok", what, arg, resolved ? resolved : "?", ra, 0, 1);
        }
    }
    return real(n, a0, a1, a2, a3, a4, a5);
}

static void log_threads(void) {
    const char *path = getenv("UOX_CWD_LOG");
    if (!path) return;
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return;
    DIR *d = opendir("/proc/self/task");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            char p[96], comm[64] = "?", sc[160] = "?";
            snprintf(p, sizeof p, "/proc/self/task/%s/comm", e->d_name);
            int f = open(p, O_RDONLY | O_CLOEXEC);
            if (f >= 0) { ssize_t k = read(f, comm, sizeof comm - 1); comm[k > 0 ? k : 0] = 0; close(f); }
            snprintf(p, sizeof p, "/proc/self/task/%s/syscall", e->d_name);
            f = open(p, O_RDONLY | O_CLOEXEC);
            if (f >= 0) { ssize_t k = read(f, sc, sizeof sc - 1); sc[k > 0 ? k : 0] = 0; close(f); }
            char *nl = strchr(comm, '\n'); if (nl) *nl = 0;
            nl = strchr(sc, '\n'); if (nl) *nl = 0;
            /* "running" = not blocked in a syscall; otherwise the first number is the syscall nr */
            if (strncmp(sc, "running", 7) == 0 || (strncmp(sc, "202 ", 4) != 0 && strncmp(sc, "7 ", 2) != 0 &&
                                                    strncmp(sc, "232 ", 4) != 0 && strncmp(sc, "281 ", 4) != 0 &&
                                                    strncmp(sc, "23 ", 3) != 0 && strncmp(sc, "230 ", 4) != 0))
                dprintf(fd, "    thread %s [%s] syscall=%s\n", e->d_name, comm, sc);
        }
        closedir(d);
    }
    close(fd);
}

static void *cwd_watchdog(void *arg) {
    (void)arg;
    const char *proj = project_root();
    if (!proj) return NULL;
    static int (*real_chdir)(const char *);
    real_chdir = (int (*)(const char *))dlsym(RTLD_NEXT, "chdir");
    int pinned = 0;
    struct timespec ts = {0, 2 * 1000 * 1000}; /* 2 ms */
    char cwd[PATH_MAX];
    for (;;) {
        nanosleep(&ts, NULL);
        if (!getcwd(cwd, sizeof cwd)) continue;
        if (strcmp(cwd, proj) == 0) { pinned = 1; continue; }
        if (!pinned) continue; /* startup: not in the project yet */
        log_event("DRIFT(watchdog)", "cwd", cwd, proj, NULL, 0, 0);
        log_threads();
        if (guard_on()) real_chdir(proj);
    }
    return NULL;
}

__attribute__((constructor)) static void start_watchdog(void) {
    if (!is_main_editor()) return;
    const char *w = getenv("UOX_CWD_WATCHDOG");
    if (w && strcmp(w, "0") == 0) return;
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &at, cwd_watchdog, NULL) == 0) pthread_setname_np(t, "uox-cwd-watch");
    pthread_attr_destroy(&at);
}
