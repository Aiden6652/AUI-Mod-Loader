# Ice star

> **현재 버전: R290 (2027-01-01, 개발 중, 배포 후보 없음)**
> iOS에서 단일 dylib를 주입해 AOT IL2CPP 게임에 BepInEx 6 관리형 체인과 HarmonyX 모드를 로드합니다.
> IPA 수정 없음, 모드 DLL 수정 없음, PC 네이티브 멀티플레이 변경 없음.

[简体中文](README.md) · [English](README.en.md)

## 범위

Ice star는 탈옥하지 않은 iOS를 위한 BepInEx/IL2CPP 모드 로드 호스트입니다. 게임 본체는 **AOT IL2CPP**이며 Mono가 아닙니다. 내장 arm64 MonoVM은 모드 IL에만 JIT를 제공하고, 게임 코드는 항상 Unity AOT 네이티브 코드로 실행됩니다. 모드 어셈블리는 한 줄도 수정하지 않으며 목표는 PC와 동일한 동작입니다.

자매 프로젝트 [iceInEx](https://github.com/Aiden6652/iceInEx)와의 관계: iceInEx는 공식 BepInEx 6 전체 로드 체인의 iOS 네이티브 포트입니다. 실기기 검증을 통과하면 그 로드 체인이 Ice star의 현재 체인을 대체합니다. 그 전까지 Ice star는 현재 체인을 계속 유지하고 개선합니다.

이 프로젝트는 로컬 클라이언트 기술 연구일 뿐이며 게임사 및 모드 제작자와 공식 관계가 없고 공식 서버를 건드리지 않습니다.

## 실기기 진행 상황

테스트 환경: iPad16,3 / iOS 18.6 / M4, JIT 활성화.

| 버전 | 핵심 결과 |
|---|---|
| R260 | AOT 역어셈블리로 원인 확정: 단일 `bl`이 탈취됨. `LR-4`에서 `bl imm26`을 디코드해 PC를 실제 목표로 보정하고 `LR`은 유지 |
| R261 | 모드 `LoadInternal` 최초 진입, `PatchAll seq=339 ok=330`; W^X 명령어 인출 fault 수렴 |
| R262 | 잘못된 분기 판정을 「PC와 `pc-4` 모두 읽을 수 있고 전부 0」으로 강화해 정상 AOT 프롤로그 오판 제거, `blr Xn` 지원 |
| R263 / R264 | 체인 시그널 핸들러에서 `vm_read_overwrite`가 UnityFramework `__TEXT`를 읽을 때 성공을 반환하지만 0을 채우는 문제 발견, 무조건 CPU 직독 `*(volatile uint32_t *)(lr-4)`로 전환 |
| R265 | 판정을 「PC 페이지 영구 실행 불가」로 확장; 실기기 `PatchAll seq=339 ok=330`, `Chainloader startup complete`, 명령어 인출 fault 13회 전부 자가 복구, 잘못된 분기 리디렉트 256회 성공하지만 256 상한 도달 |
| R266 | 잘못된 분기 상한 256 → 4096; Cecil 도구 추가로 `NativeClassPtr == 0`일 때 `Il2CppObjectBase.TryCast<T>` / `UnboxUnsafe<T>`가 `GetNativeClassPointer(typeof(T))`로 폴백하고 클래스 포인터를 기록 |
| R267 | 실기기에서 상한에 걸리지 않고 잘못된 분기 283회 리디렉트; `UnityAction`2.op_Addition`의 null `this` NRE 수정(`TryCast` / `Cast` / `UnboxUnsafe`에 `this == null → default(T)` 가드); PC가 UDF 데이터 페이지에 떨어지는 판단 기준 추가 |
| R268 | R267 IL 회귀 수정: null `this` 가드의 `brtrue`가 R266 `NativeClassPtr` 폴백 프리픽스를 건너뛰어 `TryCast[Object]` `ArgumentException`이 재발; 프리픽스를 먼저 삽입하고 가드의 `brtrue`를 프리픽스 진입점으로 연결, 최종 IL 레이아웃에서 스택 검증 재실행 |
| R269 | R268 실기기에서 관리자 계층 완전 통과(`Error loading [NebulaLoader]` 소멸); `(LR,target)` 잘못된 분기 쌍 반복 확인 추가로 4회 이후 PC 명령 바이트 의존 제거, 565회 후 포인터 데이터 페이지 낙착 누수 수정 |
| R270 | fault 핸들러 최상단으로 잘못된 분기 총괄 처리 통합: `x16/x17 == PC`, PC 이상 신호 5종(전부 0 / `max`에 X 없음 / 미매핑 / UDF / 확정 쌍), LR·대상 이미지 제한 제거, 대상이 일시적 W^X 창일 때 spin 재확인; `(LR,target)` 2회 이상 확정, 64슬롯, 확정 쌍은 4096 상한 면제 |
| R290 | R289 실기기 전체 스택이 `CoLoadNebula` 첫 프레임 NRE를 `UnityHelper.CreateObject` → `Transform.SetParent`로 확정. IL 역컴파일 결과 유일한 원인은 `GameObject::get_transform()`이 null 반환(interop `il2cpp_runtime_invoke` 0 반환, `RaiseExceptionIfNecessary(0)` 미예외). R290은 `UnityEngine.CoreModule.dll`의 `GameObject::.ctor(string)` / `::get_transform()`에 스택 중립 이름 기반 재해석 폴백 및 `[R290]` 포인터 로깅 추가, 정상 경로 무변경·UnityFramework 무수정·PC 연동 일치 |
| R291 | il2cpp_resolve_icall 직호출 및 호스트 nebula_diag_p/m 진단 도입; CI 통과했으나 icall 성공 분기가 원래 il2cpp_runtime_invoke로 fall-through(ctor 이중 생성, get_transform 결과 0 덮어쓰기)함을 자체 점검으로 발견, R294에서 수정 |
| R292 | R291 icall 성공 분기 fall-through 수정; 실기기 BUILD=bed5095에서 `get_transform icall=0x116e65410` 확인됐으나 `calli` 인자/함수포인터 압입 순서 반대로 SIGSEGV, R294에서 수정 |
| R293 | `calli` 인자/함수포인터 압입 순서 수정; 실기기 BUILD=4a4e643에서 icall이 실행됐으나 내부 `Il2CppExceptionWrapper` → SIGABRT, R294에서 원래 runtime_invoke 경로의 이름 기반 재해석으로 대체 |
| R294 | R290 실기기(BUILD=c0509d0)에서 baked NativeMethodInfoPtr는 비0이나 il2cpp_runtime_invoke와 이름 기반 재시도가 모두 0 반환(R245와 동일 계열: iOS icall methodPointer 미바인딩). R294은 `GameObject::.ctor(string)` / `::get_transform()`에서 il2cpp_resolve_icall로 네이티브 icall을 직접 얻어 calli 호출하고 호스트 `nebula_diag_p/m`(hlog) 진단 추가, 스킵·위조 없음·UnityFramework 무수정·PC 연동 일치 icall 성공 시 원래 invoke/R290 재시도 구간을 건너뛰어 ctor 이중 호출·결과 0 덮어쓰기 방지；R292b 실기기(BUILD=bed5095)에서 get_transform icall 확인·calli 스택 순서 반대 확인, R294에서 인자/함수포인터 압입 순서 대체(CLI calli는 포인터 최상단 요구)；icall 직호출 비활성화, `ldsfld NativeMethodInfoPtr_*` 후 가독성 검사로 0/읽기불가 시 `il2cpp_class_get_method_from_name` 재해석·정적 필드 재기록 후 원래 `il2cpp_runtime_invoke` 호출, 호스트 진단에 페이지 prot/max/share 추가 |
| R294b/c | Mach 필드 `sharing→shared` 수정으로 CI 컴파일 복구; R294c는 R125의 `vm_region_64` 판정(`a != page`가 region 중간의 정상 MethodInfo를 읽을 수 없다고 오판 → baked 비0인데 invoke=0·이름 기반 재시도도 0의 직접 원인)을 `vm_read_overwrite` 16바이트 실측으로 교체하고 페이지 속성 조회도 수정; CI `53140907728` / `53140907856` 통과, 스킵 없음·UnityFramework 미변경·PC 멀티플레이 동일 |
| R295 | R294c 실기기(`BUILD=2732157`)에서 R125 판정 버그 수정·baked MethodInfo `readable=1 methodPointer!=0` 확인, `CreateObject` NRE가 `UnityEngine.Object.op_Inequality`로 전진(R245 동일 계열). R295는 `nebula_method_resolve`를 추가해 `il2cpp_runtime_invoke` 진입 시 `methodPointer==0`을 IL2CPP 공식 이름 기반 API로 범용 리바인딩하고 `Object::op_Inequality/op_Equality`에 이름 기반 폴백 적용; 정상 경로 무변경·스킵 없음·UnityFramework 미변경·PC 멀티플레이 동일 |
| R296 | 패치 체인 정리(순수 구조 리팩터·동작 변화 없음): `patch_r291`의 R291–R293 비활성 icall 직호출 죽은 분기(~120줄 도달 불가 IL, 미사용 `nebula_diag_p` / `CallSite`) 제거, 4곳 이름 기반 재해석을 `EmitBynameRebind`로 통합; `build_ios.sh`에서 `run_patch`를 추출해 19곳 반복 실행 보일러플레이트 통합; 40개 패치 호출·인자 동일성, 4개 메서드 IL 스택 검증·멱등성 통과, 로그 태그 불변; 스킵 없음·UnityFramework 미변경·PC 멀티플레이 동일 |
| R289 | R288 실기기(`BUILD=92171523`)에서 120Hz `NebulaPump` 실동작 확인: `MoveNext ENTER` 최초 출력이나 첫 프레임에서 `NullReferenceException` → `MoveNext RET=0`으로 코루틴 종료, `NebulaLog.txt` 37바이트 유지. 기존 R88 예외 체인은 .NET 필드명만 스캔해 Mono CoreLib 스택 누락. R290는 C 예외 체인에 `Exception.StackTrace` getter + `mono_object_to_string()`(`Exception.ToString()` 스택·`InnerException` 포함) 추가, IL 변경·추정 nullguard 없음, 실제 스택 확보 후 진수정. 건너뜀·위조 0, UnityFramework 수정·교체 없음, PC와 완전 동일 |\n| R288 | R287 실기기(`BUILD=6d13829`)에서 JIT W^X 라이브락 완치 확인(`合法 JIT W^X 窗口已恢复 166`, `活锁熔断 4`, 하트비트 `ticks=4300`, UnityDL 120Hz, 예외 없음)이나 `MoveNext`는 0회, `NebulaLog.txt` 37바이트 → iOS에서 Unity가 ClassInjector 주입 타입 코루틴을 구동하지 못함. R288은 `Il2CppManagedEnumerator`에 정적 `NebulaPump()` 추가: `.ctor` 등록, 매 프레임 원본 `MoveNext` 호출(모든 `[R283-M]` 프로브 유지), 스냅샷+종료 퇴출, Unity가 네이티브 인계 시 즉시 자체 종료; 호스트가 120Hz vsync 메인 스레드에서 `mono_runtime_invoke`로 구동해 Unity 프레임 스케줄과 동등, 건너뜀·위조 0, UnityFramework 수정·교체 없음, PC와 완전 동일 |\n| R287 | R286 실기기(`BUILD=11baf77`)에서 displayLink 정지설 반박: `ts`가 5초마다 정확히 +5초, `paused=0 stall=0/3`, 공식 `createDisplayLink` 미호출. `IME ctor ENTER`는 출력됐으나 `MoveNext`는 0회. 진인은 R285가 Mono JIT 개인 256KB 블록의 일시적 W^X 창(`prot=0x3 max=0x7 share=0`)을 잘못된 분기로 오판해 `ldr x16,#imm; br x16` 썽크로 리다이렉트, 동일 RW 페이지로 되돌아가며 `hits=1024/2048` 라이브락을 일으켜 코루틴 스케줄을 정지시킨 것. R287은 현재 X 없고 `max`에 X 있을 때 PC 페이지의 R-X 복귀를 최대 5초 대기 후 제자리 재실행, 확인쌍 8회 이상 시 라이브락 차단. 건너뜀·위조 0, UnityFramework 수정·교체 없음, PC와 완전 동일 |\n| R286 | R285 실기기(`BUILD=23c8626`)에서 `[R272]` 잘못된 분기 리다이렉트 2회 적중(`prot=0x3 max=0x3`), SIGBUS 소실, 하트비트 `ticks=1500` 안정, `[R283-M] WrapToIl2Cpp ENTER` + `IME ctor ENTER` 최초 출력 확인. 그러나 `MoveNext`는 0회, t0은 여전히 120/125회 `mach_msg2_trap` → 코루틴은 생성됐으나 Unity가 네이티브 프레임을 진행하지 않음. 5초마다 `[UnityAppController _displayLink].timestamp/paused` 읽기 전용检视, 3회 연속 timestamp 정지 시에만 공식 `-[UnityAppController createDisplayLink]` 호출로 네이티브 프레임 드라이버 복구(최대 2회). UnityFramework 수정·교체 없음, ivar 직접 기록·라이프사이클 알림 없음, 건너뜀·위조 0, PC와 완전 동일 |\n| R285 | R284 실기기(`BUILD=26c3f4c9`)에서 `[R283-M] WrapToIl2Cpp ENTER`가 실제 출력되어 `LoadPatch.Prefix`가 `StartCoroutine` 인자 래핑까지 도달했으나 `IME ctor`/`MoveNext`는 0회, 하트비트 `ticks=50`에서 멈추고 SIGBUS: `prot=0x3(RW,X=0) max=0x7(X)`, `x17==PC=0x14d01a5e0`, `lr=0x11843e108`. R270 잘못된 분기 총入口 `pc_noexec270`이 `max_protection`만 검사하던 누락真修: 현재 `protection` 또는 `max` 중 하나라도 X 없으면 `LR-4`에서 디코딩한 원본 AOT 타깃으로 PC 등가 리다이렉트. 가드레일 유지, 건너뜀·위조 0, 합법 JIT W^X 오판 0, UnityFramework 수정·교체 없음, PC와 완전 동일 |
| R284 | R283 실기기(BUILD=bbde872)에서 진단 삽입 자체의 불법 IL 포착: `WrapToIl2Cpp` 진입 시 `InvalidProgramException: IL_000a: pop` — `Console.WriteLine(string)`은 void 반환이라 `ldstr+call`만으로 스택 순변화 0이며 추가 `pop`이 빈 스택을 팝(R127 동일 계열). 그 결과 `CoLoadNebula` 코루틴이 아예 시작되지 않아 블랙스크린 및 `NebulaLog.txt` 37바이트 헤더만 기록. 여분 `pop` 3개 제거 + 쓰기 전 IL 스택 깊이 검증기 추가, `[R283-IMG]` 심볼화도 최근 베이스 선택으로 수정해 `mach_msg2_trap` 오표기 `StoreKit+0x235dcce4`를 `libsystem_kernel.dylib+0xce4`로 정정. 동작 변경 0, UnityFramework 수정·교체 없음, 건너뜀·위조 0, PC와 완전 동일 |
| R283 | R282 실기기에서 `pause:false` 실호출, `_displayLink paused=0`, vsync 120Hz 도착이 확인됐으나 t0은 여전히 107/125회 `mach_msg2_trap`에 정지하고 `NebulaLog.txt`는 37바이트 헤더만 있음. R283은 무효했던 R280/R281/R282의 반복 `pause:`/`applicationDidBecomeActive:`/KVC 복구를 철거하고 읽기 전용 하트비트만 유지; `BepInEx.Unity.IL2CPP.dll`에 스택 중립 `[R283-M]` `WrapToIl2Cpp`/`Il2CppManagedEnumerator::MoveNext` 진단 삽입, 부팅 시 dyld 이미지 표 1회 스냅샷으로 fp 체인 LR을 `<이미지>+0x<오프셋>`으로 출력해 Unity가 로딩 코루틴을 구동하는지와 정지 위치를 확정. 동작 변경 0, UnityFramework 수정·교체 없음, 건너뜀·위조 0, PC와 완전 동일 |
| R282 | R281에서 `dlopen UnityFramework`는 성공하나 `dlsym(UnityPause)=NULL`(C 심볼 숨김, case=2 미호출) 확인; 로컬 UnityFramework.bin에서 공식 ObjC 메서드 `-[UnityFramework pause:(bool)]` 실증; R282는 런타임 `+[UnityFramework getInstance]` 싱글턴에 `pause:false` 발송(내부 `UnityPause(0)`) 및 `appController._displayLink` KVC 검사·재부착; UnityFramework 수정·교체 없음, 자작 26 이상 BRK 미사용, 건너뜀·위조 0, PC와 완전 동일, 11인치 iPad 화면 크기 가설 배제 |
| R281 | R280 실기기에서 vsync가 120Hz로 메인 스레드에 정상 도착(`dl_delta=600/5s`, `kCFRunLoopDefaultMode`, case=1 0회)하나 `UnityPause(0)` 호출 0회 → `dlsym(RTLD_DEFAULT)`로 UnityFramework 심볼을 못 찾아 case=2가 실제 복구되지 않음; Innersloth 애니메이션은 `LoadPatch.Prefix return false`가 `SplashManager`를 넘겨받기 전 원본으로 재생되고, 이후 `CoLoadNebula`가 첫 프레임에 `NebulaLogo`를 만들고 `Time.deltaTime`으로 페이드인하므로 메인 루프 정지=블랙스크린(화면 크기 아님). R281은 이미 로드된 `UnityFramework`를 `dlopen`한 뒤 `dlsym`으로 `UnityPause`/`UnitySetFrameRate`를 얻고, KVC로 `UnityAppController._displayLink`를 직접 검사·복구 + `applicationDidBecomeActive:` 직호출; 건너뜀·위조 0, PC와 완전 동일 |
| R280 | R278에서 Unity 메인 스레드 318라운드 정지 확인 후 R279가 100ms 메인 큐 하트비트와 CADisplayLink vsync 프로브 추가; R280은 조건부 자동 복구 추가: **vsync가 2라운드 연속 도착하지 않으면(case=1)** → CADisplayLink(Common+Default) 재구성, `idleTimerDisabled=YES`, `setNeedsLayout`, 메인 runloop 웨이크; **그 외 vsync 정상 도착(case=2)** → `UnityPause(0)`, `UnitySetFrameRate(-1,-1)`, `UIApplicationDidBecomeActiveNotification` 발행으로 UnityAppController가 display link 재부착(첫 30초는 5초마다, 이후 30초 간격). 공식 네이티브 API만 사용, 건너뜀·위조 0, PC와 완전 동일, 브랜드 페이지·서명 유지 |
| R278 | "iPad 화면 크기 때문에 NOS 로딩 애니메이션이 화면 밖으로 벗어난다"는 가설 배제: 로고는 월드 좌표 (0,0.2,-5)/(0,-0.28,-10)에 있고 Screen.width/height를 읽지 않음; R277 로그에서 CoLoadNebula 코루틴 기동 확인(WrapToIl2Cpp + Il2CppManagedEnumerator + NebulaLogo mirror-once 경고), 블랙스크린 원인은 알파 페이드인 정지 또는 PreloadManager 정체 의심. R278 동작 변경 0, 순수 mach로 매 라운드 125×8ms t0 PC/LR/x16 펄스统计 unique_pc/top5로 Unity 프레임 진행 여부 판별; 건너뜀·위조 0, PC와 완전 동일 |
| R277 | R276 실기기에서 20바이트 AOT 원본 복원 성공 확인(`readback=OK`, 200라운드 동안 `words` 불변, +0x790 라이브락 해소, `PatchAll 339/330` + `Chainloader startup complete` + NOS `DebugTools/DataSaver` 기동), 이후 모든 스레드가 Mach trap 대기에서 정지(t0 `-47=mach_msg2_trap`, 38스레드 `-36=semaphore_wait_trap`, 7스레드 `-38=semaphore_timedwait_trap`); R277은 동작 변경 0, `(pc,lr,x16)`별 대표 스레드의 AAPCS64 fp 체인과 스택 워드를 순수 mach로 기록해 주 스레드가 대기하는 락/포트를 특정한 뒤 표적 수정; 건너뜀·위조 0, PC와 완전 동일 |
| R276 | `4B4`의 잔여 `adrp x17` 복원으로 R274 정지根治: R274 `pre4=0x9025f551=adrp x17`는 Dobby 12바이트 스텁이 `target-4`(`0x...4B4`, `adrp/add/br x17`)에서 시작함을 증명, IPA 원본은 `0x17ffce4b`(`b 0x1a81de0`); R274는 `4B8~4C7`만 복원해 `4B4`의 `adrp x17`가 남았고 x17 오염 및 `4B4` 제어흐름이 `4B8` 프롤로그로 미끄러져 정지; R276은 `4B4`가 `adrp x17`일 때만 함께 복원(총 20바이트 워드별 검증)하며 무한 샘플러 유지; 건너뜀·위조 0, PC와 완전 동일 |
| R275 | 무한 루프 전 스레드 정지 샘플링: R274 실기기에서 16바이트 전체 복원이 `readback=OK`로 무한루프·인출 폴트가 사라졌으나 원본 AOT 함수 진입 후 정지했고 `[R274] 정지 샘플`은 한 줄도 없음 — 샘플러가 boot 후 60×0.5s=30s에 종료됐는데 복원은 약 100s 뒤 발생; R275는 무한 루프로 복원 후 1초마다 전 스레드 `pc/lr/sp/fp/x16/x17` 및 target 진입점 현재 16바이트를 기록해 정지 명령과 재덮어쓰기 여부를 확정; 건너뜀·위조 0, PC와 완전 동일; 65536 상한·표류 절전·수렴 진단 유지 |
| R274 | AOT 진입점 전체 16바이트 복원 + 전 스레드 정지 현장 샘플링: R273이 앞 8바이트를 `readback=OK`로 복원해 무한루프·인출 폴트를 없앴으나 이후 로그 없이 기기 정지; R274는 IPA `0x1a8e4b8` 원본 16바이트(`a9be4ff4 / a9017bfd / 910043fd / aa0003f3`)를 워드별 읽기 검증하며 복원해 inline hook 잔여 꼬리 해결; 복원 후 순수 mach 백그라운드 샘플러가 2초마다 모든 스레드 `pc/lr/sp/x16/x17` 기록(mono attach·dladdr 없음, 데드락에도 로그 확보); 건너뜀·위조 0, PC와 완전 동일; 65536 상한·표류 절전·수렴 진단 유지 |

**진단 결론**: 로그의 명령어 인출 fault와 잘못된 분기 리디렉트는 자가 복구되는 런타임 예외입니다. jetsam도 `SIGKILL`도 없으며 **OOM이 아닙니다**. 아직 배포 후보는 없고 CI 산출물은 디버깅용입니다.

## 동작 방식

- **내장 MonoVM**: 소스에서 교차 컴파일한 arm64 Mono를 포함해 모드 IL에만 JIT를 제공하며 게임 AOT 코드는 넘겨받지 않습니다
- **IL2CPP 브리지**: 런타임에 `libil2cpp` / UnityFramework 심볼을 해석해 클래스 포인터, 메서드 포인터, 메타데이터를 얻습니다
- **훅**: Dobby 인라인 훅. `R60/R61/R96b`로 `DobbyPrepare` / `DobbyCommit` / `DobbyDestroy`를 shim을 통해 메인 dylib에 병합해 업스트림 `DobbyDestroy`가 서명된 코드 페이지에 쓰지 않도록 합니다
- **W^X와 자가 기록**: 전체 페이지 익명화 + 스레드 정지 + `MAP_JIT` 플립을 `vm_protect` / `sys_icache_invalidate`와 조합해 iOS W^X 제약 안에서 코드 페이지를 수정합니다
- **잘못된 분기 리디렉트**: 체인 `SIGSEGV` / `SIGBUS` 핸들러가 `x16/x17 == PC`, 0으로 채워진 스택/PC 페이지, 실행 불가 PC 페이지, PC 위치의 ARM64 UDF 명령, `(LR,target)` 반복 확인, CPU 직독 `LR-4`의 `bl`/`blr` 디코드로 AOT 잘못된 분기를 식별하고 PC를 실제 목표로 보정합니다(상한 4096)
- **Cecil IL 패치**: 빌드 시 `Il2CppInterop.Runtime.dll`에 멱등 IL 패치를 적용해 `NativeClassPtr`이 0인 프록시 클래스 해석을 수정합니다

## 멀티플레이

로더는 PC와 동일한 모드를 실행할 뿐 자체 네트워크 계층을 추가하지 않습니다. 모드 버전과 플러그인이 일치하면 멀티플레이 기능은 모드 자체에서 제공됩니다.

## 저장소 구조

```
src/mono_host/      Mono 내장 호스트, W^X 페이지 플립, 잘못된 분기 리디렉트, Dobby shim
src/mono_host/bepinex-core/   BepInEx / HarmonyX / Il2CppInterop 관리형 어셈블리
src/mono_host/prebuilt-interop/  사전 생성 IL2CPP interop 어셈블리
tools/              주입, 재서명, Cecil IL 패치 도구
scripts/            Mono iOS 교차 컴파일 및 패키징 스크립트
.github/workflows/  build-ios.yml(실기기 dylib), build.yml(데스크톱 스모크 테스트)
docs/               아키텍처, 트러블슈팅, 상태, 빠른 시작
```

## 빌드

CI의 **iOS 交叉编译 (arm64)** 워크플로가 `libnebula_standard.dylib`을 생성합니다(artifact `nebula-il2cpp-host-ios`).

로컬 빌드는 macOS + Xcode iPhoneOS SDK가 필요합니다:

```bash
bash scripts/build_mono_ios.sh
bash src/mono_host/build_ios.sh "$HOME/mono-installs"
```

`build_ios.sh`는 `mono_jit_init`, `DobbyHook`, `DobbyPrepare`, `DobbyDestroy`, `_SystemNative_IsATty`, `kernel32` no-op stub 심볼을 강제 검증하며, 누락되거나 `.dylib`이 2개 이상이면 산출을 거부합니다.

## 주입과 서명

```bash
./tools/inject.sh <복호화된IPA>
```

서명에 `com.apple.private.skip-library-validation`이 반드시 포함되어야 합니다. 없으면 iOS가 주입된 dylib를 로드하지 않아 게임은 열리지만 모드가 전혀 동작하지 않습니다. 실행 시 디버거를 붙여 JIT를 켜야 합니다([빠른 시작](QUICKSTART.ko.md) 참고).

## 문서

- [빠른 시작](QUICKSTART.ko.md)
- [아키텍처](docs/ARCHITECTURE.ko.md)
- [로그와 트러블슈팅](docs/TROUBLESHOOTING.ko.md)
- [실기기 상태와 검증](docs/STATUS.ko.md)

## 서드파티 구성요소

호스트 dylib에 다음 오픈소스 구성요소가 포함되며 각각 자체 라이선스를 따릅니다:

- Mono 런타임: MIT
- Dobby(인라인 훅): Apache-2.0

모드 쪽 BepInEx, HarmonyX, Il2CppInterop는 이 저장소가 배포하지 않으며 각 상위 프로젝트를 참고하세요.

## 라이선스

GPL-3.0-only. [LICENSE](LICENSE) 참고.
