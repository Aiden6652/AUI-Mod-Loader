# 실기기 상태와 검증

[简体中文](STATUS.md) · [English](STATUS.en.md)

> 최종 업데이트: 2027-01-01 / R290

## 테스트 환경

| 항목 | 값 |
|---|---|
| 기기 | iPad16,3 (M4) |
| OS | iOS 18.6 |
| JIT | 활성화(디버거 부착) |
| 게임 | AOT IL2CPP, 순정 IPA(호스트 dylib만 주입) |
| 모드 | 순정 BepInEx 6 / HarmonyX 모드 DLL, 수정 없음 |

## 검증 타임라인

| 버전 | 실기기 결과 |
|---|---|
| R260 | `Error loading` 사라짐; `PatchAll seq=339 ok=330`; 탈취된 `bl` 식별 및 PC를 실제 분기 목표로 보정 |
| R261 | `PatchAll seq=339 ok=330`; 명령어 인출 fault 19회 전부 자가 복구; W^X fault 폴백 수렴 |
| R262 | `PatchAll seq=336 ok=328`; 명령어 인출 fault 10회 전부 자가 복구; 정상 AOT 프롤로그 오판 제거 |
| R263 | `LR-4` 연속 5회 0 반환; 체인 핸들러에서 `vm_read_overwrite`가 `__TEXT`에 0을 채우는 문제 위치 특정 |
| R264 | `PatchAll seq=339 ok=330`, `Chainloader startup complete`; `LR-4` CPU 직독으로 `0x94011ea4` 디코드, 실제 AOT 목표로 잘못된 분기 2회 리디렉트 |
| R265 | `PatchAll seq=339 ok=330`, `Chainloader startup complete`, 명령어 인출 fault 13회 전부 자가 복구, 잘못된 분기 리디렉트 256회 성공하나 256 상한 도달; 실행 불가 PC 페이지로 판정 확장 |
| R266 | 상한 4096으로 상향, `TryCast` / `UnboxUnsafe` `NativeClassPtr` 폴백 패치 추가; 실기기에서 상한 포화 해소, `TryCast[Object]` 예외 노출 |
| R267 | 실기기 재검증(저전력 모드 꺼짐): `PatchAll seq=339 ok=330`, `Chainloader startup complete`, 잘못된 분기 283/4096회 리디렉트, `ArgumentException` 해소; `UnityAction`2.op_Addition`의 null `this` NRE와 PC의 UDF 데이터 페이지 낙착 노출 |
| R268 | R267 실기기 재검증에서 Cecil IL 회귀 노출: `brtrue -> orig`가 R266 프리픽스를 건너뛰어 `TryCast[Object]` `ArgumentException` 재발 및 4096/4096 잘못된 분기 연쇄 발생; 삽입 순서와 최종 IL 스택 검증 수정 |
| R269 | R268 실기기 `BUILD=eb68073b3ba4`: `Error loading [NebulaLoader]` 완전 소멸, `mono_runtime_invoke` 관리 예외 없음, `PatchAll seq=339 ok=330`, `Chainloader startup complete`, `sceneLoaded`가 NOS 코루틴 구동; 동일 AOT `bl`이 +0x790 간격으로 1MB 익명 데이터 영역을 565/4096회 훑은 뒤 PC가 포인터 데이터 페이지에 낙착해 UNKNOWN, `(LR,target)` 반복 확인 추가 후 재검증 대기 |
| R290 | 스택이 `CreateObject` NRE를 `GameObject::get_transform()` null 반환으로 확정; `UnityEngine.CoreModule.dll`에 이름 기반 재해석 폴백 + 포인터 로깅 추가(정상 경로 무변경) |
| R291 | icall 직호출 + 호스트 진단 도입; 자체 점검에서 icall 성공 분기 fall-through 발견, R294에서 수정 |
| R292 | fall-through 수정; 실기기에서 get_transform icall 확인됐으나 calli 스택 순서 반대로 SIGSEGV, R294에서 수정 |
| R293 | calli 스택 순서 수정; 실기기에서 icall 내부 Il2CppExceptionWrapper → SIGABRT, R294 이름 기반 재해석으로 대체 |
| R294 | 실기기 증명: baked 포인터 비0이나 invoke=0·이름 기반 재시도도 0; il2cpp_resolve_icall + calli로 Unity 네이티브 icall 직호출, 호스트 hlog 진단；icall 성공 시 원래 invoke/R290 재시도 구간 건너뜀(이중 생성·결과 덮어쓰기 방지)；R292b 실기기: icall 확인·calli 스택 순서 반대, R294에서 대체；icall 직호출 비활성화, 읽기불가 baked MethodInfo 이름 재해석 후 원래 runtime_invoke, 페이지 속성 진단 추가 |
| R294b/c | Mach 필드 `sharing→shared` 수정; R125 `vm_region_64` 오판을 `vm_read_overwrite` 실측으로 교체; CI 통과, 실기기 검증 대기 |
| R295 | 범용 MethodInfo 이름 기반 리바인딩(`nebula_method_resolve`) + `Object::op_Inequality/op_Equality` 폴백(R245 미바인딩 계열); CI 대기 |
| R296 | 패치 체인 리팩터: 죽은 icall 분기 제거, `EmitBynameRebind`·`run_patch` 통합; 40개 호출 동일성·IL/멱등 통과, CI·실기기 대기 |
| R289 | 예외 체인에 `Exception.StackTrace` + `Exception.ToString()` 추가로 NOS 로딩 코루틴 첫 프레임 `NullReferenceException` 실제 스택 확정(동작 변경 0) |\n| R288 | Unity가 주입 코루틴을 구동하지 않을 때 메인 스레드 120Hz 등가 프레임 펌프 `NebulaPump()` 활성화(Unity 인계 시 자체 종료, 건너뜀·위조 0) |\n| R287 | R285가 합법 JIT W^X 창을 오판해 hits=1024/2048 라이브락으로 MoveNext 정지; PC 페이지 R-X 복귀 대기 후 제자리 재실행 + 8회 차단(건너뜀·위조 0) |\n| R286 | R285 크래시 해결 및 `IME ctor` 최초 출력, `MoveNext`는 0회; 하트비트가 `_displayLink.timestamp` 읽기 전용 관측 후 3회 연속 정지 시에만 공식 `createDisplayLink` 호출(UnityFramework 수정·교체 없음) |\n| R285 | 잘못된 분기 총入口 `pc_noexec270`이 현재 `protection`을 검사하도록 수정(R284 `prot=0x3 max=0x7` SIGBUS 누락 해결), 원본 AOT 타깃으로 등가 리다이렉트·건너뜀·위조 0 |
| R284 | R283 진단 삽입의 불법 IL(void `Console.WriteLine` 뒤 여분 `pop`→`WrapToIl2Cpp` `InvalidProgramException`) 수정, IL 스택 검증기 추가, 이미지 심볼화를 최근 베이스로 변경(동작 변경 0) |
| R283 | 무효가 확인된 반복 Unity 복구 알림 제거 후 읽기 전용 하트비트만 유지; `[R283-M]` 코루틴 구동 프로브와 dyld 이미지 스냅샷으로 t0 fp 체인 심볼화하여 블랙스크린 원인 특정(동작 변경 0) |
| R282 | 공식 `-[UnityFramework pause:false]`로 UnityPause 실호출, appController._displayLink KVC 복구; UnityFramework 교체·자작 BRK 없음, 실기기 NOS 로딩 애니메이션 검증 대기 |
| R281 | R280에서 UnityPause dlsym NULL 및 case=2 미복구 확인; UnityFramework dlopen 후 심볼 획득 + KVC로 UnityAppController._displayLink 복구, 실기기 NOS 로딩 애니메이션 확인 대기 |
| R280 | R279 하트비트/vsync 프로브를 if 분기 자동 복구로 업그레이드: case=1 vsync 드라이버 재구성, case=2 Unity 프레임 콜백 복구; 공식 네이티브 API만, 성능 저하 0, 실기기 블랙스크린 복구 검증 대기 |
| R278 | iPad 화면 크기로 NOS 로딩 애니메이션이 벗어나는 가설 배제; 순수 mach t0 PC 고주파 펄스(125×8ms)로 Unity 프레임 진행/정지 판별, 동작 변경 0, 실기기 블랙스크린 원인 판정 대기 |
| R277 | R276 실기기 20바이트 복원 `readback=OK`, 배드 분기 라이브락 해소, `PatchAll 339/330` + NOS `DebugTools` 기동 후 모든 스레드가 Mach trap 대기에서 정지; `(pc,lr,x16)` 그룹별 순수 mach fp 체인 심화 샘플 추가, 동작 변경 0, 실기기 락/포트 특정 대기 |
| R276 | R274 `pre4=0x9025f551=adrp x17` 실증으로 `4B4`를 `0x17ffce4b`(`b 0x1a81de0`)로 보조 복원(총 20바이트 워드별 검증), R274가 스텁 첫 명령을 복원하지 않아 발생한 정지 수정; 무한 샘플러 유지; 건너뜀·위조 0, PC와 완전 동일; 실기기 재검증 대기 |
| R275 | R274 정지 샘플러 60×0.5s=30s 조기 종료 수정: 무한 루프로 복원 후 1초마다 전 스레드 `pc/lr/sp/fp/x16/x17` 및 target 현재 16바이트 기록, 정지 명령과 재덮어쓰기 여부 특정; 건너뜀·위조 0, PC와 완전 동일; 실기기 재검증 대기 |
| R274 | IPA `0x1a8e4b8` 원본으로 AOT 진입점 전체 16바이트 복원(워드별 읽기 검증), R273의 8바이트 복원이 남긴 hook 꼬리 수정; 복원 후 순수 mach 스레드가 2초마다 전 스레드 `pc/lr/sp/x16/x17` 기록해 정지 위치 특정; 건너뜀·위조 0, PC와 멀티플레이 동일; 65536 상한·표류 절전·수렴 진단 유지, 실기기 재검증 대기 |

## 현재 결론

- BepInEx 체인로더가 실기기에서 `Chainloader startup complete`까지 실행됩니다.
- 명령어 인출 fault와 잘못된 분기는 모두 자가 복구됩니다. 로그에 jetsam / `SIGKILL`이 없으며 **OOM이 아닙니다**.
- 아직 배포 후보가 아닙니다. R274 실기기 `pre4=0x9025f551`(`adrp x17`)로 12바이트 hook 스텁이 `4B4`에서 시작하며 R274가 이를 복원하지 않았음이 확정됨; R276이 20바이트 복원을 완료하고 무한 샘플러를 유지, R276 실기기 20바이트 복원 성공 및 라이브락 해소, R277 그룹별 fp 스택 샘플로 복원 후 전역 대기 교착 위치 특정, 실기기 재검증 대기.

## 다음 단계

1. R277 실기기 재검증: `[R277] 分组` 그룹과 t0 메인 스레드 `fp#` 경로로 대기 중인 락/Mach 포트를 특정; 정지 시 전체 `nebula_host.txt`, `nebula_trace.txt` 전송
2. 누락된 잘못된 분기 패턴이 있으면 `[R270] 坏跳转退回LR`, `PC_CTX` 및 `LR-4` 현장 증거로 판정 기준 확장
3. 공식 BepInEx 6 전체 체인의 iOS 네이티브 포트인 [iceInEx](https://github.com/Aiden6652/iceInEx)와 상호 검증 후, iceInEx 실기기 통과 시 Ice star의 로드 체인을 교체
