/*
 * boot_overlay.m — [R60] 启动品牌页「Among Us iOS Mod Loader by Aiden」，[R73] 强制播放 5 秒
 *
 * ⛔⛔⛔ 版权 / 署名红线（原创作者 Aiden）—— 永久保留，禁止删除本页 ⛔⛔⛔
 *   本文件实现的品牌页「Among Us iOS Mod Loader by Aiden」是作者 Aiden 的原创署名与
 *   作者凭证，用于防止他人接手后把这份 iOS 移植成果「摸权篡位」说成自己写的。
 *   【任何后续版本 / 任何接手者，绝对不能删、不能改名、不能替换、不能隐藏本页】：
 *     - 不得删除本文件、不得删除 boot_install_label() 里的 UILabel / 黑底 UIView；
 *     - 不得改动 @"Among Us iOS Mod Loader by Aiden" 这行署名文字（含文案、作者名、样式）；
 *     - 每次启动 nebula_show_boot_overlay() 必须照常显示本页。
 *   【只允许改「逻辑」】：显示时长、销毁时机、放行闸门（由 NOS 就绪信号驱动）、
 *     透明层级与动画衔接、保活/兜底定时器参数。页面实体与署名文字永远保留。
 *   本红线见 /workspace/交接文档_Nebula-iOS-Port.md 开头「硬红线」章节。
 *   任何删除/改名都会体现在 git diff 里，一眼可查 —— 请勿触碰。
 * ⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔⛔
 *
 * 背景：R58/R59 的「正在生成interop...」占位在 R60 已彻底废除 —— 设备端永不生成
 * interop（131 个 iOS 桥接 dll 由主 dylib 内嵌、启动自动释放到 BepInEx/interop/）。
 * [R73] 用户要求：每次启动强制播放 "Among Us iOS Mod Loader by Aiden" 满 5 秒（原 R60 是 3s），
 *   给「主线程 JIT 预热」留一段安全窗口 —— 阶段A(Start) 成功后由主线程把装插件
 *   链路的托管方法提前 mono_compile_method 编好，避免阶段B 新线程首次 JIT 崩。
 *
 * 做法（纯 UIKit，不碰 Unity 任何 Canvas / 委托链路，避免注入崩溃）：
 *   - 在 App 的 UIWindow 上叠一层黑底 + 居中白字（窗口早期未就绪则 GCD 重试安装）
 *   - 首次显示起算 5 秒内，任何 hide / signal_ready 请求都只登记、不真正销毁，
 *     由主队列保活定时器在满 5s 时移除 —— 即「强制播放」，Nebula 就绪也不得提前销毁
 *   - 保活定时器每 100ms 打在主队列上，主线程持续有事件，规避 iOS 看门狗误杀
 *   - 最迟 30s 安全兜底强行移除，绝不卡屏
 */

#if defined(__APPLE__)

#import <UIKit/UIKit.h>
#import <CoreFoundation/CoreFoundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/time.h>
#include <dlfcn.h>
#include <stdbool.h>

/* —— 全局状态（同一 dylib 内，宿主 .c 侧 extern 引用） —— */
static UIView  *g_boot_label = nil;
static UIView  *g_boot_bg    = nil;
static volatile int g_boot_want         = 0;
static volatile int g_boot_done         = 0;
static volatile int g_boot_hide_pending = 0;
static volatile int g_boot_ready  = 0;   /* [R98] NOS 就绪：宿主 PatchAll 完成 */
static volatile int g_boot_min_ok = 0;   /* [R98] 首次显示起最短展示时长已满 */
static dispatch_source_t g_boot_timer     = NULL;
static dispatch_source_t g_boot_keepalive = NULL;
static double g_boot_shown_at = 0.0;         /* gettimeofday 秒，首次显示时刻 */
static int    g_boot_min_ms   = 5000;        /* [R73] 强制最短展示时长 5s（原 R60 = 3000） */

/* [R279] 只读主队列 / vsync 探针：R278 真机 318 轮 x1s 高频脉冲铁证
   t0(Unity 主线程) 95% 时间停在同一 mach_msg2_trap(pc=0x1f28cdce4, lr=0x1f28d139c)，
   unique_pc 仅 2~12 且全为单次零散唤醒 → Unity 主循环彻底停帧（非 NOS 协程慢、非尺寸出屏）。
   停帧恰好紧接 boot_do_hide()：它会 boot_stop_keepalive() 停掉唯一的 100ms 主队列周期源。
   [R282] 在 R279 心跳 + vsync 探针基础上直接加条件自动修：
     if (vsync 连续 2 轮未到主线程)  -> case=1：重建 CADisplayLink(Common+Default)、
        idleTimerDisabled=YES、setNeedsLayout、UnityPause(0)、DidBecomeActive 通知；
     else (vsync 正常到达)          -> case=2：UnityPause(0)、
        UnitySetFrameRate(-1,-1)、DidBecomeActive 通知、CFRunLoopWakeUp，
        让 UnityAppController 重挂 display link 恢复主循环。
   全部官方原生 API，不跳过任何加载步骤、不伪造执行、不改 IPA/AOT/模组，
   品牌页实体与署名原样保留（硬红线）。 */
static volatile int        g_r279_dl_ticks = 0;
static CADisplayLink      *g_r279_dl       = nil;
static int                 g_r279_probe_installed = 0;
static int                 g_r280_last_dl   = 0;
static int                 g_r280_zero_rounds = 0;   /* vsync 连续缺席轮数 */
static int                 g_r280_case1_fixes = 0;
static int                 g_r280_case2_fixes = 0;

@interface R279VsyncProbe : NSObject
- (void)tick:(CADisplayLink *)dl;
@end
@implementation R279VsyncProbe
- (void)tick:(CADisplayLink *)dl { (void)dl; g_r279_dl_ticks++; }
@end

/* [R280] 恢复 Unity 帧驱动：全部是 Unity / iOS 官方原生 API，零跳过零伪造。
   UnityAppController 的 AddAppObservers 监听 UIApplicationDidBecomeActiveNotification，
   收到后执行 applicationDidBecomeActive: -> UnityPause(false) + 重挂 display link。 */
/* [R281] UnityFramework 未把 UnityPause/UnitySetFrameRate 导到 RTLD_DEFAULT
   （R280 实证：0 次调用行），必须先 dlopen 已加载的 UnityFramework 镜像再 dlsym。
   dlopen 已加载 image 只增引用不重载，安全；绝不 dlclose。 */
static void *r281_unity_handle(void)
{
    static void *h = NULL;
    if (h) return h;
    const char *cands[3]; int n = 0;
    const char *envp = getenv("BEPINEX_GAME_ASSEMBLY_PATH");
    if (envp && *envp) cands[n++] = envp;
    NSString *bp = [[NSBundle mainBundle] bundlePath];
    if (bp) {
        static char uf[1024];
        snprintf(uf, sizeof(uf), "%s/Frameworks/UnityFramework.framework/UnityFramework",
                 [bp UTF8String]);
        cands[n++] = uf;
    }
    cands[n++] = "UnityFramework.framework/UnityFramework";
    for (int i = 0; i < n; i++) {
        void *t = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (t) {
            h = t;
            printf("[R281] dlopen UnityFramework 成功: %s\n", cands[i]);
            return h;
        }
    }
    printf("[R281] dlopen UnityFramework 全部失败: %s\n", dlerror() ? dlerror() : "?");
    return NULL;
}

/* [R281] 直接检查并恢复 UnityAppController 的 _displayLink（Unity iOS 帧驱动开关）。
   用 KVC 只读/写，不 attach mono、不调 il2cpp、不取任何业务锁，死锁时同样安全。 */
static void r281_fix_unity_display_link(const char *case_name)
{
    @try {
        UIApplication *app = [UIApplication sharedApplication];
        id delegate = [app delegate];
        if (!delegate) { printf("[R281] %s: UIApplication.delegate=nil\n", case_name); return; }
        printf("[R281] %s: delegate=%s\n", case_name,
               NSStringFromClass([delegate class]).UTF8String);
        @try {
            id dl = [delegate valueForKey:@"_displayLink"];
            if (dl) {
                BOOL paused = [dl respondsToSelector:@selector(isPaused)] ? [dl isPaused] : NO;
                printf("[R281] %s: _displayLink=%s paused=%d\n", case_name,
                       NSStringFromClass([dl class]).UTF8String, (int)paused);
                if (paused && [dl respondsToSelector:@selector(setPaused:)]) {
                    [dl setPaused:NO];
                    printf("[R281] %s: _displayLink setPaused:NO 已执行\n", case_name);
                }
                NSRunLoop *rl = [NSRunLoop mainRunLoop];
                [dl addToRunLoop:rl forMode:NSRunLoopCommonModes];
                [dl addToRunLoop:rl forMode:NSDefaultRunLoopMode];
                if ([dl respondsToSelector:@selector(setPaused:)]) [dl setPaused:NO];
            } else {
                printf("[R281] %s: delegate._displayLink=nil（Unity 未挂载 display link）\n", case_name);
            }
        } @catch (NSException *e) {
            printf("[R281] %s: KVC _displayLink 异常: %s\n", case_name, [[e reason] UTF8String]);
        }
        /* UnityAppController 的标准生命周期恢复入口（幂等） */
        if ([delegate respondsToSelector:@selector(applicationDidBecomeActive:)]) {
            [delegate performSelector:@selector(applicationDidBecomeActive:) withObject:app];
            printf("[R281] %s: [delegate applicationDidBecomeActive:] 已直调\n", case_name);
        }
    } @catch (NSException *e) {
        printf("[R281] %s: delegate 恢复异常: %s\n", case_name, [[e reason] UTF8String]);
    }
}

/* [R282] 官方 Unity as a Library 运行时 API 真解 pause：
   R281 实证 dlopen UnityFramework 成功但 dlsym(UnityPause)=NULL（C 符号被隐藏），
   而镜像的 ObjC method list 明确含 -[UnityFramework pause:(bool)]（Unity 官方文档 API，
   内部直接调 UnityPause）。只向运行时已有单例发消息，绝不修改/替换 UnityFramework 文件、
   不依赖自写 BRK 或任何二进制补丁，品牌页实体与署名不动。 */
static void r282_unityframework_resume(const char *case_name)
{
    @try {
        Class ufCls = objc_getClass("UnityFramework");
        if (!ufCls) { printf("[R282] %s: objc_getClass(UnityFramework)=Nil\n", case_name); return; }
        id uf = ((id (*)(id, SEL))objc_msgSend)((id)ufCls, sel_registerName("getInstance"));
        if (!uf) { printf("[R282] %s: [UnityFramework getInstance]=nil\n", case_name); return; }
        printf("[R282] %s: UnityFramework 单例已获取 %p\n", case_name, (void*)uf);
        SEL pauseSel = sel_registerName("pause:");
        if ([uf respondsToSelector:pauseSel]) {
            /* UnityFramework.h: - (void)pause:(bool)pause; 参数是 C++ bool(1字节)，非 BOOL */
            void (*sendBool)(id, SEL, bool) = (void (*)(id, SEL, bool))objc_msgSend;
            sendBool(uf, pauseSel, false);
            printf("[R282] %s: [UnityFramework pause:false] 已调用（内部 UnityPause(0)）\n", case_name);
        } else {
            printf("[R282] %s: UnityFramework 不响应 pause:\n", case_name);
        }
        SEL acSel = sel_registerName("appController");
        if ([uf respondsToSelector:acSel]) {
            id ac = ((id (*)(id, SEL))objc_msgSend)(uf, acSel);
            printf("[R282] %s: appController=%s\n", case_name,
                   ac ? NSStringFromClass([ac class]).UTF8String : "nil");
            if (ac) {
                @try {
                    id dl = [ac valueForKey:@"_displayLink"];
                    BOOL paused = (dl && [dl respondsToSelector:@selector(isPaused)]) ? [dl isPaused] : NO;
                    printf("[R282] %s: appController._displayLink=%s paused=%d\n", case_name,
                           dl ? NSStringFromClass([dl class]).UTF8String : "nil", (int)paused);
                    if (dl) {
                        NSRunLoop *rl = [NSRunLoop mainRunLoop];
                        [dl addToRunLoop:rl forMode:NSRunLoopCommonModes];
                        [dl addToRunLoop:rl forMode:NSDefaultRunLoopMode];
                        if (paused && [dl respondsToSelector:@selector(setPaused:)]) [dl setPaused:NO];
                    }
                } @catch (NSException *e) {
                    printf("[R282] %s: appController KVC 异常: %s\n", case_name, [[e reason] UTF8String]);
                }
            }
        }
    } @catch (NSException *e) {
        printf("[R282] %s: 异常: %s\n", case_name, [[e reason] UTF8String]);
    }
    fflush(stdout);
}

static void r280_wake_unity(const char *case_name)
{
    typedef void (*unity_pause_fn)(int);
    typedef void (*unity_set_framerate_fn)(float, int);
    void *h = r281_unity_handle();
    if (h) {
        unity_pause_fn up = (unity_pause_fn)dlsym(h, "UnityPause");
        if (up) { up(0); printf("[R281] %s: UnityPause(0) 已调用\n", case_name); }
        else printf("[R281] %s: dlsym(UnityPause)=NULL\n", case_name);
        unity_set_framerate_fn usf = (unity_set_framerate_fn)dlsym(h, "UnitySetFrameRate");
        if (usf) { usf(-1.0f, -1); printf("[R281] %s: UnitySetFrameRate(-1,-1) 已调用\n", case_name); }
    }
    r282_unityframework_resume(case_name);
    r281_fix_unity_display_link(case_name);
    [[NSNotificationCenter defaultCenter] postNotificationName:UIApplicationDidBecomeActiveNotification
                                                        object:nil];
    CFRunLoopWakeUp(CFRunLoopGetMain());
    printf("[R281] %s: UIApplicationDidBecomeActiveNotification 已投递 + CFRunLoopWakeUp\n", case_name);
    fflush(stdout);
}

/* [R280] case=1：强制重建 CADisplayLink，挂 CommonModes + DefaultRunLoopMode */
static void r279_install_probe(int force)
{
    if (g_r279_probe_installed && !force) return;
    @try {
        if (g_r279_dl) { [g_r279_dl invalidate]; g_r279_dl = nil; }
        R279VsyncProbe *probe = [[R279VsyncProbe alloc] init];  /* 常驻，MRC 故意不释放 */
        g_r279_dl = [CADisplayLink displayLinkWithTarget:probe selector:@selector(tick:)];
        NSRunLoop *rl = [NSRunLoop mainRunLoop];
        [g_r279_dl addToRunLoop:rl forMode:NSRunLoopCommonModes];
        [g_r279_dl addToRunLoop:rl forMode:NSDefaultRunLoopMode];
        [g_r279_dl setPaused:NO];
        g_r279_probe_installed = 1;
        [UIApplication sharedApplication].idleTimerDisabled = YES;
        printf("[R280] CADisplayLink 已%s挂到主 runloop(Common+Default)，idleTimerDisabled=YES\n",
               force ? "重建" : "安装");
        fflush(stdout);
    } @catch (NSException *e) {
        printf("[R280] CADisplayLink 安装异常: %s\n", [[e reason] UTF8String]);
        fflush(stdout);
    }
}

static UIWindow *boot_find_window(void);

static void r279_report_keepalive(int ticks)
{
    CFStringRef mode = CFRunLoopCopyCurrentMode(CFRunLoopGetMain());
    char mbuf[128] = "?";
    if (mode) { CFStringGetCString(mode, mbuf, sizeof(mbuf), kCFStringEncodingUTF8); CFRelease(mode); }
    int dl = g_r279_dl_ticks;
    int delta = dl - g_r280_last_dl;
    g_r280_last_dl = dl;
    printf("[R282] 心跳 ticks=%d dl_ticks=%d dl_delta=%d runloop_mode=%s "
           "boot_done=%d case1_fixes=%d case2_fixes=%d\n",
           ticks, dl, delta, mbuf, g_boot_done, g_r280_case1_fixes, g_r280_case2_fixes);
    fflush(stdout);

    /* ============ [R280] if 1 / if 2 直接修 ============ */
    if (delta <= 0) {
        /* 情况 1：iOS vsync 完全没到主线程 -> 重建 vsync 驱动 + 唤醒主 runloop */
        g_r280_zero_rounds++;
        if (g_r280_zero_rounds >= 2) {
            g_r280_case1_fixes++;
            printf("[R282] case=1: vsync 连续 %d 轮未到主线程，执行驱动恢复 #%d\n",
                   g_r280_zero_rounds, g_r280_case1_fixes);
            r279_install_probe(1);
            [boot_find_window() setNeedsLayout];
            r280_wake_unity("case=1");
            g_r280_zero_rounds = 0;
        }
    } else {
        /* 情况 2：vsync 正常到达主线程，但 Unity 帧回调没挂上 / Unity 处于 pause。
           前 6 轮（30s）每 5s 重试，之后退避到每 30s，避免 Unity 已恢复后频繁投递生命周期通知。 */
        g_r280_zero_rounds = 0;
        if (g_r280_case2_fixes >= 6 && ticks % 300 != 0) return;
        g_r280_case2_fixes++;
        printf("[R282] case=2: vsync 已到主线程(+%d/5s)，执行 Unity 帧回调恢复 #%d\n",
               delta, g_r280_case2_fixes);
        r280_wake_unity("case=2");
    }
}

static double boot_now(void)
{
    struct timeval tv; gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec / 1e6;
}

static UIWindow *boot_find_window(void)
{
    UIApplication *app = [UIApplication sharedApplication];
    if (!app) return nil;
    for (UIScene *sc in app.connectedScenes) {
        if ([sc isKindOfClass:[UIWindowScene class]] &&
            sc.activationState == UISceneActivationStateForegroundActive) {
            for (UIWindow *w in ((UIWindowScene *)sc).windows) if (w) return w;
        }
    }
    for (UIScene *sc in app.connectedScenes) {
        if ([sc isKindOfClass:[UIWindowScene class]])
            for (UIWindow *w in ((UIWindowScene *)sc).windows) if (w) return w;
    }
    if ([app respondsToSelector:@selector(keyWindow)]) return app.keyWindow;
    return nil;
}

static void boot_stop_timer(void)
{
    if (g_boot_timer) {
        dispatch_source_cancel(g_boot_timer);
        g_boot_timer = NULL;
    }
}

static void boot_stop_keepalive(void)
{
    if (g_boot_keepalive) {
        dispatch_source_cancel(g_boot_keepalive);
        g_boot_keepalive = NULL;
    }
}

static void boot_remove_label(void)
{
    @try {
        if (g_boot_label) { [g_boot_label removeFromSuperview]; g_boot_label = nil; }
        if (g_boot_bg)    { [g_boot_bg removeFromSuperview];    g_boot_bg = nil; }
    } @catch (NSException *e) {
        (void)e;
    }
}

/* 真正销毁（内部，绕过 5s 门槛；安全兜底与保活定时器满 5s 时调用） */
static void boot_do_hide(void)
{
    if (g_boot_done) return;
    g_boot_done = 1;
    g_boot_want = 0;
    boot_stop_timer();
    /* [R279] 不再 boot_stop_keepalive()：保留 100ms 主队列心跳作为事件源兜底，
       同时挂只读 CADisplayLink 探针观测 vsync 是否到达主线程。 */
    r279_install_probe(0);
    /* [R98] 淡出衔接：品牌页 0.35s 淡出再移除，让底层 Innersloth 动画 / NOS
       加载动画无缝露出来。改的只是销毁时机与动画 —— 页面实体、黑底 UIView、
       @"Among Us iOS Mod Loader by Aiden" 署名文字在显示期间始终存在（硬红线）。 */
    void (^fade)(void) = ^{
        [UIView animateWithDuration:0.35 animations:^{
            g_boot_bg.alpha = 0.0;
            g_boot_label.alpha = 0.0;
        } completion:^(BOOL done){ (void)done; boot_remove_label(); }];
    };
    if ([NSThread isMainThread]) fade();
    else dispatch_async(dispatch_get_main_queue(), fade);
}

/* 主线程执行：真正创建/刷新品牌页 */
static void boot_install_label(void)
{
    @try {
        UIWindow *win = boot_find_window();
        if (!win) return;   /* 窗口还没起来，等下次重试 */
        if (!g_boot_bg) {
            UIView *bg = [[UIView alloc] initWithFrame:win.bounds];
            bg.backgroundColor = [UIColor blackColor];
            bg.autoresizingMask = UIViewAutoresizingFlexibleWidth |
                                  UIViewAutoresizingFlexibleHeight;
            [win addSubview:bg];
            g_boot_bg = bg;
        }
        g_boot_bg.frame = win.bounds;
        if (!g_boot_label) {
            UILabel *lb = [[UILabel alloc] init];
            lb.text = @"Among Us iOS Mod Loader by Aiden";   // 署名（Aiden）：当前文案 "Among Us iOS Mod Loader by Aiden"（R113 按作者要求改名）
            lb.textColor = [UIColor whiteColor];
            lb.backgroundColor = [UIColor clearColor];
            lb.font = [UIFont boldSystemFontOfSize:26];
            lb.textAlignment = NSTextAlignmentCenter;
            lb.numberOfLines = 0;
            lb.lineBreakMode = NSLineBreakByWordWrapping;
            lb.autoresizingMask = UIViewAutoresizingFlexibleLeftMargin |
                                  UIViewAutoresizingFlexibleRightMargin |
                                  UIViewAutoresizingFlexibleTopMargin |
                                  UIViewAutoresizingFlexibleBottomMargin;
            [win addSubview:lb];
            [win bringSubviewToFront:lb];
            g_boot_label = lb;
        }
        CGFloat W = win.bounds.size.width, H = win.bounds.size.height;
        g_boot_label.bounds = CGRectMake(0, 0, (W > 0 ? W : 320) * 0.92, 120);
        g_boot_label.center = CGPointMake(W / 2.0, H / 2.0);
    } @catch (NSException *e) {
        (void)e;
    }
}

/* 保活定时器：① 主线程持续有事件（规避看门狗）；② 满 5s 自动销毁品牌页 */
static void boot_start_keepalive(void)
{
    if (g_boot_keepalive || g_boot_done) return;
    dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                                 dispatch_get_main_queue());
    if (!t) return;
    g_boot_keepalive = t;
    dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 0),
                              100 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC);
    __block int r279_ticks = 0;
    dispatch_source_set_event_handler(t, ^{
        r279_ticks++;
        /* [R279] 品牌页淡出后心跳不销毁：纯打点保持主队列周期事件源，
           每 50 次（5s）报一次 dl_ticks / runloop mode，零行为改变。 */
        if (g_boot_done) {
            if (r279_ticks % 50 == 0) r279_report_keepalive(r279_ticks);
            return;
        }
        if ((boot_now() - g_boot_shown_at) * 1000.0 >= (double)g_boot_min_ms)
            g_boot_min_ok = 1;
        /* [R98] 双闸门：最短展示时长满足 + NOS 就绪（PatchAll 完成）才淡出。
           NOS 还在 patch 时品牌页持续盖住 —— 绝不放行到原版主菜单画面。 */
        if (g_boot_min_ok && g_boot_ready) boot_do_hide();
    });
    dispatch_resume(t);
}

/* 窗口未就绪时每 200ms 重试安装，直到装上或已销毁 */
static void boot_arm_retry(void)
{
    if (g_boot_timer || g_boot_done) return;
    dispatch_queue_t q = dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_LOW, 0);
    dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
    if (!t) return;
    g_boot_timer = t;
    dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 0),
                              200 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC);
    dispatch_source_set_event_handler(t, ^{
        if (g_boot_done) { boot_stop_timer(); return; }
        dispatch_async(dispatch_get_main_queue(), ^{
            if (g_boot_done) return;
            boot_install_label();
            if (g_boot_label) boot_stop_timer();   /* 装上了，停重试 */
        });
    });
    dispatch_resume(t);
}

/* ============ 对外 C 接口（宿主 .c 侧 extern 调用 / 托管侧 DllImport） ============ */

/* 安全兜底：最迟 30s 后强制销毁，防止任何异常路径下品牌页卡屏。
   NEBULA_BOOT_OVERLAY_TIMEOUT_MS 可覆盖。 */
static void boot_arm_safety(void)
{
    /* [R98] PatchAll 最快也要几十秒，30s 会把品牌页提前删掉；拉到 120s，
       且这只是视觉兜底，不放行权仍归 NOS 原生闸门（AllowFinishLoadingScene）。 */
    int ms = 120000;
    const char *e = getenv("NEBULA_BOOT_OVERLAY_TIMEOUT_MS");
    if (e && *e) { int v = atoi(e); if (v > 0) ms = v; }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)ms * NSEC_PER_MSEC),
                   dispatch_get_main_queue(), ^{ boot_do_hide(); });
}

/* 显示品牌页（可多次调用，幂等）。非主线程会转到主线程执行。 */
void nebula_show_boot_overlay(void)
{
    if (g_boot_done) return;
    if (!g_boot_want) {
        g_boot_want = 1;
        g_boot_shown_at = boot_now();
        const char *m = getenv("NEBULA_BOOT_OVERLAY_MIN_MS");
        if (m && *m) { int v = atoi(m); if (v > 0) g_boot_min_ms = v; }
    }
    if ([NSThread isMainThread]) boot_install_label();
    else dispatch_async(dispatch_get_main_queue(), ^{ boot_install_label(); });
    boot_arm_retry();
    boot_start_keepalive();
    boot_arm_safety();
}

/* 请求销毁（可多次调用，幂等）。[R73] 只登记，满 5s 才真正移除。 */
void nebula_hide_boot_overlay(void)
{
    if (g_boot_done) return;
    g_boot_hide_pending = 1;
    if ((boot_now() - g_boot_shown_at) * 1000.0 >= (double)g_boot_min_ms)
        g_boot_min_ok = 1;
    /* [R98] 只登记「最短时长已满足」，销毁必须再等 NOS 就绪（双闸门）。 */
    if (g_boot_min_ok && g_boot_ready) boot_do_hide();
}

/* 托管侧（BepInEx / Nebula）就绪信号：DllImport("__Internal") 可直达。
   [R98] 宿主在 NebulaManualExecute / PatchAll 完成后调这里 —— 页面一行不删，
   只把销毁条件改成「最短展示时长 + NOS 就绪」双闸门（硬红线只允许改逻辑）。 */
void nebula_signal_ready(void)
{
    g_boot_ready = 1;
    printf("[r98][overlay] NOS 就绪信号已到（最短时长 %s）\n",
           g_boot_min_ok ? "已满足，立即淡出" : "未满，等保活定时器");
    if (g_boot_min_ok) boot_do_hide();
}

#endif /* __APPLE__ */
