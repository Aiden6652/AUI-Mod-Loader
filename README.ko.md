# AUI Mod Loader

> ## 개발 상태 (2026-12)
>
> **brk 없는 버전은 개발 중단.** 앱이 UnityFramework 의 서명된 코드 페이지에 직접 쓰는 방식은 iOS 18.6 / M4 에서 동작하지 않습니다 (실기기에서 `vm_write` 154회 전부 실패). IPA 수정 금지, 모드 DLL 수정 금지, PC 멀티플레이와 동일한 동작이라는 전제 아래에서는 당분간 다른 길이 없습니다. 0 brk 를 가능하게 하는 방법이 나타나면 이 분기를 다시 시작하겠습니다.
>
> **brk 버전은 계속 개발.** R214 에서 훅별 brk 를 배치 기록으로 바꿨고, 실기기에서 4배치 / 163훅이 모두 기록되며 멈춤이 없었습니다. R215 는 `Class_FromIl2CppType` 널 포인터를 고쳤습니다. 아직 배포 후보는 없습니다.
>
> 저장소와 CI 는 그대로 둡니다. 기술적 세부 사항과 부딪힌 막다른 길들은 이 저장소의 조사 문서에 적혀 있습니다.

Among Us 의 PC용 BepInEx 모드를 iOS에서 그대로 실행합니다. brk 없는 버전은 중단되고 brk 버전은 계속 개발 중이며, 배포 버전은 없습니다.

이전 이름은 Nebula-iOS-Port 입니다. 대상 모드는 BepInEx 6 + HarmonyX 로 작성된 Among Us 모드인 Nebula on the Ship (NOS) 입니다.

이 프로젝트는 로컬 클라이언트 기술 연구일 뿐이며, Innersloth 및 Nebula on the Ship 제작자와 공식 관계가 없고 공식 서버를 건드리지 않습니다.

[简体中文](README.md) · [English](README.en.md)

## 지금 되는 것

- 주입용 dylib 빌드 — GitHub Actions 에서 통과합니다
- 복호화된 IPA에 dylib 주입, 서명, 사이드로드
- 게임 실행 시 디버거를 붙여 JIT를 켜고, Mono 런타임을 로드한 뒤 순정 `nebula.dll` 을 BepInEx 에 넘김

## 아직 안 되는 것

실기기에서 전체 흐름이 끝까지 동작하지 않습니다. BepInEx 패치 단계는 통과하지만, 메인 메뉴 진입 전에 네이티브 크래시가 나고 음악 브리지에서 널 포인터 예외가 여전히 발생합니다.

지금은 사용할 수 있는 빌드가 없습니다. 저장소와 CI 의 dylib 은 모두 디버깅용이며 배포 후보가 아닙니다.

## 동작 방식

게임 로직은 다시 쓰지 않습니다. Nebula 는 BepInEx/Harmony 모드이고, HarmonyX 는 런타임에 패치를 끼워 넣으며, iOS 는 기본적으로 JIT 는 허용하지 않습니다. 그래서 게임에 dylib 을 주입하고 그 안에 Mono 런타임을 넣어 게임의 IL2CPP 를 브리징함으로써, 순정 모드가 iOS 에서 그대로 돌아가게 합니다. 모드 코드는 한 줄도 건드리지 않으며, 목표는 동작을 PC 와 맞추는 것입니다.

- **Mono 내장**: dylib 이 자체 Mono 런타임을 포함하여 모드에 JIT 를 제공합니다
- **IL2CPP 브리지**: 런타임에 `libil2cpp` 심볼을 해석해 필드를 읽고 쓰고, 메서드 포인터를 가져와 훅을 설치합니다
- **훅**: Dobby 인라인 훅. 쓸 수 있는 JIT 페이지는 직접 기록하고, UnityFramework 의 서명된 코드 페이지는 디버거로 기록합니다 (brk). brk 없는 버전은 중단되고, brk 버전(배치 기록)은 계속 개발됩니다
- **JIT**: 게임 프로세스에 시스템 디버거를 붙이는 방식에 의존합니다. 붙이면 시스템이 `CS_DEBUGGED` 를 설정하고 iOS 가 JIT 를 허용합니다. 이는 iOS 가 디버깅용으로 제공하는 정상 경로입니다
- **APRR / TXM**: 현재 이해로는 시스템 보호를 우회하지 않으며, 애플이 디버깅용으로 남겨 둔 통로를 열어 쓰는 것뿐입니다

## 멀티플레이

초기의 iPad 간 자체 멀티플레이는 폐기했습니다. 자체 프로토콜로 동작을 브로드캐스트하고 양쪽이 각자 상태를 재계산하던 방식이었습니다.

이제 로더는 PC 와 동일한 모드를 실행합니다. 모드 버전과 플러그인이 같으면 PC 와의 멀티플레이가 기본으로 동작합니다. 멀티플레이 기능은 모드 자체에서 오며, 로더가 별도 계층을 추가하지 않습니다.

## 연혁

- 첫 사흘: C 로 Nebula (NOS) 를 다시 쓰고 자체 게임 로직과 네트워크 계층을 구현
- 나흘째부터: 현재의 Mono 내장 로더로 전환해 순정 모드를 그대로 실행. 초기 C 코드는 저장소에서 삭제했고 Mono 경로만 남았습니다

## 저장소 구조

```
src/mono_host/      Mono 내장 호스트: Mono 로드, JIT 탐지, 시작 전환, GC 워치독
scripts/            빌드 및 패키징 스크립트
tools/              주입 및 재서명
.github/workflows/  build-ios.yml 은 호스트 dylib 빌드, build.yml 은 스모크 테스트
```

## 빌드

CI 는 `build-ios.yml` 로 dylib 를 만들고 `build.yml` 로 스모크 테스트를 실행합니다.

로컬 빌드는 Xcode iPhoneOS SDK 가 있는 macOS 가 필요합니다. `scripts/build_mono_ios.sh` 를 실행하세요.

## 주입과 서명

```
./tools/inject.sh <복호화된IPA>
```

서명에 `com.apple.private.skip-library-validation` 이 반드시 포함되어야 합니다. 없으면 iOS 가 주입된 dylib 를 로드하지 않아, 게임은 열리지만 모드가 전혀 동작하지 않습니다.

## 서드파티 구성요소

호스트 dylib 에는 오픈소스 구성요소 몇 개가 컴파일되어 들어가며, 각각 자체 라이선스를 따릅니다:

- Mono 런타임: MIT
- Dobby (인라인 훅): Apache-2.0

모드 쪽의 BepInEx, HarmonyX, Il2CppInterop 는 이 저장소가 배포하지 않으며, 라이선스는 각 상위 프로젝트를 참고하세요.

## 라이선스

GPL-3.0-only. [LICENSE](LICENSE) 참고.
