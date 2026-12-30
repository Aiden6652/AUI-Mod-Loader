/*
 * BepInEx6-iOS — Dobby two-stage API bridge
 *
 * Upstream BepInEx 6 IL2CPP detour (DobbyDetour / DobbyLib) uses:
 *   DobbyPrepare(target, replacement, &original) -> install hook
 *   DobbyCommit(original)                        -> no-op (installed in Prepare)
 *   DobbyDestroy(original)                       -> no-op (process lifetime)
 *
 * iOS execute-only (__TEXT_EXEC / APRR) support is fixed at the Dobby source
 * level by the patches under dobby/patches (rebuild_dobby_ios.sh), not here:
 *   - InstructionRelocationARM64.cc: vm_read for source instruction fetch
 *   - InterceptRouting.cpp:          vm_read for original prologue save
 *   - code-patch-tool-darwin.cc:     vm_read pages, R200 signed->anonymous
 *                                    page conversion, R216 self-write split,
 *                                    R213 vm_write read-back verify (no brk)
 *
 * This shim only adapts the API shape; it never touches page protections.
 */
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif
int DobbyHook(void *address, void *replace_func, void **origin_func);
#ifdef __cplusplus
}
#endif

#define IOS_MAX_HOOKS 1024
typedef struct { void *target; void *trampoline; } ios_hook_t;
static ios_hook_t g_hooks[IOS_MAX_HOOKS];
static unsigned g_hook_count = 0;

static int lookup(void *target, void **out) {
    for (unsigned i = 0; i < g_hook_count; i++) {
        if (g_hooks[i].target == target) {
            *out = g_hooks[i].trampoline;
            return 1;
        }
    }
    return 0;
}

static void remember(void *target, void *trampoline) {
    if (g_hook_count < IOS_MAX_HOOKS) {
        g_hooks[g_hook_count].target = target;
        g_hooks[g_hook_count].trampoline = trampoline;
        g_hook_count++;
    }
}

__attribute__((visibility("default")))
int DobbyPrepare(void *target, void *replace, void **prepared) {
    if (prepared) *prepared = target;
    void *saved = NULL;
    if (lookup(target, &saved)) {
        if (prepared) *prepared = saved;
        return 0;
    }
    void *origin = NULL;
    int rc = DobbyHook(target, replace, &origin);
    if (rc == 0 && origin) {
        remember(target, origin);
        if (prepared) *prepared = origin;
    }
    return rc;
}

__attribute__((visibility("default")))
int DobbyCommit(void *prepared) {
    (void)prepared;
    return 0;
}

__attribute__((visibility("default")))
int DobbyDestroy(void *address) {
    (void)address;
    return 0;
}
