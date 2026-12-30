# 빠른 시작

> 디버그 JIT가 가능한 탈옥하지 않은 iOS 기기(iPad / iPhone)와 주입·재서명용 macOS 또는 Windows PC 대상입니다.
> 현재 자가 복구 체인은 R261/R265 버전이며 CI 패키징 및 실기기 검증 진행 중, 배포 후보가 없습니다.

[简体中文](QUICKSTART.md) · [English](QUICKSTART.en.md)

## 1. 산출물 받기

`iceinex` 브랜치 푸시 시 **Ice star (iceinex chain)** 워크플로가 실행되며 `iceinex` artifact를 다운로드해 압축 해제합니다:

```
libiceinex.dylib
iceinex/core/*.dll
iceinex/config/iceinex.cfg
native/libSystem.*.dylib
```

## 2. 복호화된 IPA 준비

대상 게임의 **복호화(암호 해제) IPA**가 필요합니다. `libiceinex.dylib`를 `*.app/`에 주입하고 `iceinex/core/`를 `*.app/iceinex/core/`에 복사합니다(읽기 전용 bundle, 첫 실행 시 `Documents/iceinex/core`로 동기화).

## 3. 재서명

서명에 다음이 반드시 포함되어야 합니다:

- `com.apple.private.skip-library-validation`: 없으면 iOS가 주입된 dylib를 거부
- `dynamic-codesigning`: 디버그 JIT 코드 서명 매핑에 필요

SideStore / Sideloadly / LiveContainer로 사이드로드 설치합니다.

## 4. JIT 활성화 후 실행

디버거(StikDebug / debugserver)를 부착해 `CS_DEBUGGED`가 설정되도록 한 뒤 App을 실행합니다. 호스트는 기본 60초 대기하며 `BEPINEX6_JIT_WAIT_MS`로 변경 가능, `BEPINEX6_IOS_UNITY_FRAMEWORK`로 UnityFramework 경로를 수동 지정할 수 있습니다.

## 5. 플러그인과 로그

- 플러그인: `$HOME/Documents/iceinex/plugins/`, 설정: `$HOME/Documents/iceinex/config/`
- 호스트 로그: `$HOME/Documents/iceinex/iceinex-host.log`(`.prev` 로테이션으로 이전 크래시 현장 보존)
- 예외 로그는 `Documents/BepInEx`에 기록

핵심 로그 마커:

| 마커 | 의미 |
|---|---|
| `chained crash handlers installed` | R261 W^X 명령어 인출 fault + R265 잘못된 분기 리디렉트 활성 |
| `[R261] 取指fault #N` | W^X 페이지에 X가 없어 R-X로 전환해 자가 복구 |
| `[R265] 坏跳转重定向 kind=...` | PC를 실제 AOT 목표로 보정, `(n=%d/256)`은 현재 횟수 |
| `[iceinex] ReadCode FAILED` | execute-only 페이지 `vm_read` 실패, 페이지 보호 확인 필요 |

## 자주 겪는 함정

- **게임은 열리는데 모드가 안 됨**: `com.apple.private.skip-library-validation` 누락 또는 디버거 미부착
- **호스트가 JIT 대기에서 멈춤**: 60초 내 `CS_DEBUGGED` 미수신, 사이드로드 방식 및 디버거 부착 시점 확인
- **`global-metadata.dat`를 못 찾음**: Unity 버전별 레이아웃 차이, `IOSNative.FindGlobalMetadata()`가 다중 레이아웃 검색 수행
- **OOM이 아님**: jetsam / `SIGKILL`이 없다면 명령어 인출 fault와 잘못된 분기는 자가 복구 예외이므로 메모리 부족으로 처리하지 말 것

상세 메커니즘은 [포팅 목록](PORTING.ko.md) 참고.
