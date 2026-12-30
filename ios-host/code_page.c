/*
 * iceInEx — native code-page primitives
 *
 * Shared low-level implementation for the entire loading chain:
 *   - Dobby patched source (execute-only __TEXT_EXEC hook)
 *   - MonoMod.RuntimeDetour DetourNativeIOSPlatform (HarmonyX native detours)
 *   - Il2CppInterop runtime (metadata / icall code-page access)
 *
 * Strategy (verified on-device in AUI-Mod-Loader, no brk / no debugger stub):
 *   * vm_read / vm_read_overwrite reads execute-only (APRR) source pages.
 *   * Signed __TEXT pages carry max_protection without VM_PROT_WRITE. A whole
 *     page is converted once to an anonymous page (vm_read -> thread freeze ->
 *     vm_deallocate -> mach_vm_map FIXED RW/max=RWX -> copy back -> restore RX).
 *   * Anonymous pages are flipped RW (write window, W^X) then back to RX.
 *   * Trampolines use MAP_JIT with runtime-probed write/execute route.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <mach/mach.h>
#include <mach/vm_region.h>
#include <mach/vm_statistics.h>
#include <mach/thread_act.h>
#include <libkern/OSCacheControl.h>

#ifndef VM_REGION_SUBMAP_INFO_COUNT_64
#define VM_REGION_SUBMAP_INFO_COUNT_64 \
    ((mach_msg_type_number_t)(sizeof(struct vm_region_submap_info_64) / sizeof(natural_t)))
#endif

__attribute__((visibility("default")))
void BepInEx6IOS_FlushICache(void *addr, int size);

/* iOS SDK omits mach_vm.h in some toolchains; declare the entry points we need. */
extern kern_return_t mach_vm_region_recurse(vm_map_t target_task,
                                            mach_vm_address_t *address,
                                            mach_vm_size_t *size,
                                            natural_t *nesting_depth,
                                            vm_region_recurse_info_t info,
                                            mach_msg_type_number_t *infoCnt);
extern kern_return_t mach_vm_protect(vm_map_t target_task,
                                     mach_vm_address_t address,
                                     mach_vm_size_t size,
                                     boolean_t set_maximum,
                                     vm_prot_t new_protection);
extern kern_return_t mach_vm_map(vm_map_t target_task,
                                 mach_vm_address_t *initial_address,
                                 mach_vm_size_t size,
                                 mach_vm_offset_t mask,
                                 int flags,
                                 mem_entry_name_port_t object,
                                 memory_object_offset_t offset,
                                 boolean_t copy,
                                 vm_prot_t cur_protection,
                                 vm_prot_t max_protection,
                                 vm_inherit_t inheritance);

static int g_code_page_size = 0;
static int code_page_size(void) {
    if (!g_code_page_size) g_code_page_size = getpagesize();
    return g_code_page_size;
}

static volatile int g_freeze_depth = 0;

/* Microsecond thread-freeze covering only the page-table swap / write window. */
typedef struct {
    thread_t *threads;
    mach_msg_type_number_t count;
    thread_t self;
    int active;
} code_freeze_t;

static void code_freeze_begin(code_freeze_t *f) {
    memset(f, 0, sizeof(*f));
    if (__sync_add_and_fetch(&g_freeze_depth, 1) != 1) return;
    kern_return_t kr = task_threads(mach_task_self(), &f->threads, &f->count);
    if (kr != KERN_SUCCESS) {
        f->threads = NULL;
        f->count = 0;
        return;
    }
    f->self = mach_thread_self();
    for (mach_msg_type_number_t i = 0; i < f->count; i++)
        if (f->threads[i] != f->self) thread_suspend(f->threads[i]);
    f->active = 1;
}

static void code_freeze_end(code_freeze_t *f) {
    if (f->active) {
        for (mach_msg_type_number_t i = 0; i < f->count; i++)
            if (f->threads[i] != f->self) thread_resume(f->threads[i]);
    }
    if (f->self != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), f->self);
    if (f->threads)
        vm_deallocate(mach_task_self(), (vm_address_t)f->threads,
                      f->count * sizeof(thread_t));
    __sync_sub_and_fetch(&g_freeze_depth, 1);
}

/* vm_read_overwrite works on APRR execute-only pages; CPU loads do not. */
__attribute__((visibility("default")))
int BepInEx6IOS_ReadCode(void *src, uint8_t *dst, int size) {
    if (size <= 0) return 0;
    vm_size_t out = 0;
    kern_return_t kr = vm_read_overwrite(mach_task_self(),
                                        (vm_address_t)(uintptr_t)src,
                                        (vm_size_t)size,
                                        (vm_address_t)(uintptr_t)dst,
                                        &out);
    if (kr != KERN_SUCCESS || out != (vm_size_t)size) {
        fprintf(stderr, "[iceInEx] ReadCode FAILED %p size=%d kr=%d out=%lu\n",
                src, size, (int)kr, (unsigned long)out);
        return -1;
    }
    return 0;
}

/* Returns 0 if [page, page+pagesize) is writable at the moment. */
static int page_info(void *page, vm_prot_t *cur, vm_prot_t *maxprot) {
    struct vm_region_submap_info_64 info;
    mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
    mach_vm_address_t a = (mach_vm_address_t)(uintptr_t)page;
    mach_vm_size_t sz = 0;
    natural_t depth = 0;
    kern_return_t kr = mach_vm_region_recurse(mach_task_self(), &a, &sz, &depth,
                                             (vm_region_recurse_info_t)&info, &cnt);
    if (kr != KERN_SUCCESS || info.is_submap) return -1;
    *cur = info.protection;
    *maxprot = info.max_protection;
    return 0;
}

/* R200: signed code page -> anonymous page, or RX -> RW on an existing anon page. */
static int make_page_writable(void *page) {
    int ps = code_page_size();
    vm_prot_t cur = 0, maxprot = 0;
    if (page_info(page, &cur, &maxprot) != 0) return -1;
    if (cur & VM_PROT_WRITE) return 0;

    if (maxprot & VM_PROT_WRITE) {
        /* Already anonymous (max has W): strip X in the write window (strict W^X). */
        vm_prot_t want = (vm_prot_t)((maxprot & ~VM_PROT_EXECUTE) | VM_PROT_READ | VM_PROT_WRITE);
        code_freeze_t f;
        code_freeze_begin(&f);
        kern_return_t kr = mach_vm_protect(mach_task_self(), (mach_vm_address_t)(uintptr_t)page,
                                           (mach_vm_size_t)ps, FALSE, want);
        code_freeze_end(&f);
        return kr == KERN_SUCCESS ? 0 : -1;
    }

    /* Signed __TEXT page: read whole page via vm_read, swap PTE to anonymous RW. */
    uint8_t *saved = (uint8_t *)malloc((size_t)ps);
    if (!saved) return -1;
    vm_offset_t rd = 0;
    mach_msg_type_number_t rd_n = 0;
    kern_return_t kr = vm_read(mach_task_self(), (vm_address_t)(uintptr_t)page,
                               (vm_size_t)ps, &rd, &rd_n);
    if (kr != KERN_SUCCESS || rd_n < (mach_msg_type_number_t)ps) {
        if (rd) vm_deallocate(mach_task_self(), rd, rd_n);
        free(saved);
        return -1;
    }
    memcpy(saved, (const void *)rd, (size_t)ps);
    vm_deallocate(mach_task_self(), rd, rd_n);

    code_freeze_t f;
    code_freeze_begin(&f);
    kr = vm_deallocate(mach_task_self(), (vm_address_t)(uintptr_t)page, (vm_size_t)ps);
    if (kr == KERN_SUCCESS) {
        mach_vm_address_t mapped = (mach_vm_address_t)(uintptr_t)page;
        kr = mach_vm_map(mach_task_self(), &mapped, (mach_vm_size_t)ps, 0, VM_FLAGS_FIXED,
                         MEMORY_OBJECT_NULL, 0, FALSE,
                         VM_PROT_READ | VM_PROT_WRITE,
                         VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE,
                         VM_INHERIT_COPY);
        if (kr == KERN_SUCCESS && mapped == (mach_vm_address_t)(uintptr_t)page)
            memcpy(page, saved, (size_t)ps);
        else
            kr = KERN_FAILURE;
    }
    code_freeze_end(&f);
    free(saved);
    return kr == KERN_SUCCESS ? 0 : -1;
}

/* Restore strict R-X on an anonymous page; signed pages already are R-X. */
static int make_page_executable(void *page) {
    int ps = code_page_size();
    vm_prot_t cur = 0, maxprot = 0;
    if (page_info(page, &cur, &maxprot) != 0) return -1;
    if (!(cur & VM_PROT_WRITE)) return 0;
    vm_prot_t want = (vm_prot_t)((maxprot & ~VM_PROT_WRITE) | VM_PROT_READ | VM_PROT_EXECUTE);
    code_freeze_t f;
    code_freeze_begin(&f);
    kern_return_t kr = mach_vm_protect(mach_task_self(), (mach_vm_address_t)(uintptr_t)page,
                                       (mach_vm_size_t)ps, FALSE, want);
    code_freeze_end(&f);
    return kr == KERN_SUCCESS ? 0 : -1;
}

__attribute__((visibility("default")))
int BepInEx6IOS_MakeWritable(void *addr, int size) {
    int ps = code_page_size();
    uintptr_t start = (uintptr_t)addr & ~(uintptr_t)(ps - 1);
    uintptr_t end = ((uintptr_t)addr + (uintptr_t)size + ps - 1) & ~(uintptr_t)(ps - 1);
    for (uintptr_t p = start; p < end; p += (uintptr_t)ps)
        if (make_page_writable((void *)p) != 0) return -1;
    return 0;
}

__attribute__((visibility("default")))
int BepInEx6IOS_MakeExecutable(void *addr, int size) {
    int ps = code_page_size();
    uintptr_t start = (uintptr_t)addr & ~(uintptr_t)(ps - 1);
    uintptr_t end = ((uintptr_t)addr + (uintptr_t)size + ps - 1) & ~(uintptr_t)(ps - 1);
    for (uintptr_t p = start; p < end; p += (uintptr_t)ps)
        if (make_page_executable((void *)p) != 0) return -1;
    BepInEx6IOS_FlushICache(addr, size);
    return 0;
}

__attribute__((visibility("default")))
void BepInEx6IOS_FlushICache(void *addr, int size) {
    sys_icache_invalidate(addr, (size_t)size);
}

__attribute__((visibility("default")))
int BepInEx6IOS_WriteCode(void *addr, const uint8_t *src, int size) {
    if (size <= 0) return 0;
    if (BepInEx6IOS_MakeWritable(addr, size) != 0) return -1;
    memcpy(addr, src, (size_t)size);
    return BepInEx6IOS_MakeExecutable(addr, size);
}

/* MAP_JIT trampoline allocation. Route is chosen by the JIT smoke probe in host.c. */
extern int BepInEx6IOS_JitWriteRoute(void);
#define BEPINEX6_JIT_ROUTE_E 1 /* MAP_JIT(RW) -> write -> mprotect(R-X) */
#define BEPINEX6_JIT_ROUTE_A 2 /* MAP_JIT(R-X) -> mach_vm_write */

__attribute__((visibility("default")))
void *BepInEx6IOS_AllocTrampoline(int size) {
    int ps = code_page_size();
    size_t len = ((size_t)size + ps - 1) & ~(size_t)(ps - 1);
    if (len < (size_t)ps) len = (size_t)ps;
    int route = BepInEx6IOS_JitWriteRoute();
    int prot = (route == BEPINEX6_JIT_ROUTE_E) ? (PROT_READ | PROT_WRITE)
                                               : (PROT_READ | PROT_EXEC);
    void *p = mmap(NULL, len, prot, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) return NULL;
    sys_icache_invalidate(p, len);
    return p;
}

__attribute__((visibility("default")))
void BepInEx6IOS_FreeTrampoline(void *ptr, int size) {
    if (!ptr) return;
    int ps = code_page_size();
    size_t len = ((size_t)size + ps - 1) & ~(size_t)(ps - 1);
    munmap(ptr, len < (size_t)ps ? (size_t)ps : len);
}

/* Write to a trampoline allocated by AllocTrampoline (or to a code page). */
__attribute__((visibility("default")))
int BepInEx6IOS_WriteTrampoline(void *addr, const uint8_t *src, int size) {
    if (size <= 0) return 0;
    vm_prot_t cur = 0, maxprot = 0;
    if (page_info(addr, &cur, &maxprot) == 0 && (cur & VM_PROT_WRITE))
        return (memcpy(addr, src, (size_t)size), 0);
    if (BepInEx6IOS_JitWriteRoute() == BEPINEX6_JIT_ROUTE_A) {
        kern_return_t kr = vm_write(mach_task_self(), (vm_address_t)(uintptr_t)addr,
                                    (vm_offset_t)(uintptr_t)src, (mach_msg_type_number_t)size);
        if (kr == KERN_SUCCESS) {
            sys_icache_invalidate(addr, (size_t)size);
            return 0;
        }
    }
    return BepInEx6IOS_WriteCode(addr, src, size);
}

/* Finalize a trampoline for execution (W^X: R-X only). */
__attribute__((visibility("default")))
int BepInEx6IOS_SealTrampoline(void *addr, int size) {
    return BepInEx6IOS_MakeExecutable(addr, size);
}

/* ---------------------------------------------------------------------------
 * AAPCS64 native -> managed trampoline bridge (see aapcs64_stub.S)
 *
 * ret_class:
 *   0 primitive    - return value stays in x0 / v0 (managed entry returns it)
 *   1 sret         - caller passes indirect result buffer in x8, returned in x8
 *   2 HFA_F32      - 1..4 floats returned in v0.s[0]..v3.s[0]
 *   3 HFA_F64      - 1..2 doubles returned in v0.d[0]..v1.d[0]
 *   4 HFA_V128     - 128-bit vector returned in v0
 *   5 INT_PAIR     - <=16 byte non-HFA aggregate returned in x0 / x1
 */
#define RET_PRIMITIVE   0
#define RET_SRET        1
#define RET_HFA_F32     2
#define RET_HFA_F64     3
#define RET_HFA_V128    4
#define RET_INT_PAIR    5

typedef struct {
    void *managed_entry;
    int ret_class;
    int ret_size;
} aapcs64_stub_config_t;

static __thread void *t_aapcs64_sret = NULL;

/* Called by aapcs64_stub.S with: w0=ret_class, w1=ret_size, x2=scratch, x3=caller x8. */
__attribute__((visibility("default")))
void BepInEx6IOS_StubEnter(int ret_class, int ret_size, void *scratch, void *caller_x8) {
    (void)ret_size;
    if (ret_class == RET_SRET) {
        t_aapcs64_sret = caller_x8;
    } else if (ret_class >= RET_HFA_F32) {
        memset(scratch, 0, 16);
        t_aapcs64_sret = scratch;
    } else {
        t_aapcs64_sret = NULL;
    }
}

__attribute__((visibility("default")))
void *BepInEx6IOS_GetSret(void) {
    return t_aapcs64_sret;
}

extern void BepInEx6IOS_Aapcs64Bridge(void);

static void emit_mov64(uint32_t *code, unsigned reg, uintptr_t value) {
    for (unsigned i = 0; i < 4; i++) {
        uint32_t part = (uint32_t)((value >> (16 * i)) & 0xFFFFu);
        uint32_t op = (i == 0) ? 0xD2800000u : 0xF2800000u; /* MOVZ / MOVK */
        code[i] = op | (i << 21) | (part << 5) | reg;
    }
}

__attribute__((visibility("default")))
void *BepInEx6IOS_CreateAapcs64Stub(void *managed_entry, int ret_class, int ret_size) {
    void *stub = BepInEx6IOS_AllocTrampoline(64);
    void *cfgmem = mmap(NULL, (size_t)code_page_size(), PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANON, -1, 0);
    if (!stub || cfgmem == MAP_FAILED) return NULL;
    aapcs64_stub_config_t *cfg = (aapcs64_stub_config_t *)cfgmem;
    cfg->managed_entry = managed_entry;
    cfg->ret_class = ret_class;
    cfg->ret_size = ret_size;

    uint32_t code[9];
    emit_mov64(code + 0, 17, (uintptr_t)cfg);
    emit_mov64(code + 4, 16, (uintptr_t)&BepInEx6IOS_Aapcs64Bridge);
    code[8] = 0xD61F0000u | (16u << 5); /* BR X16 */

    if (BepInEx6IOS_WriteTrampoline(stub, (const uint8_t *)code, sizeof(code)) != 0) {
        munmap(cfgmem, (size_t)code_page_size());
        BepInEx6IOS_FreeTrampoline(stub, sizeof(code));
        return NULL;
    }
    BepInEx6IOS_SealTrampoline(stub, sizeof(code));
    return stub;
}
