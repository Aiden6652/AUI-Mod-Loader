// BepInEx6-iOS — native MonoVM host (iOS arm64, debug JIT)
//
// Native runtime infrastructure (JIT capability, CS_HARD clearing, mach/BSD
// crash forensics, SIGBUS JIT-page self-heal, MAP_JIT write-route smoke test,
// stdio capture, dllmaps) is ported from the on-device verified AUI-Mod-Loader
// src/mono_host/nebula_mono_host.c (clone to local copy, strip Nebula-specific
// game/time-slot/blob/cctor logic, keep the generic iOS MonoVM runtime).
//
// Boot chain (source-level iOS native port of BepInEx 6, no compatibility layer):
//   injected libBepInEx6IOS.dylib
//     -> constructor: R193 trace + R160 PT_TRACE_ME (clear CS_HARD) + async main queue
//     -> wait for debug JIT (CS_DEBUGGED / P_TRACED)
//     -> MAP_JIT write-route smoke test (E/F/G/A/B/C/D)
//     -> MonoVM embedded in this dylib (self-built patched dotnet/runtime v8.0.32)
//     -> Dobby iOS execute-only flip linked in (vm_read + anonymous page + vm_write), no brk
//     -> mono_dllmap_insert for dobby / libSystem.* / GameAssembly -> UnityFramework
//     -> mono_jit_init_version + chained crash handlers + mach exception ports
//     -> load BepInEx/core/BepInEx.Unity.IL2CPP.dll
//     -> invoke BepInEx.Unity.IL2CPP.IOSDoorstop.Start()
//     -> upstream BepInEx 6 chain runs on iOS with PC mods unchanged
//
// Build: ios-host/build-ios.sh (iPhoneOS arm64)

#define _GNU_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <limits.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/proc.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <mach/mach.h>
#include <mach/mach_error.h>
#include <mach/vm_region.h>
#include <mach/vm_map.h>
#include <mach/vm_statistics.h>
#include <mach/thread_act.h>
#include <mach/thread_status.h>
#ifdef __arm64__
#include <mach/arm/thread_status.h>
/* iOS SDK 的 <ucontext.h> 是 XOPEN 弃用接口, 要求 _XOPEN_SOURCE;
   <sys/ucontext.h> 直接暴露 Darwin arm64 的 ucontext_t/uc_mcontext.__ss,
   与 AUI-Mod-Loader 真机验证一致的写法。 */
#include <sys/ucontext.h>
#endif
#include <mach-o/dyld.h>
#include <dispatch/dispatch.h>
#include <CoreFoundation/CoreFoundation.h>
#include <os/log.h>
#include <signal.h>
#include <setjmp.h>
#include <libkern/OSCacheControl.h>

// iOS SDK does not expose <sys/codesign.h> or ptrace; libSystem exports both.
extern int csops(int pid, unsigned int ops, void *useraddr, unsigned long usersize);
extern int ptrace(int request, pid_t pid, void *addr, int data);
extern char *NSHomeDirectory(void);
#ifndef CS_OPS_STATUS
#define CS_OPS_STATUS 0
#endif
#ifndef CS_DEBUGGED
#define CS_DEBUGGED 0x10000000
#endif
#ifndef CS_HARD
#define CS_HARD 0x00000100
#endif
#ifndef CS_KILL
#define CS_KILL 0x00000200
#endif
#ifndef P_TRACED
#define P_TRACED 0x00000800
#endif
#define PT_TRACE_ME 0
#define PT_SIGEXC  12

#include <mono/jit/jit.h>
#include <mono/metadata/assembly.h>
#include <mono/metadata/appdomain.h>
#include <mono/metadata/class.h>
#include <mono/metadata/image.h>
#include <mono/metadata/object.h>
#include <mono/metadata/threads.h>
#include <mono/metadata/mono-config.h>

extern void mono_jit_set_aot_only(int aot_only);
extern void mono_setmmapjit(int flag);

/* ===========================================================================
 * Logging: R193 raw fsync trace (survives SIGKILL) + os_log + rotating file.
 * ========================================================================= */
static os_log_t g_log;
static FILE *g_logfp = NULL;
static int g_trace_fd = -1;
static char g_last_buf[1024];
static const char *g_last_step = "(before boot)";

static void hlog(const char *fmt, ...);

/* AUI R193: constructor-first open/write/fsync, one line per call. Independent
 * of brk, signal handlers, debugserver and stdio buffers: if the kernel kills
 * the process (CODESIGNING SIGKILL), the last trace line still lands on disk. */
static void neb_trace(const char *msg) {
    if (!msg || !*msg) return;
    if (g_trace_fd < 0) {
        char p0[PATH_MAX], p1[PATH_MAX];
        const char *cands[6];
        int n = 0;
        const char *home = NSHomeDirectory();
        if (home && *home) {
            snprintf(p0, sizeof(p0), "%s/Documents/BepInEx/BepInEx6-iOS-trace.txt", home); cands[n++] = p0;
            snprintf(p1, sizeof(p1), "%s/Library/Caches/BepInEx6-iOS-trace.txt", home);    cands[n++] = p1;
        }
        cands[n++] = "/var/mobile/Documents/BepInEx6-iOS-trace.txt";
        cands[n++] = "/var/mobile/Library/Caches/BepInEx6-iOS-trace.txt";
        cands[n++] = "/tmp/BepInEx6-iOS-trace.txt";
        for (int i = 0; i < n; i++) {
            int fd = open(cands[i], O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (fd >= 0) { g_trace_fd = fd; break; }
        }
        if (g_trace_fd < 0) return;
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    char buf[1536];
    int len = snprintf(buf, sizeof(buf), "[%ld.%06ld][pid %d] %s\n",
                       (long)tv.tv_sec, (long)tv.tv_usec, (int)getpid(), msg);
    if (len > (int)sizeof(buf)) len = (int)sizeof(buf);
    if (len > 0) {
        ssize_t w = write(g_trace_fd, buf, (size_t)len);
        (void)w;
        fsync(g_trace_fd);
    }
}

static void hlog(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_last_buf, sizeof(g_last_buf), fmt, ap);
    va_end(ap);
    g_last_step = g_last_buf;
    neb_trace(g_last_buf);
    if (g_log) os_log(g_log, "%{public}s", g_last_buf);
    if (g_logfp) { fprintf(g_logfp, "%s\n", g_last_buf); fflush(g_logfp); }
    printf("[BepInEx6-iOS] %s\n", g_last_buf);
    fflush(stdout);
}

static long rss_mb(void) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) return ru.ru_maxrss / 1024;
    return 0;
}

/* AUI R191: rotate previous log to .prev so a crash scene is not wiped by
 * the next launch. */
static void log_open(const char *p) {
    if (!p || !*p || g_logfp) return;
    struct stat st;
    if (stat(p, &st) == 0 && st.st_size > 0) {
        char prev[PATH_MAX];
        snprintf(prev, sizeof(prev), "%s.prev", p);
        remove(prev);
        rename(p, prev);
    }
    FILE *f = fopen(p, "a");
    if (f) {
        g_logfp = f;
        hlog("log -> %s (previous run rotated to .prev)", p);
    }
}

/* AUI stdio capture: mono g_error/assertions go to stderr; without a pipe
 * their last words vanish into the sandbox. */
static int g_stdio_pipe[2] = { -1, -1 };
static void *neb_stdio_reader(void *arg) {
    (void)arg;
    static char line[4096];
    size_t len = 0;
    char buf[4096];
    ssize_t n;
    while ((n = read(g_stdio_pipe[0], buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\n' || len >= sizeof(line) - 2) {
                line[len] = 0;
                if (len > 0 && g_logfp) {
                    fprintf(g_logfp, "[mono-out] %s\n", line);
                    fflush(g_logfp);
                }
                len = 0;
            } else {
                line[len++] = c;
            }
        }
    }
    return NULL;
}
static void neb_capture_stdio(void) {
    if (g_stdio_pipe[0] != -1) return;
    if (pipe(g_stdio_pipe) != 0) return;
    fflush(stdout);
    fflush(stderr);
    dup2(g_stdio_pipe[1], STDOUT_FILENO);
    dup2(g_stdio_pipe[1], STDERR_FILENO);
    pthread_t t;
    if (pthread_create(&t, NULL, neb_stdio_reader, NULL) == 0) pthread_detach(t);
}

/* ===========================================================================
 * AUI R160: clear CS_HARD with PT_TRACE_ME + PT_SIGEXC, and protect traced
 * process from signal-induced launchd hang using an EXC_SOFTWARE port.
 * CS_DEBUGGED alone does NOT permit mapping modified signed pages; CS_HARD
 * (xnu kern_cs.c cs_invalid_page) rejects the mapping and leaves prot=0.
 * ========================================================================= */
typedef struct {
    mach_msg_header_t         head;
    mach_msg_body_t           body;
    mach_msg_port_descriptor_t thread;
    mach_msg_port_descriptor_t task;
    NDR_record_t              ndr;
    exception_type_t          exc;
    mach_msg_type_number_t    code_count;
    int64_t                   code[2];
} bepinex_exc_msg_t;

static void log_fault_page(uintptr_t fa, const char *tag) {
    if (!fa) return;
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 16384;
    vm_address_t pg = (vm_address_t)(fa & ~((uintptr_t)ps - 1));
    vm_address_t a = pg;
    vm_size_t sz = 0;
    vm_region_basic_info_data_64_t bi;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj = MACH_PORT_NULL;
    kern_return_t kr = vm_region_64(mach_task_self(), &a, &sz,
                        VM_REGION_BASIC_INFO_64, (vm_region_info_t)&bi, &cnt, &obj);
    /* vm_region_64 returns the region start; fault page is inside [a, a+sz). */
    if (kr == KERN_SUCCESS && pg >= a && pg < a + sz) {
        hlog("%s fault页=0x%lx prot=0x%x max=0x%x share=%d R=%d W=%d X=%d size=0x%lx",
             tag, (unsigned long)pg, bi.protection, bi.max_protection, bi.shared,
             !!(bi.protection & VM_PROT_READ), !!(bi.protection & VM_PROT_WRITE),
             !!(bi.protection & VM_PROT_EXECUTE), (unsigned long)sz);
    } else {
        hlog("%s fault页=0x%lx vm_region_64 kr=%d a=0x%lx sz=0x%lx",
             tag, (unsigned long)pg, (int)kr, (unsigned long)a, (unsigned long)sz);
    }
}

static void *bepinex_exc_loop(void *arg) {
    mach_port_t port = (mach_port_t)(uintptr_t)arg;
    for (;;) {
        bepinex_exc_msg_t msg;
        memset(&msg, 0, sizeof(msg));
        msg.head.msgh_size = sizeof(msg);
        kern_return_t kr = mach_msg(&msg.head, MACH_RCV_MSG, 0, sizeof(msg), port,
                                    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
        if (kr != KERN_SUCCESS) continue;
        uintptr_t fa = 0, fp = 0;
        if (msg.exc == EXC_BAD_ACCESS && msg.code_count >= 2) {
            fa = (uintptr_t)msg.code[1];
            fp = (uintptr_t)msg.code[0];
        } else if (msg.code_count >= 1) {
            fp = (uintptr_t)msg.code[0];
        }
        char pdesc[256];
        snprintf(pdesc, sizeof(pdesc), "(none)");
        if (fp) {
            Dl_info di;
            if (dladdr((void *)fp, &di) && di.dli_fbase) {
                const char *fn = di.dli_fname ? strrchr(di.dli_fname, '/') : NULL;
                fn = fn ? fn + 1 : (di.dli_fname ? di.dli_fname : "?");
                snprintf(pdesc, sizeof(pdesc), "%s!%s+0x%lx", fn,
                         di.dli_sname ? di.dli_sname : "?",
                         (unsigned long)(fp - (uintptr_t)di.dli_fbase));
            } else {
                snprintf(pdesc, sizeof(pdesc), "0x%lx (JIT / unmapped)", (unsigned long)fp);
            }
        }
        hlog("[mach-exc] type=%d fault=0x%lx pc=0x%lx %s | last=%s | RSS=%ldMB",
             (int)msg.exc, (unsigned long)fa, (unsigned long)fp, pdesc,
             g_last_step, rss_mb());
        log_fault_page(fa, "[mach-exc]");
#ifdef __arm64__
        mach_port_t th = msg.thread.name;
        if (th != MACH_PORT_NULL) {
            arm_thread_state64_t st;
            mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
            if (thread_get_state(th, ARM_THREAD_STATE64,
                                 (thread_state_t)&st, &cnt) == KERN_SUCCESS) {
                hlog("[mach-exc] REG pc=0x%lx lr=0x%lx fp=0x%lx sp=0x%lx "
                     "x0=0x%lx x1=0x%lx x2=0x%lx x8=0x%lx",
                     (unsigned long)st.__pc, (unsigned long)st.__lr,
                     (unsigned long)st.__fp, (unsigned long)st.__sp,
                     (unsigned long)st.__x[0], (unsigned long)st.__x[1],
                     (unsigned long)st.__x[2], (unsigned long)st.__x[8]);
                if (st.__pc > 32) {
                    uint8_t code[48];
                    vm_size_t out = 0;
                    if (vm_read_overwrite(mach_task_self(), (vm_address_t)(st.__pc - 32),
                                          sizeof(code), (vm_address_t)code, &out) == KERN_SUCCESS &&
                        out == sizeof(code)) {
                        char hex[128];
                        int off = 0;
                        for (unsigned k = 0; k < sizeof(code); k++)
                            off += snprintf(hex + off, sizeof(hex) - (size_t)off, "%02x", code[k]);
                        hlog("[mach-exc] PC_CTX pc-32: %s", hex);
                    }
                }
            }
        }
#endif
        /* KERN_FAILURE forwards to BSD signal / mono handler unchanged. */
        mach_msg_destroy(&msg.head);
    }
    return NULL;
}

static mach_port_t g_exc_port = MACH_PORT_NULL;
static void *exc_thread_ports_refresh(void *arg) {
    (void)arg;
    for (;;) {
        if (g_exc_port != MACH_PORT_NULL) {
            thread_act_array_t threads = NULL;
            mach_msg_type_number_t cnt = 0;
            kern_return_t kr = task_threads(mach_task_self(), &threads, &cnt);
            if (kr == KERN_SUCCESS) {
                for (mach_msg_type_number_t i = 0; i < cnt; i++) {
                    thread_set_exception_ports(threads[i],
                        EXC_MASK_BAD_ACCESS | EXC_MASK_BAD_INSTRUCTION,
                        g_exc_port, EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, 0);
                }
                vm_deallocate(mach_task_self(), (vm_address_t)threads,
                              cnt * sizeof(thread_act_t));
            }
        }
        usleep(500000);
    }
    return NULL;
}

static void install_mach_exception_ports(void) {
    if (g_exc_port != MACH_PORT_NULL) return;
    kern_return_t kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &g_exc_port);
    if (kr != KERN_SUCCESS) { g_exc_port = MACH_PORT_NULL; return; }
    kr = mach_port_insert_right(mach_task_self(), g_exc_port, g_exc_port, MACH_MSG_TYPE_MAKE_SEND);
    if (kr != KERN_SUCCESS) { g_exc_port = MACH_PORT_NULL; return; }
    /* Task-level first; thread-level refresh below wins over debugserver's
     * task-level port (AUI R176 real-device finding). */
    task_set_exception_ports(mach_task_self(),
                             EXC_MASK_BAD_ACCESS | EXC_MASK_BAD_INSTRUCTION,
                             g_exc_port, EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, 0);
    pthread_t t;
    if (pthread_create(&t, NULL, bepinex_exc_loop, (void *)(uintptr_t)g_exc_port) == 0)
        pthread_detach(t);
    if (pthread_create(&t, NULL, exc_thread_ports_refresh, NULL) == 0)
        pthread_detach(t);
    hlog("mach exception ports installed (EXC_BAD_ACCESS/BAD_INSTRUCTION forensics)");
}

static void clear_cs_hard(void) {
#if defined(__APPLE__) && TARGET_OS_IPHONE
    int before = 0;
    if (csops(getpid(), CS_OPS_STATUS, &before, sizeof(before)) != 0) {
        hlog("csops(CS_OPS_STATUS) failed, skip CS_HARD handling");
        return;
    }
    hlog("csflags=0x%x CS_HARD=%d CS_KILL=%d CS_DEBUGGED=%d",
         before, !!(before & CS_HARD), !!(before & CS_KILL), !!(before & CS_DEBUGGED));
    if (!(before & CS_HARD)) return;

    int r1 = ptrace(PT_TRACE_ME, 0, NULL, 0);
    int r2 = ptrace(PT_SIGEXC, 0, NULL, 0);
    int after = 0;
    if (csops(getpid(), CS_OPS_STATUS, &after, sizeof(after)) == 0) {
        hlog("PT_TRACE_ME=%d PT_SIGEXC=%d csflags=0x%x->0x%x CS_HARD=%d->%d",
             r1, r2, before, after, !!(before & CS_HARD), !!(after & CS_HARD));
    }
    if (r2 == 0) {
        /* PT_SIGEXC turns signals into EXC_SOFTWARE; without a handler a
         * traced process stalls and can hang launchd. Forward with
         * KERN_FAILURE so BSD/mono handlers still run. */
        mach_port_t sw_port = MACH_PORT_NULL;
        kern_return_t kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &sw_port);
        if (kr == KERN_SUCCESS) {
            mach_port_insert_right(mach_task_self(), sw_port, sw_port, MACH_MSG_TYPE_MAKE_SEND);
            kr = task_set_exception_ports(mach_task_self(), EXC_MASK_SOFTWARE,
                                          sw_port, EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, 0);
            if (kr == KERN_SUCCESS) {
                pthread_t t;
                if (pthread_create(&t, NULL, bepinex_exc_loop, (void *)(uintptr_t)sw_port) == 0)
                    pthread_detach(t);
                hlog("EXC_SOFTWARE handler installed (traced-process hang guard)");
            }
        }
    }
#endif
}

/* ===========================================================================
 * Debug JIT capability detection + AUI six-route MAP_JIT smoke test.
 * ========================================================================= */
static int debug_jit_ready(void) {
    int csflags = 0;
    if (csops(getpid(), CS_OPS_STATUS, &csflags, sizeof(csflags)) == 0 && (csflags & CS_DEBUGGED))
        return 1;
    struct kinfo_proc info;
    memset(&info, 0, sizeof(info));
    size_t len = sizeof(info);
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid() };
    if (sysctl(mib, 4, &info, &len, NULL, 0) == 0 && len > 0)
        return (info.kp_proc.p_flag & P_TRACED) ? 1 : 0;
    return 0;
}

static int wait_for_debug_jit(void) {
    const char *env = getenv("BEPINEX6_JIT_WAIT_MS");
    long timeout_ms = env ? strtol(env, NULL, 10) : 60000;
    if (timeout_ms < 0) timeout_ms = 0;
    for (long waited = 0; waited <= timeout_ms; waited += 100) {
        if (debug_jit_ready()) {
            hlog("debug JIT ready (CS_DEBUGGED/P_TRACED) after %ldms", waited);
            return 1;
        }
        usleep(100000);
    }
    hlog("WARNING: no debugger JIT detected after %ldms; MonoVM will still attempt MAP_JIT", timeout_ms);
    return 0;
}

#define BEPINEX6_JIT_ROUTE_E  1 /* MAP_JIT(RW) -> write -> mprotect(R-X) -> exec */
#define BEPINEX6_JIT_ROUTE_F  2 /* plain(RW) -> write -> mprotect(R-X) -> exec */
#define BEPINEX6_JIT_ROUTE_A  3 /* MAP_JIT(R-X) + vm_write -> exec */
#define BEPINEX6_JIT_ROUTE_B  4 /* MAP_JIT(R-X) + mprotect(+W) -> write -> R-X -> exec */
#define BEPINEX6_JIT_ROUTE_C  5 /* MAP_JIT + pthread_jit_write_protect_np */
#define BEPINEX6_JIT_ROUTE_D  6 /* MAP_JIT(RWX) direct */

static sigjmp_buf g_smoke_jmp;
static volatile sig_atomic_t g_smoke_sig = 0;
static void smoke_sigaction(int sig, siginfo_t *si, void *ucv) {
    (void)ucv;
    g_smoke_sig = (sig_atomic_t)sig;
    siglongjmp(g_smoke_jmp, 1);
}

static int page_prot_status(void *p, vm_prot_t *cur, vm_prot_t *maxprot) {
    vm_address_t a = (vm_address_t)(uintptr_t)p;
    vm_size_t sz = 0;
    vm_region_basic_info_data_64_t bi;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj = MACH_PORT_NULL;
    kern_return_t kr = vm_region_64(mach_task_self(), &a, &sz,
                                    VM_REGION_BASIC_INFO_64, (vm_region_info_t)&bi, &cnt, &obj);
    if (kr != KERN_SUCCESS) return -1;
    *cur = bi.protection;
    *maxprot = bi.max_protection;
    return 0;
}

/* Probe which MAP_JIT write/execute route the kernel actually permits on this
 * device/iOS version (AUI E/F/G/A/B/C/D routes). pthread_jit_write_protect_np
 * is not exported on iOS; plain RWX SIGBUSes. Kernel protection is verified
 * with vm_region_64 because mprotect can report false success. */
static int probe_jit_write_route(void) {
    const unsigned int ret_insn = 0xD65F03C0u; // arm64 ret
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 16384;

    struct sigaction sa, old_bus, old_segv, old_ill;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = smoke_sigaction;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGBUS, &sa, &old_bus);
    sigaction(SIGSEGV, &sa, &old_segv);
    sigaction(SIGILL, &sa, &old_ill);

    void (*wp)(int) = (void (*)(int))dlsym(RTLD_DEFAULT, "pthread_jit_write_protect_np");
    hlog("JIT smoke: pthread_jit_write_protect_np=%p", (void *)wp);
    int route = 0;
    void *p;
    vm_prot_t cur = 0, mx = 0;

    // E: MAP_JIT(RW) -> write -> mprotect(R-X) -> execute
    p = mmap(NULL, (size_t)ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p != MAP_FAILED) {
        if (page_prot_status(p, &cur, &mx) == 0 && (cur & VM_PROT_WRITE)) {
            *(unsigned int *)p = ret_insn;
            if (mprotect(p, (size_t)ps, PROT_READ | PROT_EXEC) == 0 &&
                page_prot_status(p, &cur, &mx) == 0 && (cur & VM_PROT_EXECUTE)) {
                sys_icache_invalidate(p, (size_t)ps);
                if (sigsetjmp(g_smoke_jmp, 1) == 0) {
                    ((void (*)(void))p)();
                    route = BEPINEX6_JIT_ROUTE_E;
                    hlog("JIT route E OK: MAP_JIT(RW) -> mprotect(R-X)");
                } else {
                    hlog("JIT route E execution faulted sig=%d", (int)g_smoke_sig);
                }
            }
        }
        munmap(p, (size_t)ps);
    } else {
        hlog("JIT route E MAP_JIT(RW) rejected errno=%d", errno);
    }

    // F: plain(RW) -> write -> mprotect(R-X) -> execute + second W^X cycle
    if (!route) {
        p = mmap(NULL, (size_t)ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p != MAP_FAILED) {
            *(unsigned int *)p = ret_insn;
            if (mprotect(p, (size_t)ps, PROT_READ | PROT_EXEC) == 0 &&
                page_prot_status(p, &cur, &mx) == 0 && (cur & VM_PROT_EXECUTE)) {
                sys_icache_invalidate(p, (size_t)ps);
                if (sigsetjmp(g_smoke_jmp, 1) == 0) {
                    ((void (*)(void))p)();
                    if (mprotect(p, (size_t)ps, PROT_READ | PROT_WRITE) == 0 &&
                        page_prot_status(p, &cur, &mx) == 0 && (cur & VM_PROT_WRITE)) {
                        *(unsigned int *)p = ret_insn;
                        if (mprotect(p, (size_t)ps, PROT_READ | PROT_EXEC) == 0 &&
                            page_prot_status(p, &cur, &mx) == 0 && (cur & VM_PROT_EXECUTE)) {
                            sys_icache_invalidate(p, (size_t)ps);
                            if (sigsetjmp(g_smoke_jmp, 1) == 0) {
                                ((void (*)(void))p)();
                                route = BEPINEX6_JIT_ROUTE_F;
                                hlog("JIT route F OK: plain(RW) <-> R-X repeated W^X");
                            }
                        }
                    }
                }
                if (!route) hlog("JIT route F W^X cycle faulted sig=%d", (int)g_smoke_sig);
            }
            munmap(p, (size_t)ps);
        }
    }

    // A: MAP_JIT(R-X) + vm_write (debugserver-style self write)
    if (!route) {
        p = mmap(NULL, (size_t)ps, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p != MAP_FAILED) {
            kern_return_t kr = vm_write(mach_task_self(), (vm_address_t)(uintptr_t)p,
                                        (vm_offset_t)(uintptr_t)&ret_insn, sizeof(ret_insn));
            if (kr == KERN_SUCCESS) {
                sys_icache_invalidate(p, (size_t)ps);
                if (sigsetjmp(g_smoke_jmp, 1) == 0) {
                    ((void (*)(void))p)();
                    route = BEPINEX6_JIT_ROUTE_A;
                    hlog("JIT route A OK: MAP_JIT(R-X) + vm_write");
                }
            }
            munmap(p, (size_t)ps);
        }
    }

    // B: MAP_JIT(R-X) + mprotect(+W) -> write -> R-X -> execute
    if (!route) {
        p = mmap(NULL, (size_t)ps, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p != MAP_FAILED) {
            if (mprotect(p, (size_t)ps, PROT_READ | PROT_WRITE | PROT_EXEC) == 0 &&
                page_prot_status(p, &cur, &mx) == 0 && (cur & VM_PROT_WRITE)) {
                *(unsigned int *)p = ret_insn;
                if (mprotect(p, (size_t)ps, PROT_READ | PROT_EXEC) == 0) {
                    sys_icache_invalidate(p, (size_t)ps);
                    if (sigsetjmp(g_smoke_jmp, 1) == 0) {
                        ((void (*)(void))p)();
                        route = BEPINEX6_JIT_ROUTE_B;
                        hlog("JIT route B OK: MAP_JIT(R-X) + mprotect(+W)");
                    }
                }
            }
            munmap(p, (size_t)ps);
        }
    }

    // C: MAP_JIT + pthread_jit_write_protect_np (if exported)
    if (!route && wp) {
        p = mmap(NULL, (size_t)ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p != MAP_FAILED) {
            wp(0);
            *(unsigned int *)p = ret_insn;
            wp(1);
            if (sigsetjmp(g_smoke_jmp, 1) == 0) {
                ((void (*)(void))p)();
                route = BEPINEX6_JIT_ROUTE_C;
                hlog("JIT route C OK: MAP_JIT + pthread_jit_write_protect_np");
            }
            munmap(p, (size_t)ps);
        }
    }

    // D: MAP_JIT(RWX) direct
    if (!route) {
        p = mmap(NULL, (size_t)ps, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p != MAP_FAILED) {
            if (page_prot_status(p, &cur, &mx) == 0 && (cur & VM_PROT_WRITE) && (cur & VM_PROT_EXECUTE)) {
                *(unsigned int *)p = ret_insn;
                sys_icache_invalidate(p, (size_t)ps);
                if (sigsetjmp(g_smoke_jmp, 1) == 0) {
                    ((void (*)(void))p)();
                    route = BEPINEX6_JIT_ROUTE_D;
                    hlog("JIT route D OK: MAP_JIT(RWX)");
                }
            }
            munmap(p, (size_t)ps);
        }
    }

    sigaction(SIGBUS, &old_bus, NULL);
    sigaction(SIGSEGV, &old_segv, NULL);
    sigaction(SIGILL, &old_ill, NULL);
    if (!route) hlog("WARNING: no MAP_JIT write/execute route succeeded");
    return route;
}

static int g_jit_route = 0;
int BepInEx6IOS_JitWriteRoute(void) { return g_jit_route; }

/* ===========================================================================
 * AUI R158/R220/R221: chained crash diagnostics + SIGBUS JIT-page self-heal.
 * Mono installs its own SIGSEGV/SIGBUS handlers in mono_jit_init; we chain on
 * top of them rather than replacing them. A private anonymous JIT page in the
 * transient RW (no X) state is restored to R-X in place so the CPU can retry
 * the fetch; everything else is logged with full forensics and forwarded.
 * ========================================================================= */
static struct sigaction g_old_segv, g_old_bus, g_old_abrt, g_old_ill;
static int g_chained = 0;
static int g_self_heals = 0;
static uintptr_t g_r220_pages[16];
static int g_r220_counts[16];

static int r220_throttle(uintptr_t pg) {
    for (int i = 0; i < 16; i++) {
        if (g_r220_pages[i] == pg) {
            if (++g_r220_counts[i] > 8) return 0;
            return 1;
        }
    }
    for (int i = 0; i < 16; i++) {
        if (g_r220_pages[i] == 0) {
            g_r220_pages[i] = pg;
            g_r220_counts[i] = 1;
            return 1;
        }
    }
    return 1;
}

static void log_crash(int sig, siginfo_t *si, void *ucv) {
    uintptr_t pc = 0, sp = 0, lr = 0;
#ifdef __arm64__
    if (ucv) {
        ucontext_t *uc = (ucontext_t *)ucv;
        arm_thread_state64_t *ss = &uc->uc_mcontext->__ss;
        pc = (uintptr_t)ss->__pc;
        sp = (uintptr_t)ss->__sp;
        lr = (uintptr_t)ss->__lr;
        hlog("CRASH sig=%d si_code=%d fault=0x%lx pc=0x%lx lr=0x%lx fp=0x%lx sp=0x%lx "
             "x0=0x%lx x1=0x%lx x2=0x%lx x8=0x%lx",
             sig, si ? si->si_code : 0, (uintptr_t)(si ? si->si_addr : NULL),
             (unsigned long)pc, (unsigned long)lr, (unsigned long)ss->__fp,
             (unsigned long)sp, (unsigned long)ss->__x[0], (unsigned long)ss->__x[1],
             (unsigned long)ss->__x[2], (unsigned long)ss->__x[8]);
        if (pc > 32) {
            uint8_t code[48];
            vm_size_t out = 0;
            if (vm_read_overwrite(mach_task_self(), (vm_address_t)(pc - 32),
                                  sizeof(code), (vm_address_t)code, &out) == KERN_SUCCESS &&
                out == sizeof(code)) {
                char hex[128];
                int off = 0;
                for (unsigned k = 0; k < sizeof(code); k++)
                    off += snprintf(hex + off, sizeof(hex) - (size_t)off, "%02x", code[k]);
                hlog("CRASH PC_CTX pc-32: %s", hex);
            }
        }
        if (lr) log_fault_page(lr, "CRASH LR页");
    }
#else
    (void)ucv;
#endif
    uintptr_t fa = si ? (uintptr_t)si->si_addr : 0;
    if (!ucv) {
        hlog("CRASH sig=%d si_code=%d fault=0x%lx last=%s RSS=%ldMB",
             sig, si ? si->si_code : 0, (unsigned long)fa, g_last_step, rss_mb());
    }
    log_fault_page(fa, "CRASH");
    if (g_logfp) fflush(g_logfp);
}

/* [R265-port] Full AUI on-device verified self-heal chain, ported into the
 * BepInEx6-iOS host architecture:
 *   - R261 W^X fetch fault: spin 8192 (~819ms) for Mono active write window,
 *     NEVER flip while the window is still open; only flip R-X if page has no X.
 *   - R262/R264/R265 bad branch: when PC is hijacked to a zeroed stack page OR
 *     a permanently non-executable data page (max has no X), decode LR-4 via
 *     direct CPU read (vm_read_overwrite returns KERN_SUCCESS but fills 0 on
 *     shared __TEXT inside chained fault handlers), handle bl imm26 + blr Xn,
 *     and redirect PC to the real AOT target while leaving LR untouched.
 * W^X window (max=0x7 includes X and PC holds valid JIT code) is never stolen. */
static int g_r265_rescues = 0;

static int try_heal_bad_branch(int sig, siginfo_t *si, void *ucv) {
#ifdef __arm64__
    if ((sig != SIGBUS && sig != SIGSEGV) || !ucv || g_r265_rescues >= 256) return 0;
    ucontext_t *uc = (ucontext_t *)ucv;
    arm_thread_state64_t *ss = &uc->uc_mcontext->__ss;
    uintptr_t pc = (uintptr_t)ss->__pc;
    uintptr_t lr = (uintptr_t)ss->__lr;
    uintptr_t x16 = (uintptr_t)ss->__x[16];
    uintptr_t x17 = (uintptr_t)ss->__x[17];
    if (!pc || lr < 4 || (x17 != pc && x16 != pc)) return 0;

    vm_address_t alr = (vm_address_t)lr;
    vm_size_t slr = 0;
    vm_region_basic_info_data_64_t blr; memset(&blr, 0, sizeof(blr));
    mach_msg_type_number_t clr = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t olr = MACH_PORT_NULL;
    int lr_exec = vm_region_64(mach_task_self(), &alr, &slr, VM_REGION_BASIC_INFO_64,
                    (vm_region_info_t)&blr, &clr, &olr) == KERN_SUCCESS &&
        lr >= alr && lr < alr + slr && (blr.protection & VM_PROT_EXECUTE);
    if (!lr_exec) return 0;

    Dl_info di;
    if (!dladdr((void *)lr, &di) || !di.dli_fname ||
        !(strstr(di.dli_fname, "UnityFramework") ||
          strstr(di.dli_fname, "BepInEx6IOS"))) return 0;

    uint32_t pcins = 1, pcins_m4 = 1;
    mach_msg_type_number_t rp = 0, rp_m4 = 0;
    int pc_zero =
        vm_read_overwrite(mach_task_self(), (vm_address_t)pc, 4,
            (vm_address_t)&pcins, &rp) == KERN_SUCCESS &&
        rp == 4 && pcins == 0 && pc >= 4 &&
        vm_read_overwrite(mach_task_self(), (vm_address_t)(pc - 4), 4,
            (vm_address_t)&pcins_m4, &rp_m4) == KERN_SUCCESS &&
        rp_m4 == 4 && pcins_m4 == 0;

    vm_address_t apc = (vm_address_t)pc;
    vm_size_t spc = 0;
    vm_region_basic_info_data_64_t bpc; memset(&bpc, 0, sizeof(bpc));
    mach_msg_type_number_t cpc = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t opc = MACH_PORT_NULL;
    int pc_noexec =
        pc >= 4 &&
        vm_region_64(mach_task_self(), &apc, &spc, VM_REGION_BASIC_INFO_64,
            (vm_region_info_t)&bpc, &cpc, &opc) == KERN_SUCCESS &&
        pc >= apc && pc < apc + spc && !(bpc.max_protection & VM_PROT_EXECUTE);
    if (!(pc_zero || pc_noexec)) return 0;

    /* LR page is verified R-X: direct CPU read of LR-4, never trust vm_read. */
    uint32_t bl = *(volatile uint32_t *)(lr - 4);
    uintptr_t target = 0;
    int rn = -1;
    if ((bl & 0xfc000000u) == 0x94000000u) {
        int64_t off = (int64_t)(bl & 0x03ffffffu) << 2;
        if (bl & 0x02000000u) off -= (int64_t)0x10000000LL;
        target = (lr - 4) + (uintptr_t)off;
    } else if ((bl & 0xfc1fffffu) == 0xd63f0000u) {
        rn = (int)((bl >> 5) & 0x1f);
        target = (uintptr_t)ss->__x[rn];
    }
    if (target < 16) return 0;
    vm_address_t at = (vm_address_t)target;
    vm_size_t st = 0;
    vm_region_basic_info_data_64_t bt; memset(&bt, 0, sizeof(bt));
    mach_msg_type_number_t ct = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t ot = MACH_PORT_NULL;
    Dl_info dt;
    if (vm_region_64(mach_task_self(), &at, &st, VM_REGION_BASIC_INFO_64,
            (vm_region_info_t)&bt, &ct, &ot) == KERN_SUCCESS &&
        target >= at && target < at + st && (bt.protection & VM_PROT_EXECUTE) &&
        (bt.shared == 1 ||
         (dladdr((void *)target, &dt) && dt.dli_fname &&
          (strstr(dt.dli_fname, "UnityFramework") ||
           strstr(dt.dli_fname, "BepInEx6IOS"))))) {
        ss->__pc = target;
        g_r265_rescues++;
        hlog("[R265] 坏跳转重定向 kind=%s pc=0x%lx -> target=0x%lx lr=0x%lx sym=%s max=0x%x sig=%d (n=%d/256)",
             rn >= 0 ? "blr-target" : "bl-target", (unsigned long)pc,
             (unsigned long)target, (unsigned long)lr,
             di.dli_sname ? di.dli_sname : "?", (unsigned int)bpc.max_protection,
             sig, g_r265_rescues);
        return 1;
    }
#else
    (void)sig; (void)si; (void)ucv;
#endif
    return 0;
}

static int try_self_heal_jit_page(int sig, siginfo_t *si, void *ucv) {
    if ((sig != SIGBUS && sig != SIGSEGV) || !si || !si->si_addr) return 0;
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 16384;
    uintptr_t pg = (uintptr_t)si->si_addr & ~(uintptr_t)(ps - 1);
    vm_address_t a = (vm_address_t)pg;
    vm_size_t sz = 0;
    vm_region_basic_info_data_64_t bi;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj = MACH_PORT_NULL;
    kern_return_t kr = vm_region_64(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64,
                                    (vm_region_info_t)&bi, &cnt, &obj);
    if (kr != KERN_SUCCESS || pg < (uintptr_t)a || pg >= (uintptr_t)a + (uintptr_t)sz)
        return 0;
    /* AUI R221 stable signature: private anonymous JIT chunk has max = R|W|X
     * (signed __TEXT max=R|X has no W and is never touched). */
    if (bi.shared != 0) return 0;
    if (!(bi.max_protection & VM_PROT_EXECUTE) || !(bi.max_protection & VM_PROT_WRITE)) return 0;

    uintptr_t pc = 0;
#ifdef __arm64__
    if (ucv) pc = (uintptr_t)((ucontext_t *)ucv)->uc_mcontext->__ss.__pc;
#endif
    int fetch_fault = (pc != 0 && ((pc & ~(uintptr_t)(ps - 1)) == pg));
    /* [R261] If the Mono active write window is still open (page has X again),
     * never force R-X; let CPU retry the fetch. */
    if (fetch_fault && (bi.protection & VM_PROT_EXECUTE)) {
        for (int k = 0; k < 8192; k++) {
            usleep(100);
            vm_prot_t c2 = 0, m2 = 0;
            if (page_prot_status((void *)pg, &c2, &m2) == 0 && (c2 & VM_PROT_EXECUTE))
                return 1;
        }
        return 0;
    } else if (!(bi.protection & VM_PROT_WRITE) && (bi.protection & VM_PROT_EXECUTE)) {
        return 0;
    }

    if (!r220_throttle(pg)) return 0;
    vm_prot_t want = (vm_prot_t)((bi.max_protection & ~VM_PROT_WRITE) | VM_PROT_READ | VM_PROT_EXECUTE);
    kern_return_t pkr = vm_protect(mach_task_self(), (vm_address_t)pg, (vm_size_t)ps, FALSE, want);
    if (pkr != KERN_SUCCESS) return 0;
    sys_icache_invalidate((void *)pg, (size_t)ps);
    g_self_heals++;
    if (g_self_heals <= 32 || g_self_heals % 100 == 0)
        hlog("[R261] 取指fault #%d: 0x%lx -> R-X (sig=%d)", g_self_heals, (unsigned long)pg, sig);
    return 1;
}

static volatile sig_atomic_t g_handler_in = 0;
static void chained_handler(int sig, siginfo_t *si, void *ucv) {
    if (__sync_add_and_fetch(&g_handler_in, 1) > 1) {
        struct sigaction d;
        memset(&d, 0, sizeof(d));
        d.sa_handler = SIG_DFL;
        sigaction(sig, &d, NULL);
        raise(sig);
        return;
    }
    if (try_heal_bad_branch(sig, si, ucv) || try_self_heal_jit_page(sig, si, ucv)) {
        __sync_sub_and_fetch(&g_handler_in, 1);
        return;
    }
    log_crash(sig, si, ucv);
    struct sigaction *old = NULL;
    switch (sig) {
        case SIGSEGV: old = &g_old_segv; break;
        case SIGBUS:  old = &g_old_bus;  break;
        case SIGABRT: old = &g_old_abrt; break;
        case SIGILL:  old = &g_old_ill;  break;
        default: break;
    }
    /* Keep the recursion sentinel armed while forwarding to Mono's handler:
     * a nested double fault inside it goes straight to SIG_DFL. */
    if (old && (old->sa_flags & SA_SIGINFO) && old->sa_sigaction) {
        old->sa_sigaction(sig, si, ucv);
        __sync_sub_and_fetch(&g_handler_in, 1);
        return;
    }
    if (old && old->sa_handler == SIG_IGN) {
        __sync_sub_and_fetch(&g_handler_in, 1);
        return;
    }
    if (old && old->sa_handler && old->sa_handler != SIG_DFL) {
        old->sa_handler(sig);
        __sync_sub_and_fetch(&g_handler_in, 1);
        return;
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void install_chained_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = chained_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &g_old_segv);
    sigaction(SIGBUS,  &sa, &g_old_bus);
    sigaction(SIGABRT, &sa, &g_old_abrt);
    sigaction(SIGILL,  &sa, &g_old_ill);
    g_chained = 1;
    hlog("chained crash handlers installed (R261 W^X fetch-fault + R265 bad-branch redirect active)");
}

/* ===========================================================================
 * Paths, core assembly sync and dllmaps.
 * ========================================================================= */
static void mkdirs(const char *path) {
    char tmp[1024];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) return;
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static int file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static int find_unity_framework(char *out, size_t cap) {
    const char *override = getenv("BEPINEX6_IOS_UNITY_FRAMEWORK");
    if (override && file_exists(override)) {
        snprintf(out, cap, "%s", override);
        return 1;
    }
    char exe[1024];
    uint32_t exe_len = sizeof(exe);
    if (_NSGetExecutablePath(exe, &exe_len) != 0) return 0;
    char *slash = strrchr(exe, '/');
    if (!slash) return 0;
    *slash = '\0';
    snprintf(out, cap, "%s/Frameworks/UnityFramework.framework/UnityFramework", exe);
    if (file_exists(out)) return 1;
    snprintf(out, cap, "%s/UnityFramework.framework/UnityFramework", exe);
    if (file_exists(out)) return 1;
    return 0;
}

static void self_path(char *out, size_t cap) {
    Dl_info info;
    if (dladdr((void *)&hlog, &info) && info.dli_fname) {
        snprintf(out, cap, "%s", info.dli_fname);
    } else {
        uint32_t len = (uint32_t)cap;
        _NSGetExecutablePath(out, &len);
    }
}

static void sync_core(const char *src, const char *dst) {
    DIR *d = opendir(src);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        size_t len = strlen(name);
        if (len < 5 || strcmp(name + len - 4, ".dll") != 0) continue;
        char from[1024], to[1024];
        snprintf(from, sizeof(from), "%s/%s", src, name);
        snprintf(to, sizeof(to), "%s/%s", dst, name);
        if (file_exists(to)) continue;
        int in = open(from, O_RDONLY);
        if (in < 0) continue;
        int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out < 0) { close(in); continue; }
        char buf[16384];
        ssize_t n;
        while ((n = read(in, buf, sizeof(buf))) > 0) {
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(out, buf + off, (size_t)(n - off));
                if (w <= 0) break;
                off += w;
            }
        }
        close(in);
        close(out);
    }
    closedir(d);
}

static void setup_dllmaps(const char *self, const char *unity_framework) {
    // .NET 8 CoreLib P/Invoke shims statically linked into this dylib.
    static const char *shims[] = {
        "libSystem.Native.dylib",
        "libSystem.Globalization.Native.dylib",
        "libSystem.IO.Compression.Native.dylib",
        "libSystem.Net.Security.Native.dylib",
        "libSystem.Security.Cryptography.Native.Apple.dylib",
        NULL
    };
    for (int i = 0; shims[i]; i++) {
        char name[256];
        size_t L = strlen(shims[i]);
        memcpy(name, shims[i], L - 6);
        name[L - 6] = '\0';
        mono_dllmap_insert(NULL, name, NULL, self, NULL);
    }
    hlog("dllmap: libSystem.* shims -> self");

    // Net.Security.Native needs GSS (absent on iOS); use the official iOS dylib.
    char self_dir[1024], sec_path[1024];
    snprintf(self_dir, sizeof(self_dir), "%s", self);
    char *slash = strrchr(self_dir, '/');
    if (slash) *slash = '\0';
    snprintf(sec_path, sizeof(sec_path), "%s/native/libSystem.Net.Security.Native.dylib", self_dir);
    if (file_exists(sec_path))
        mono_dllmap_insert(NULL, "libSystem.Net.Security.Native", NULL, sec_path, NULL);

    // [DllImport("dobby")] and [DllImport("BepInEx6IOS")] resolve to the
    // statically linked iOS arm64 Dobby + code-page primitives in this dylib.
    static const char *dobby_names[] = { "dobby", "libdobby", "dobby.dll", NULL };
    for (int i = 0; dobby_names[i]; i++)
        mono_dllmap_insert(NULL, dobby_names[i], NULL, self, NULL);
    mono_dllmap_insert(NULL, "BepInEx6IOS", NULL, self, NULL);
    hlog("dllmap: dobby* + BepInEx6IOS -> self");

    if (unity_framework[0]) {
        // AUI R133: covers InjectorHelpers NativeLibrary.Load("GameAssembly").
        static const char *aliases[] = {
            "GameAssembly", "GameAssembly.dll", "GameAssembly.dylib", "GameAssembly.so",
            "libGameAssembly", "UserAssembly", "UserAssembly.dll", NULL
        };
        for (int i = 0; aliases[i]; i++)
            mono_dllmap_insert(NULL, aliases[i], NULL, unity_framework, NULL);
        hlog("dllmap: GameAssembly*/UserAssembly* -> %s", unity_framework);
    }
}

/* ===========================================================================
 * Boot: 8MB boot thread + main-runloop pump (PC Doorstop blocking semantics).
 * ========================================================================= */
static volatile int g_boot_complete = 0;
static MonoDomain *g_domain = NULL;

static void *boot_thread(void *arg) {
    (void)arg;
    /* AUI: task-level exception ports + thread-level refresh (survives
     * debugserver overwriting the task port). */
    install_mach_exception_ports();

    char homepage[1024];
    const char *home = NSHomeDirectory();
    if (!home || !*home) home = getenv("HOME");
    if (!home || !*home) home = "/var/mobile";
    snprintf(homepage, sizeof(homepage), "%s/Documents/BepInEx", home);
    char root_log[1024];
    snprintf(root_log, sizeof(root_log), "%s/iceInEx-host.log", homepage);
    log_open(root_log);
    neb_capture_stdio();

    char core[1024], cfgdir[1024], plugins[1024], patchers[1024];
    char interop[1024], cache[1024], invoke[1024];
    char self[1024], fw[1024], bundle_core[1024];
    snprintf(core,     sizeof(core),     "%s/core", homepage);
    snprintf(cfgdir,   sizeof(cfgdir),   "%s/config", homepage);
    snprintf(plugins,  sizeof(plugins),  "%s/plugins", homepage);
    snprintf(patchers, sizeof(patchers), "%s/patchers", homepage);
    snprintf(interop,  sizeof(interop),  "%s/interop", homepage);
    snprintf(cache,    sizeof(cache),    "%s/cache", homepage);
    snprintf(invoke,   sizeof(invoke),   "%s/BepInEx.Unity.IL2CPP.dll", core);

    mkdirs(core); mkdirs(cfgdir); mkdirs(plugins);
    mkdirs(patchers); mkdirs(interop); mkdirs(cache);

    hlog("BepInEx6-iOS host starting, pid=%d", getpid());
    self_path(self, sizeof(self));
    find_unity_framework(fw, sizeof(fw));
    hlog("self=%s", self);
    hlog("unity_framework=%s", fw[0] ? fw : "(not found)");
    hlog("writable root=%s", homepage);

    uint32_t exe_cap = sizeof(bundle_core);
    if (_NSGetExecutablePath(bundle_core, &exe_cap) == 0) {
        char *s = strrchr(bundle_core, '/');
        if (s) {
            *s = '\0';
            char tmp[1024];
            snprintf(tmp, sizeof(tmp), "%s/BepInEx/core", bundle_core);
            memcpy(bundle_core, tmp, strlen(tmp) + 1);
        }
    }
    if (file_exists(bundle_core)) sync_core(bundle_core, core);
    if (!file_exists(invoke)) {
        hlog("FATAL: %s missing (deploy BepInEx/core with the IPA)", invoke);
        g_boot_complete = 1;
        return NULL;
    }

    char search[2048];
    snprintf(search, sizeof(search), "%s:%s:%s:%s", core, plugins, patchers, interop);
    setenv("MONO_PATH", search, 1);
    hlog("invoke=%s MONO_PATH=%s", invoke, search);

    wait_for_debug_jit();
    g_jit_route = probe_jit_write_route();

    if (!getenv("MONO_DEBUG")) setenv("MONO_DEBUG", "explicit-null-checks", 1);
    if (!getenv("MONO_GC_PARAMS")) setenv("MONO_GC_PARAMS", "major=marksweep", 1);
    hlog("MONO_DEBUG=%s MONO_GC_PARAMS=%s", getenv("MONO_DEBUG"), getenv("MONO_GC_PARAMS"));

    mono_setmmapjit(1);
    mono_jit_set_aot_only(0);
    setup_dllmaps(self, fw);
    mono_config_parse(NULL);

    g_domain = mono_jit_init_version("BepInEx6-iOS", "v4.0.30319");
    if (!g_domain) {
        hlog("FATAL: mono_jit_init_version failed");
        g_boot_complete = 1;
        return NULL;
    }
    hlog("MonoVM initialized");
    install_chained_handlers();
    g_boot_complete = 1;
    return NULL;
}

static void boot(void) {
    g_log = os_log_create("dev.bepinex6.ios", "host");

    pthread_t t;
    {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        /* AUI: bare pthread stack defaults to ~512KB; Mono JIT recursion
         * overflows it and corrupts SGen stack-scan boundaries. Use 8MB. */
        if (pthread_attr_setstacksize(&attr, 8 * 1024 * 1024) != 0 ||
            pthread_create(&t, &attr, boot_thread, NULL) != 0) {
            pthread_attr_destroy(&attr);
            hlog("FATAL: cannot create 8MB boot thread");
            return;
        }
        pthread_attr_destroy(&attr);
    }

    /* PC Doorstop is synchronous: Unity must not advance until the preloader
     * finishes. Pump CFRunLoop while waiting (keeps main thread responsive to
     * iOS watchdog instead of deadlocking in pthread_join). */
    while (!g_boot_complete)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
    pthread_join(t, NULL);
    if (!g_domain) return;

    /* Start() must run on the real main thread, attached, AFTER dyld's
     * constructor has returned (AUI R71: running mono inside dyld's loader
     * stack causes SGen GC-safe-state corruption on first trampoline JIT). */
    mono_thread_attach(g_domain);
    hlog("main thread attached, invoking IOSDoorstop.Start()");

    char invoke[1024];
    const char *home = NSHomeDirectory();
    if (!home || !*home) home = getenv("HOME");
    if (!home || !*home) home = "/var/mobile";
    snprintf(invoke, sizeof(invoke), "%s/Documents/BepInEx/core/BepInEx.Unity.IL2CPP.dll", home);

    MonoAssembly *bepin_asm = mono_domain_assembly_open(g_domain, invoke);
    if (!bepin_asm) { hlog("FATAL: cannot open %s", invoke); return; }
    MonoImage *img = mono_assembly_get_image(bepin_asm);
    MonoClass *klass = mono_class_from_name(img, "BepInEx.Unity.IL2CPP", "IOSDoorstop");
    if (!klass) { hlog("FATAL: IOSDoorstop not found"); return; }
    MonoMethod *start = mono_class_get_method_from_name(klass, "Start", 0);
    if (!start) { hlog("FATAL: IOSDoorstop.Start() not found"); return; }

    MonoObject *exc = NULL;
    mono_runtime_invoke(start, NULL, NULL, &exc);
    if (exc) {
        MonoString *str = mono_object_to_string(exc, NULL);
        hlog("IOSDoorstop.Start() threw: %s",
             str ? mono_string_to_utf8((MonoString *)str) : "(unknown exception)");
    } else {
        hlog("IOSDoorstop.Start() returned (BepInEx 6 chain active)");
    }
    /* Keep the Mono domain alive for plugins. */
}

__attribute__((constructor))
static void on_load(void) {
    /* R193: first line in the dylib, before os_log/boot/signal handlers. */
    neb_trace("===== BepInEx6-iOS START: ctor entered (dylib loaded, before boot) =====");
    g_log = os_log_create("dev.bepinex6.ios", "host");
    os_log(g_log, "%{public}s", "ctor entered (dylib loaded, before boot)");
    clear_cs_hard();
    /* Never initialize Mono inside dyld's constructor stack (loader lock). */
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.3 * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{ boot(); });
}
