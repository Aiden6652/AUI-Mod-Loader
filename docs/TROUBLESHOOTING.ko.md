# 로그와 트러블슈팅

[简体中文](TROUBLESHOOTING.md) · [English](TROUBLESHOOTING.en.md)

## 먼저 OOM 여부를 배제하십시오

**메모리 부족으로 처리하지 마십시오.** 크래시 로그에 jetsam 이벤트도 `SIGKILL`도 없다면 명령어 인출 fault(`SIGSEGV` / `SIGBUS`)와 잘못된 분기 리디렉트는 명령어 인출 및 W^X 경합에서 비롯된 자가 복구 런타임 예외이며 OOM이 아닙니다. 사이드로드 중 영상을 보았다는 사실만으로 OOM 증거가 되지 않습니다.

## 핵심 로그 마커

| 마커 | 의미 | 조치 |
|---|---|---|
| `[host][R294]` | 호스트 버전 배너 | 현재 빌드인지 확인 |
| `[R294] ... readable=0` | R294c 이전 오판; `BUILD=2732157`부터는 `pageProt/pageMax/share` 실측 기준; `byname`과 `readable=1`이 함께 나와야 이름 기반 재해석 적용 |
| `[R295] rebind 실패` | IL2CPP 이름 기반 export 미사용 또는 클래스 포인터 0; `[R295] il2cpp 심볼` 4개 포인터 확인 |
| `[R294] ... icall` 태그 사라짐 | R296에서 실행되지 않던 icall 죽은 분기 제거; `[R294] ... byname/method` 및 `[R295] ... baked` 확인 |
| `[R288] 하트비트` / `[R288] UnityDL` / `[R288] NebulaPump 해석` / `[R288] NebulaPump calls` / `[R288-M] NebulaPump drove managed coroutine frames` | 읽기 전용 100ms 메인 큐 하트비트 + 120Hz vsync 프로브; Unity 복구 알림 미발행 |
| `[R278] t0 pulse` | `unique_pc` 高→Unity 在跑帧，问题在 NOS 协程/渲染；单一 PC→主循环停帧 |
| `PatchAll seq=339 ok=330` | BepInEx 패치 진행 완료 | 정상 |
| `Chainloader startup complete` | BepInEx 체인로더 완료 | 정상 |
| `[R261] 取指fault ... prot=0x3 max=0x7` | 실행 불가 W^X 페이지 명령어 인출 fault | 페이지 플립으로 자가 복구, 소량은 정상 |
| `[R270] 坏跳转重定向 kind=bl-target` | PC를 실제 AOT 목표로 보정 | 정상 |
| `[R274] 16바이트 원본 복원` | IPA 원본 16바이트 전체 복원 및 4워드 읽기 검증 성공 시 AOT 함수 실행·무한루프 소멸 | `readback=NG`면 dual-map 쓰기 실패; 복원 성공 후 로그 없으면 `[R276] 정지 샘플 alive` 전 스레드 `pc/lr/sp/fp/x16/x17` 및 `target-4`부터 5워드로 데드락 지점 특정 |
| `[R262] 退回LR取证` | 리디렉트 조건 미충족, LR로 폴백 | `lr-4`와 PC 페이지 속성 확인 |
| `[R264] LR-4直读 cpu=... vm_kr=... vm=...` | `LR-4` CPU 직독으로 BL 디코드 | `cpu`와 `vm`이 다르면 `vm_read`가 0을 채운 것으로 R264가 수정한 현상 |
| `[R266]` Cecil 패치 로그 | `NativeClassPtr` 폴백 활성 | 정상 |
| `ArgumentException: Il2CppSystem.Object is not an Il2Cpp reference type` | 프록시 클래스 `NativeClassPtr == 0` | R266 `TryCast` / `UnboxUnsafe` 폴백이 대응 |
| `Error loading [NebulaLoader]` | 모드 로더 시작 실패 | 이 줄만 보지 말고 앞선 PatchAll 및 잘못된 분기 로그 확인 |

## 흔한 증상

| 증상 | 원인 | 해결 |
|---|---|---|
| 게임은 열리는데 모드가 전혀 안 됨 | `com.apple.private.skip-library-validation` 누락 | 재서명 시 entitlement 추가 |
| `DllNotFoundException: dobby` | Dobby가 메인 dylib에 정적 링크되지 않음 | `build_ios.sh`로 재빌드 후 `DobbyHook` 내보내기 확인 |
| `EntryPointNotFoundException: DobbyPrepare` | `nebula_dobby_shim.c` 미링크 | `DobbyPrepare` / `DobbyCommit` 내보내기 확인 |
| `UndoImpl` 쓰기 반환 `SIGSEGV` | shim no-op 대신 업스트림 `DobbyDestroy` 호출 | `DobbyDestroy` 내보내기 및 `DobbyGetVersion` 부재 확인 |
| `EntryPointNotFoundException: IsATty` | `_SystemNative_IsATty` 미내보내기 | `build_ios.sh`에서 강제 내보내기 |
| `GetModuleHandleW` 심볼 없음 | `kernel32` no-op stub 미내보내기 | `R85` 심볼 전체 확인 |
| 잘못된 분기 상한 도달 후 멈춤 | 256 상한 부족 | R266으로 업그레이드(상한 4096) |
| 정상 AOT 프롤로그 오판 | `vm_read` 실패를 전부 0으로 오인 | R262 이상으로 업그레이드(PC와 `pc-4` 모두 읽히고 전부 0) |

## 로그 제보 시 포함할 항목

1. 호스트 로그 전체(`[host][R266]` 배너와 `PatchAll` 줄 포함)
2. 크래시 직전 `[R261]` / `[R260]` / `[R262]` / `[R264]` 마지막 50줄
3. 기기 모델 및 iOS 버전(예: `iPad16,3 / iOS 18.6`)
4. 패키지 / 커밋 ID(예: `BUILD=5539fd131e3b`)
5. JIT 활성 여부, 사이드로드 방식, IPA 2차 암호화 여부

## 빌드 시 자체 검증

`src/mono_host/build_ios.sh`가 다음을 강제 검증하며 실패 시 `.dylib`을 산출하지 않습니다:

- `mono_jit_init` / `mono_domain_assembly_open` / `mono_runtime_invoke` / `mono_gc_collect`
- `DobbyHook` / `DobbyPrepare` / `DobbyDestroy`
- `_SystemNative_IsATty`
- `kernel32` no-op stub 전체 심볼
- `BEPINEX_CORE_DIR`, `dotnet`, Cecil 패치 도구 구비
- 출력 디렉터리에 `.dylib`이 정확히 1개
| `[R284-M]` (태그는 `[R283-M]` 유지) | `WrapToIl2Cpp ENTER` / `IME ctor ENTER` / `MoveNext ENTER` / `MoveNext RET=1/0`: ENTER만 있고 MoveNext 없음 = Unity가 코루틴을 구동하지 않음; RET=0/1 = 코루틴 실행 중, `PreloadManager` 확인 |
| `[R283-IMG]` | 부팅기 dyld 이미지 베이스 표, `[R277] fp#... [R283] <이미지>+0x<오프셋>`와 함께 t0 정지 코드 귀속 판정 |
