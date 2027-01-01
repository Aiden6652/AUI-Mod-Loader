# 빠른 시작

> JIT가 활성화된 탈옥하지 않은 iOS 기기(iPad / iPhone)와 주입·재서명용 macOS 또는 Windows PC 대상입니다.
> 현재 개발 빌드이며 산출물은 디버깅용으로 배포 후보가 아닙니다.

[简体中文](QUICKSTART.md) · [English](QUICKSTART.en.md)

## 1. 호스트 dylib 받기

GitHub Actions의 **iOS 交叉编译 (arm64)** 워크플로에서 artifact `nebula-il2cpp-host-ios`를 다운로드하고 `libnebula_standard.dylib`을 압축 해제합니다.

로컬 빌드도 가능합니다(macOS + Xcode iPhoneOS SDK 필요):

```bash
bash scripts/build_mono_ios.sh
bash src/mono_host/build_ios.sh "$HOME/mono-installs"
```

## 2. 복호화된 IPA 준비

대상 게임의 **복호화(암호 해제) IPA**가 필요하며 2차 암호화가 없어야 합니다. `libnebula_standard.dylib`과 BepInEx 디렉터리(`BepInEx/core/`, `BepInEx/plugins/` 등)를 준비합니다.

## 3. 주입 및 재서명

```bash
./tools/inject.sh <복호화된IPA>
```

필수 서명 entitlement:

- `com.apple.private.skip-library-validation`: 없으면 iOS가 주입된 dylib를 거부해 게임은 열리지만 모드가 동작하지 않습니다
- `get-task-allow`: 디버거 부착으로 JIT를 켤 수 있게 합니다

SideStore / Sideloadly / LiveContainer 등으로 사이드로드 설치합니다.

## 4. JIT 활성화 후 실행

실행 시 디버거를 부착해 시스템이 `CS_DEBUGGED`를 설정하게 하고 iOS가 JIT를 허용하도록 합니다(미설정 `scripts/StikDebug-Nebula.js` 또는 동등한 디버거 부착 방식 사용).

## 5. 로그 확인

호스트 로그는 syslog과 기기 `Documents/` 아래 로그 파일에 기록됩니다. 실기기 검증 시 핵심 마커:

| 마커 | 의미 |
|---|---|
| `[host][R277]` | 현재 호스트 버전 배너 |
| `[R294] 하트비트` / `[R283-M]` / `[R283-IMG]` | 읽기 전용 vsync 하트비트; `[R283-M] WrapToIl2Cpp ENTER`, `IME ctor ENTER`, `MoveNext ENTER/RET=1/0`로 로딩 코루틴 구동 여부 판정; `[R283-IMG]` 이미지 베이스 표 및 fp 체인 `<이미지>+0x<오프셋>`으로 정지 위치 특정 |
| `[R294] ... method/byname/icall` | 호스트 hlog 진단: `readable` / `methodPointer` / `pageProt,pageMax,share`로 baked MethodInfo 가독성·이름 기반 재해석 결과 확정; BUILD=2732157이 R294c |
| `[R295] il2cpp 심볼` / `[R295] rebind` / `[R295] op_Inequality baked` | 범용 MethodInfo 리바인딩·정적 연산자 폴백 진단; BUILD=e8d09e6이 R295 |
| `[R294/R295] GameObject/Object 이름 기반 재해석` | R296 정리 후 CI 로그 문구(기존 `[R294] GameObject icall 직호출`은 폐기, icall 분기 제거됨) |
| `[R278] t0 pulse` | 라운드당 125×8ms Unity 메인 스레드 PC 펄스(unique_pc/top5), 프레임 진행/정지 판별 |
| `[R277] 分组` | 대기 스레드를 `(pc,lr,x16)`별 그룹화해 대표 스레드의 AAPCS64 fp 체인 + 스택 8워드 기록, 대기 락/포트 특정 |
| `PatchAll seq=... ok=...` | BepInEx 패치 진행(R265 실기기 `seq=339 ok=330`) |
| `Chainloader startup complete` | BepInEx 체인로더 완료 |
| `[R261] 取指fault` | W^X 명령어 인출 fault, 페이지 플립으로 자가 복구 |
| `[R270] 坏跳转重定向` / `[R264] LR-4直读` | 잘못된 AOT 분기를 실제 목표로 리디렉트 |
| `[R274] 16바이트 원본 복원` | IPA 원본 16바이트 전체 복원, `readback=OK` 시 실제 AOT 함수 실행(건너뜀 없음) |
| `[R276] 20바이트 원본 복원` | `target-4`의 `adrp x17 → b 0x1a81de0` 포함 20바이트 복원, `readback=OK` 시 원본 함수 완전 실행 |
| `[R276] 정지 샘플 alive` | 복원 후 무한 루프로 1초마다 전 스레드 `pc/lr/sp/fp/x16/x17` 및 `target-4`부터 5워드 기록 |
| `[R268]` Cecil 패치 로그 | `TryCast` / `Cast` / `UnboxUnsafe`의 null `this` 가드 + `NativeClassPtr` 폴백 활성 |

명령어 인출 fault와 잘못된 분기 로그가 나온 것 자체는 크래시를 뜻하지 않습니다. 자세한 판독은 [로그와 트러블슈팅](docs/TROUBLESHOOTING.ko.md)을 참고하세요.

## 자주 겪는 함정

- **게임은 열리는데 모드가 안 됨**: 서명에 `com.apple.private.skip-library-validation` 누락
- **JIT가 안 켜짐**: 디버거 미부착 또는 `get-task-allow` 누락
- **BepInEx 디렉터리를 못 찾음**: `Documents/BepInEx` 또는 IPA 내 해당 경로에 core / plugins가 있는지 확인
- **OOM이 아님**: jetsam / `SIGKILL`이 없다면 명령어 인출 fault와 잘못된 분기는 자가 복구 예외이므로 메모리 부족으로 처리하지 말 것

상세 메커니즘은 [아키텍처](docs/ARCHITECTURE.ko.md) 참고.
