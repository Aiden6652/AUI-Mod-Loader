# BepInEx 6 → iOS 전체 소스 수준 포팅 목록

[简体中文](PORTING.md) · [English](PORTING.en.md)

범위: **전체 로드 체인**, 단일 BepInEx가 아닙니다. 모든 관리형 구성요소가 소스로 이 저장소에 포함되어 `ProjectReference`로 함께 빌드되며 체인상 NuGet 바이너리 참조가 없습니다. iOS 차이는 전부 소스 수준에서 구현되며 환경 변수로 상위 코드에 값을 주입하거나 호환성 계층을 두지 않습니다.

## 구성요소와 버전

| 구성요소 | 상위 버전 | 위치 | 빌드 방식 |
|---|---|---|---|
| BepInEx 6 | 6.0.0 | `upstream/BepInEx` | 소스 |
| HarmonyX (0Harmony) | v2.10.2 | `chain/HarmonyX` | 소스 |
| MonoMod.Utils / RuntimeDetour / Common | v22.07.31.01 | `chain/MonoMod` | 소스 |
| Il2CppInterop (Common/Runtime/Generator/HarmonySupport) | v1.6.0 | `chain/Il2CppInterop` | 소스 |
| Dobby | b0176de | `chain/Dobby` + `ios-host/dobby` | iOS 소스 재빌드 |
| MonoVM 호스트 | .NET 8 Mono ios-arm64 | `ios-host` | arm64 dylib |

## 소스 수준 iOS 변경

### 1. BepInEx (`upstream/BepInEx`)
- `BepInEx.Core/IOS/IOSPlatform.cs`(신규): `_NSGetExecutablePath` / `NSHomeDirectory`, `.app` bundle 및 UnityFramework 탐색, 쓰기 가능한 `Documents/BepInEx` 루트.
- `BepInEx.Core/Paths.cs`: iOS 루트 매핑(`GameRootPath`/`BepInExRootPath`/`GameDataPath`/`ManagedPath`/`PluginPath`/`ConfigPath`/`CachePath`), libSystem에서 경로 취득, `HOME` 변수 미사용.
- `BepInEx.Preloader.Core/PlatformUtils.cs`: 내장 Mono가 iOS에서 MacOSX로 보고하므로 iOS 전용 파일시스템 마커로 `Platform.iOS | Bits64 | ARM` 판별, macOS 전용 `sysctl` 분기 회피.
- `BepInEx.Preloader.Core/EnvVars.cs`: `SetIOS`가 Doorstop 필드를 네이티브로 채우고 `LoadVars`는 iOS에서 덮어쓰지 않음.
- `Runtimes/Unity/BepInEx.Unity.IL2CPP/IOS/IOSDoorstop.cs`, `IOSNative.cs`(신규): iOS 진입, UnityFramework `dlopen` + `il2cpp_init` 검증, 경로 생성.
- `DoorstopEntrypoint.cs`: iOS에서 `Global\` Mutex, MessageBox, NotifySend 건너뜀, 예외 로그 `Documents/BepInEx` 기록.
- `UnityPreloadRunner.cs`: Cecil 플랫폼 어셈블리 디렉터리를 `Paths.ManagedPath`에서 파생.
- `Preloader.cs`, `IL2CPPChainloader.cs`, `Il2CppInteropManager.cs`: `GameAssembly` → UnityFramework; metadata 경로 `{GameDataPath}/Managed/Metadata/global-metadata.dat`; 런타임 base libraries 다운로드 및 xref 스캔 비활성화.
- 모든 `PackageReference`(HarmonyX / MonoMod)를 in-tree `ProjectReference`로 변경.

### 2. MonoMod / HarmonyX (`chain/MonoMod`, `chain/HarmonyX`)
- `MonoMod.Common/RuntimeDetour/Platforms/Native/DetourNativeIOSPlatform.cs`(신규): `IDetourNativePlatform` 구현, AArch64 트램폴린 기록은 호스트 `BepInEx6IOS_*` 네이티브 페이지 플립(`vm_read` + 서명 페이지 익명 전환 + 엄격 W^X) 사용, `FlushICache`는 `sys_icache_invalidate`, `MemAlloc`은 `MAP_JIT`. iOS에서 동작하지 않는 `mprotect`/libc/Mono 백엔드와 ARM shellcode 캐시 플러시를 완전히 우회.
- `MonoMod.Common/RuntimeDetour/DetourHelper.cs`: `DetourHelper.Native`가 iOS에서 `DetourNativeIOSPlatform` 선택.
- HarmonyX `NativeDetourMethodPatcher`는 `NativeDetour`를 통해 자동으로 iOS 백엔드 사용, 호환성 계층 패치 없음.
- HarmonyX `MonoMod.RuntimeDetour` 패키지 참조를 in-tree `ProjectReference`로 변경.

### 3. Il2CppInterop (`chain/Il2CppInterop`)
- `Il2CppInterop.Runtime/IOS/IOSUnityFramework.cs`(신규): `[ModuleInitializer]`가 `NativeLibrary.SetDllImportResolver` 등록, `IL2CPP.cs`의 300여 개 `[DllImport("GameAssembly")]`를 소스 수준에서 UnityFramework에 매핑, dyld `__TEXT` 세그먼트 파싱으로 실제 base/size 획득.
- `Il2CppInterop.Runtime/IOS/Il2CppImageInfo.cs`(신규): `ProcessModule` 추상화 대체; `InjectorHelpers.cs` / `MemoryUtils.cs`가 `Process.GetCurrentProcess().Modules`(.NET 8 Mono iOS 미지원) 및 하드코딩 `GameAssembly.dll`에 의존하지 않음.
- `Il2CppInterop.Common/XrefScans/XrefScannerLowLevel.cs`: iOS ARM64에서 x86 전용 Iced 디코드/execute-only 페이지 직접 독출 비활성화; `InjectorHelpers.FindClassInit`은 `il2cpp_*` 네이티브 내보내기 경로 사용.
- `Il2CppInterop.HarmonySupport`: 패키지 참조를 in-tree `HarmonyX`로 변경.

### 4. Dobby (`ios-host/dobby`, `chain/Dobby`)
- 모든 brk 경로 제거(iOS 26 미만 디버그 JIT에는 불필요):
  - `InstructionRelocationARM64.cc.patched`: 재배치 원본 명령어 독출을 `vm_read`로 변경
  - `InterceptRouting.cpp.patched`: 원래 프롤로그 저장을 `vm_read`로 변경
  - `code-patch-tool-darwin.cc.patched`: `vm_read` 원본 페이지 + 서명 페이지 익명 전환 + 마이크로초 스레드 정지 + 자가 기록 분류(brk 없음)
- `rebuild_dobby_ios.sh`가 `chain/Dobby` 동일 commit `b0176de`에서 세 `.o`를 재빌드해 `libdobby.a`에 교체.
- `dobby_shim.c`: `DobbyPrepare/Commit/Destroy` 2단계 API 브리지만 담당, 권한 변경 없음.

### 5. 네이티브 호스트 (`ios-host`)
- `host.c`: 게임 전용 로직(내장 blob, 게임 타이밍 게이트, 2단계 Start, cctor DEFER, 플러그인 강제 주입)을 제거한 범용 iOS MonoVM 호스트, 범용 iOS MonoVM 런타임 전체 유지(제 8절).
- `code_page.c`(신규): MonoMod / Il2CppInterop / Dobby 공용 코드 페이지 원어(`BepInEx6IOS_ReadCode/WriteCode/MakeWritable/MakeExecutable/WriteTrampoline/AllocTrampoline/FlushICache`), Dobby 패치와 동일 전략.
- `build-ios.sh`: 전체 체인 DLL을 `BepInEx/core`에 패키징, 호스트 및 code_page 컴파일, arm64 iPhoneOS dylib 교차 컴파일, 핵심 내보내기 심볼 검증.

### 6. 자체 컴파일 MonoVM (`ios-host/mono/build_mono_ios.sh`)
- 공식 `Microsoft.NETCore.App.Runtime.Mono.ios-arm64`의 `libmonosgen-2.0.a`는 **iOS에서 시작 불가**: `mono_arch_init`가 `mini_get_breakpoint_trampoline()`을 호출하지만 `MONO_ARCH_HAVE_SDB_TRAMPOLINES`가 미정의여서 `g_assert_not_reached()` 발생, iOS W^X 쓰기 윈도우 플립 및 dllmap 지원도 누락.
- `dotnet/runtime v8.0.32` 소스에서 범용 iOS 패치와 함께 빌드:
  - `mini-arm64.c` sdb breakpoint trampoline 건너뜀
  - `config.h.in`에서 `DISABLE_JIT` / `DISABLE_DLLMAP` / `HAVE_PTHREAD_JIT_WRITE_PROTECT_NP` 중화
  - `mono-codeman.c` + `mono-mmap.c` 활성 쓰기 윈도우 플립(페이지별 `mprotect` W^X, iOS에 미내보내기인 `pthread_jit_write_protect_np` 미사용)
  - `libpthread.tbd` pjwp 심볼 스텁, 메모리 배리어 저하, 메타데이터 열 폭 손상 폴백
- CI가 별도 job으로 빌드하고 캐시(`actions/cache` key에 스크립트 hash 포함).

### 7. AAPCS64 native→managed 브리지 (`ios-host/aapcs64_stub.S`, `Il2CppDetourMethodPatcher`)
- AAPCS64는 >16바이트 반환 버퍼를 숨은 레지스터 `x8`로 전달(x64 SysV의 `arg0` 아님), HFA는 `v0-v3`로 반환, 관리형 IL 시그니처는 `x8`를 표현할 수 없음.
- `aapcs64_stub.S`: x0-x7, q0-q7, x8, x30, x19/x20 저장/복원, x8를 TLS에 포착해 관리형 trampoline에 공개, `ret_class`에 따라 x8 / x0-x1 / v0-v3 반환 정규화.
- `code_page.c`: `BepInEx6IOS_CreateAapcs64Stub`가 MAP_JIT 페이지에 인스턴스별 stub 생성(movz/movk x17=config, x16=bridge, br x16).
- `Il2CppDetourMethodPatcher`: iOS ARM64 분기에서 `il2cpp_class_get_fields`로 HFA 재귀 검출, void 반환 trampoline 생성 후 `cpblk`로 TLS sret 기록, 대/소 구조체·HFA·기본형 반환 전 카테고리 지원, 예외 시 `succeeded` 플래그로 쓰기 반환 건너뜀.

### 8. 호스트 런타임과 크래시 포렌식 (`ios-host/host.c`)
- `NSHomeDirectory()`가 `getenv("HOME")` 대체, 관리형 `IOSPlatform.cs`와 동일 출처; `mono_thread_attach` 이후 실제 메인 스레드에서 `IOSDoorstop.Start()` 호출, dyld constructor 스택에서 Mono 초기화하지 않음.
- `mono_jit_init` 전에 `MONO_DEBUG=explicit-null-checks`, `MONO_GC_PARAMS=major=marksweep` 설정.
- **raw 디스크 기록 마커**(constructor 첫 줄 `open/write/fsync`): SIGKILL 직전에도 마지막 단계 보존, `.prev` 로그 로테이션으로 재시작 시 크래시 현장 유실 방지, `stderr/stdout` 파이프로 mono 단언 메시지 캡처.
- **`PT_TRACE_ME`**: `CS_HARD`/`CS_KILL` 해제 및 `CS_DEBUGGED` 설정(`CS_DEBUGGED`는 프로세스 미종료만 담당, 서명 페이지 매핑은 `CS_HARD`가 여전히 거부), `PT_SIGEXC` + `EXC_SOFTWARE` 포트로 traced 프로세스의 신호 대기 방지.
- **mach 예외 포트**(task 수준 + 0.5초마다 전 스레드 thread 수준 재장착, debugserver의 task 포트 덮어쓰기 대비), `EXC_BAD_ACCESS`가 BSD signal보다 먼저 fault 주소/PC/레지스터/PC_CTX 출력 후 `KERN_FAILURE` 회신해 mono로 포워드.
- **체인 SIGSEGV/SIGBUS/SIGABRT/SIGILL 핸들러**: 재귀 센티넬로 double-fault 방지, 동일 페이지 스로틀, fault 페이지 prot/max/share 및 PC/LR 페이지 증거 수집; 비공개 익명 JIT 페이지의 명령어 인출 fault는 Mono 활성 쓰기 윈도우가 닫힐 때까지 대기 후 필요 시 제자리 R-X 전환 + icache 플러시 자가 복구, 나머지는 mono 원래 핸들러로 포워드.
- **R261/R265 전체 자가 복구 체인**(실기기 검증 구현을 이 저장소 명명/경로에 맞게 이식):
  - R261 W^X 명령어 인출 fault: spin 8192(약 819ms)로 Mono 활성 쓰기 윈도우 대기, 윈도우가 열려 있으면 절대 선점하지 않음, 윈도우 종료 후 페이지에 X가 없을 때만 `vm_protect`로 R-X 전환 + `sys_icache_invalidate`, 페이지당 상한 4096.
  - R262/R264/R265 잘못된 분기 리디렉트: `x16/x17 == PC`이고 「PC와 pc-4 전부 0」또는「PC 페이지 max 영구 실행 불가」일 때 LR 페이지가 R-X이고 UnityFramework/BepInEx6IOS 소속인지 검증 후 **무조건 CPU 직독 `*(volatile uint32_t*)(lr-4)`**(체인 fault 핸들러에서 shared `__TEXT`에 대한 `vm_read_overwrite`는 성공을 반환하지만 0을 채움), `bl imm26` / `blr Xn` 동시 디코드해 PC를 실제 실행 가능 목표로 보정하고 LR 유지 → AOT 함수가 정상 실행·반환. 현재 반복 방지 상한 256, 다음 단계에서 4096 동기화 예정. 합법 W^X 윈도우(max에 X 포함, PC가 합법 JIT 명령)는 절대 오판하지 않음.
- **JIT 스모크** E/F/G/A/B/C/D 6경로(`vm_region_64` 실제 보호 비트 검증으로 mprotect 가짜 성공 식별); 디버그 JIT 대기 60s(`BEPINEX6_JIT_WAIT_MS`로 덮어쓰기 가능); 8MB boot 스레드 스택 + 메인 스레드 `CFRunLoopRunInMode` 펌프, PC Doorstop 동기 블로킹 의미 정렬 및 워치독 회피.
- Unity 버전 차이: `IOSNative.FindGlobalMetadata()`가 `global-metadata.dat` 다중 레이아웃 검색(고정 설정 경로 하드코딩 제거).

## 실기기 검증 예정
1. 대상 iOS + arm64e에서 `aapcs64_stub.S`의 PAC / `blr` 동작 및 Unity 버전별 HFA 반환 유형 커버리지.
2. 자체 컴파일 MonoVM 활성 쓰기 윈도우와 호스트 6경로 JIT 스모크의 특정 iOS + 디버거 조합 간 상호 작용, 필요 시 페이지 수준 SIGBUS 자가 복구 임계값 확장.
3. Unity 버전별 `UnityFramework` 로드 시점, `il2cpp_init` 내보내기 이름, metadata 실제 위치.
4. PC 모드 전체 로드(Harmony patch / Il2CppInterop 호출) 실기기 회귀 검증.
5. 상한 4096 및 `NativeClassPtr == 0` 폴백 패치 동기화 후 실기기 재검증.
