# iceInEx

> **Ice star `iceinex` 브랜치**: 이 브랜치는 Ice star 로드 체인을 iceInEx 전체 체인(BepInEx 6 소스 수준 iOS 네이티브 포트)으로 교체합니다. `main` 브랜치는 기존 로드 체인을 그대로 유지합니다.

> **BepInEx 6 전체 로드 체인의 iOS (arm64) 전체 소스 수준 네이티브 포트**
> 디버그 JIT(StikDebug / debugserver 부착, `CS_DEBUGGED`) 대상. PC 모드(Il2CppInterop 포함) 무수정.
> 현재 자가 복구 체인은 R261/R265 버전이며 CI 패키징 및 실기기 검증 진행 중, 배포 후보 없음.

[简体中文](README.md) · [English](README.en.md)

## 범위

iceInEx는 공식 BepInEx 6 저장소를 기반으로 만든 iOS 네이티브 로드 체인이며, Windows 전용 소스에 어댑터를 붙인 것이 아닙니다. 전체 체인(BepInEx, HarmonyX, MonoMod.RuntimeDetour/Utils, Il2CppInterop, Dobby, Chainloader, 자체 컴파일 MonoVM 호스트)이 소스로 이 저장소에 포함되어 `ProjectReference`로 함께 빌드되며 체인상 NuGet 바이너리 의존성이 없습니다. iOS 경로 매핑, UnityFramework 로드, metadata 위치 탐색, 코드 페이지 플립, ARM64 detour가 모두 소스 수준에서 구현되고 환경 변수로 상위 코드에 값을 주입하지 않습니다.

[Ice star](https://github.com/Aiden6652/Ice-star)와의 관계: iceInEx가 완성되어 실기기에서 정상 로드되면 그 로드 체인이 Ice star의 체인을 대체합니다. 교체 전까지 Ice star는 자체 체인을 계속 유지합니다.

## 시작 체인

```
libiceinex.dylib 주입(constructor 첫 줄 raw 디스크 기록 → PT_TRACE_ME로 CS_HARD 해제)
  └─ 8MB boot 스레드 + 메인 스레드 CFRunLoop 펌프(PC Doorstop 동기 블로킹 의미)
  └─ CS_DEBUGGED / P_TRACED 대기(기본 60s, BEPINEX6_JIT_WAIT_MS로 변경 가능)
  └─ JIT 쓰기 경로 스모크 E/F/G/A/B/C/D(vm_region_64 실제 보호 비트 검증)
  └─ mach 예외 포트(task + 전 스레드 thread 수준) + stdio 파이프 캡처
  └─ MonoVM(자체 컴파일 dotnet/runtime v8.0.32 + iOS JIT/W^X 패치, MAP_JIT, 순수 IL BCL)
  └─ 체인 크래시 포렌식 + JIT 페이지 SIGBUS 자가 복구 + R261/R265 잘못된 분기 리디렉트
  └─ dllmap: libSystem.* shim / dobby / GameAssembly* → 이 dylib / UnityFramework
  └─ 메인 스레드 mono_thread_attach + iceinex/core/BepInEx.Unity.IL2CPP.dll 로드
       └─ IOSDoorstop.Start()
            └─ EnvVars.SetIOS() + 네이티브 UnityFramework 탐색
            └─ UnityPreloaderRunner.PreloaderMain()
                 └─ Paths.cs / PlatformUtils.cs / Il2CppInteropManager.cs(iOS 네이티브 분기)
                 └─ IL2CPPChainloader.Initialize() → Execute() → HarmonyX → plugins
```

## 소스 수준 iOS 변경 (`upstream/BepInEx/`)

| 파일 | 변경 |
|---|---|
| `BepInEx.Core/IOS/IOSPlatform.cs` | 신규: `_NSGetExecutablePath` / `NSHomeDirectory`로 `.app` 탐색, 쓰기 가능한 `Documents/BepInEx` 루트 |
| `BepInEx.Core/Paths.cs` | `GameRootPath`→`Documents`, `BepInExRootPath`→`Documents/BepInEx`, `GameDataPath`→bundle/UnityFramework |
| `BepInEx.Preloader.Core/PlatformUtils.cs` | 내장 Mono가 iOS에서 MacOSX로 보고하는 문제를 iOS 전용 파일시스템 마커로 판별, 동결 보호 + 64비트 ARM 마커 |
| `BepInEx.Preloader.Core/EnvVars.cs` | `SetIOS()`가 Doorstop 필드를 직접 채우고 환경 변수 경로 우회 |
| `Runtimes/Unity/BepInEx.Unity.IL2CPP/IOS/` | `IOSDoorstop` 네이티브 진입, `IOSNative` UnityFramework 로드 및 metadata 탐색 |
| `DoorstopEntrypoint.cs` / `UnityPreloadRunner.cs` | iOS 로그 디렉터리, Windows Mutex/MessageBox/NotifySend 건너뜀, Cecil BCL 경로 검사 |
| `IL2CPPChainloader.cs` / `Preloader.cs` / `Il2CppInteropManager.cs` | `GameAssembly` → `UnityFramework`, metadata 경로, 런타임 interop 생성 및 xref 비활성화 |

## 코드 페이지 자가 기록과 잘못된 분기 자가 복구

- **execute-only 코드 페이지 플립(brk 없음)**: `ios-host/dobby/`에 동일 Dobby commit `b0176de`에서 재빌드한 세 `.o` 포함: `InstructionRelocationARM64.cc.patched`, `InterceptRouting.cpp.patched`, `code-patch-tool-darwin.cc.patched`(`vm_read` 전체 페이지 독출 + 서명 페이지 익명 페이지 전환 + 마이크로초 스레드 정지 + 자가 기록 분류 + `vm_write` 읽기 검증). `dobby_shim.c`는 BepInEx 6 2단계 `DobbyPrepare`/`DobbyCommit`/`DobbyDestroy`만 감싸며 업스트림 `dobby.cpp.o`를 제거해 쓰기 반환 크래시를 막습니다.
- **R261 W^X 명령어 인출 fault**: Mono 활성 쓰기 윈도우가 닫힐 때까지 8192회 spin, 윈도우가 닫히고 페이지에 X가 없을 때만 `vm_protect`로 R-X 전환 + `sys_icache_invalidate`, 페이지당 상한 4096.
- **R262/R264/R265 잘못된 분기 리디렉트**: `x16/x17 == PC`이고 「PC와 `pc-4` 전부 0」또는「PC 페이지 `max` 영구 실행 불가」일 때 LR 페이지가 R-X이고 UnityFramework/iceInEx 소속인지 확인 후 **무조건 CPU 직독 `*(volatile uint32_t*)(lr-4)`**(체인 핸들러에서 shared `__TEXT`에 대한 `vm_read_overwrite`는 성공을 반환하지만 0을 채움)로 `bl imm26` / `blr Xn`을 디코드해 PC를 실제 목표로 보정하고 `LR`은 유지합니다. 현재 상한 256, 다음 단계에서 4096 동기화 예정.
- **관리형 측**: `DetourNativeIOSPlatform.cs`가 `iceinex_*` 네이티브 페이지 플립 사용, `IOSUnityFramework.cs`가 `[ModuleInitializer]`로 `DllImportResolver`를 등록해 300여 개 `[DllImport("GameAssembly")]`를 UnityFramework에 매핑, `aapcs64_stub.S` + `Il2CppDetourMethodPatcher`가 `x8` sret 및 HFA 반환 정규화 처리.

## 저장소 구조

| 경로 | 설명 |
|---|---|
| `upstream/BepInEx/` | BepInEx 6 상위 소스 사본 + iOS 네이티브 분기 |
| `chain/HarmonyX/` | HarmonyX v2.10.2 소스 |
| `chain/MonoMod/` | MonoMod v22.07.31.01 소스(Common + iOS detour 플랫폼 포함) |
| `chain/Il2CppInterop/` | Il2CppInterop v1.6.0 소스(iOS DllImportResolver / dyld 탐색 포함) |
| `chain/Dobby/` | Dobby `b0176de` 동일 소스(iOS 재빌드용) |
| `ios-host/host.c` | iOS 네이티브 MonoVM 호스트 + JIT 경로 탐사 + 크래시 포렌식/SIGBUS 자가 복구 |
| `ios-host/code_page.c` | 전 체인 공용 execute-only 코드 페이지 원어(vm_read / 서명→익명 / MAP_JIT / AAPCS64 stub 생성) |
| `ios-host/aapcs64_stub.S` | AAPCS64 native→managed 브리지(x8 sret / HFA 반환 정규화) |
| `ios-host/dobby_shim.c` | Dobby 2단계 API 브리지 |
| `ios-host/dobby/` | iOS arm64 `libdobby.a`, 소스 패치, 재빌드 스크립트 |
| `ios-host/mono/build_mono_ios.sh` | dotnet/runtime v8.0.32에서 패치 MonoVM 자체 컴파일 |
| `ios-host/build-ios.sh` | MonoVM 자체 컴파일, Dobby 재빌드, dylib 링크, core 패키지 조립 |
| `.github/workflows/build-ios.yml` | Actions: 전 체인 소스 빌드 + 캐시 MonoVM + iOS 호스트 교차 컴파일, `iceinex` 산출 |

## 빌드

`iceinex` 브랜치 푸시 시 Actions(**Ice star (iceinex chain)**)가 실행되며 `iceinex` artifact를 다운로드합니다:

```
libiceinex.dylib
iceinex/core/*.dll        # .NET 8 순수 IL BCL + BepInEx 6 전체 체인 + 의존성
iceinex/config/iceinex.cfg
native/libSystem.*.dylib  # fallback
```

## 배포

1. 대상 IPA 복호화 후 `libiceinex.dylib`를 `*.app/`에 주입
2. `iceinex/core/`를 `*.app/iceinex/core/`에 복사(읽기 전용 bundle, 첫 실행 시 `Documents/iceinex/core`로 동기화)
3. `com.apple.private.skip-library-validation`, `dynamic-codesigning`으로 재서명
4. 디버그 JIT 부착 후 App 실행
5. 플러그인은 `$HOME/Documents/iceinex/plugins/`, 호스트 로그는 `$HOME/Documents/iceinex/iceinex-host.log`

## 호스트 환경 변수(호스트 자체만)

| 변수 | 역할 |
|---|---|
| `BEPINEX6_JIT_WAIT_MS` | 디버거 부착 대기 시간(기본 60000ms) |
| `BEPINEX6_IOS_UNITY_FRAMEWORK` | UnityFramework 경로 수동 지정(기본 자동 탐색) |

## 문서

- [포팅 목록](PORTING.ko.md)
- [빠른 시작](QUICKSTART.ko.md)

## 서드파티 구성요소

- BepInEx 6 — LGPL-2.1-only
- .NET 8 MonoVM (`Microsoft.NETCore.App.Runtime.Mono.*`) — MIT
- Dobby (jmpews/Dobby, `b0176de`) + iOS execute-only 패치
