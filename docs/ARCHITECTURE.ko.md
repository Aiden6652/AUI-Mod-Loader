# 아키텍처

[简体中文](ARCHITECTURE.md) · [English](ARCHITECTURE.en.md)

## 경계

- 게임 본체는 **AOT IL2CPP**이며 Mono가 아닙니다. 호스트는 AOT 코드를 재컴파일하거나 `GameAssembly` / `UnityFramework`를 교체하지 않습니다.
- 소스 빌드 arm64 MonoVM은 모드 IL에만 JIT를 제공하며 런타임 심볼과 interop 어셈블리로 게임 IL2CPP 도메인과 브리지됩니다.
- dylib 주입 외의 IPA 수정 없음, 모드 DLL 수정 없음, PC 네이티브 멀티플레이 변경 없음.
- 탈옥 없음: 시스템 보호를 우회하지 않으며 애플이 디버깅용으로 제공하는 `CS_DEBUGGED` / `MAP_JIT` 경로만 사용합니다.

## 시작 및 로드 체인

```
libnebula_standard.dylib 주입
  ├─ 호스트 생성자: 심볼 해석, MonoVM 초기화, dllmap, P/Invoke shim
  ├─ W^X 페이지 플립 및 Dobby shim 준비
  ├─ 체인 SIGSEGV / SIGBUS 핸들러 등록(명령어 인출 fault + 잘못된 분기 리디렉트)
  ├─ BepInEx 관리형 어셈블리 로드(core / prebuilt-interop / Cecil 패치 산출물)
  └─ BepInEx 체인로더 진입 → PatchAll → Chainloader startup complete
```

## W^X와 코드 페이지 자가 기록

iOS는 실행 페이지에 W^X를 적용하며 UnityFramework `__TEXT`는 서명된 R-X 페이지입니다. 호스트는 다음을 조합합니다:

- **전체 페이지 익명화 + 스레드 정지**: 패치 중 다른 스레드의 명령어 인출을 막고 `sys_icache_invalidate`로 명령어 캐시 일관성을 유지합니다.
- **`MAP_JIT` 플립**: `vm_protect`, `prot=0x3 max=0x7 share=0` 등 상태 간 세그먼트 전환에 윈도우 페이지를 사용해 동시성 경합을 줄입니다.
- **핸들러 폴백**: 명령어 인출 fault 시 페이지 속성으로 RX 복구 필요 여부를 판단해 최대 4096회 처리하고 `[R261] 取指fault`를 기록합니다.

## 잘못된 분기 총괄 처리 (R260 – R294)
실기기에서 AOT 코드가 탈취되어 0 또는 쓰레기 데이터 페이지에서 명령어를 인출할 수 있습니다. 판정 기준은 다음으로 수렴했습니다:

| 조건 | 의미 |
|---|---|
| `x16/x17 == PC` | 전형적인 잘못된 분기 레지스터 특징 |
| `pc_bad260` | PC와 `pc-4` 모두 읽을 수 있고 전부 0. 읽기 실패는 R261 명령어 인출 fault로 넘겨 정상 프롤로그 오판 방지 |
| `pc_noexec265` | PC 페이지 `max_protection`에 `VM_PROT_EXECUTE` 없음. 전부 0인 경우와 쓰레기 데이터인 경우 모두 포함 |
| `pc_udf267` | PC 페이지가 읽기 가능하고 `*(volatile uint32_t *)PC` 상위 16비트가 0(ARM64 `UDF` 미정의 명령 공간)이면 `max`에 X가 남은 문자열 데이터 페이지 낙착도 포착 |
| `r269_pair`(R270에서 64슬롯) | 동일 `(LR, target)`가 2회 이상 적중하면 확정, 확정 쌍은 영구 보존됨; 정상 JIT W^X 명령어 인출 fault에서는 `x16/x17 == PC`가 성립하지 않아 오판 없음 |
| AOT 진입점 전체 16바이트 복원 + 등가 리디렉트 + 정지 샘플링(R274) | `bl=0x94011ea4`와 목표 진입점의 `add x17,x17,#imm; br x17` 배드 스텁이 동시에 일치할 때만 검증된 IPA `0x1a8e4b8` 원본 16바이트(`a9be4ff4 / a9017bfd / 910043fd / aa0003f3`)를 dual-map RW 별칭으로 복원하고 워드별 읽기 검증 + icache flush로 R273 8바이트 복원 잔여 hook 꼬리 해결(핸들러 내 파일 I/O·malloc 0); 이후 `LR-4`의 실제 `bl` 목표로만 PC 변경, AOT 호출 절대 미건너뛰어 PC와 완전 동일; R276은 `target-4`의 `adrp x17`(`0x9025f551` → IPA `0x17ffce4b`)까지 복원해 총 20바이트 워드별 검증으로 R274의 `4B4` 미복원 정지를 수정; 복원 후 순수 mach 백그라운드 스레드가 무한 루프로 1초마다 전 스레드 `pc/lr/sp/fp/x16/x17` 및 `target-4`부터 현재 5워드 기록(R274 샘플러 30s 조기 종료 수정; mono attach·dladdr 없음, 데드락에도 기록); 65536 상한·표류 절전·수렴 진단 유지 |
| `pc_unmapped270` / 대상 spin(R270) | PC 페이지 미매핑도 낙착으로 판정; LR·대상에 이미지/공유 제한 없이 R-X 및 유효 명령만 검사; 대상이 일시적 W^X 창에 있으면 512×100µs spin 후 재확인, 디코딩·대상이 지속 실패할 때만 LR로 복귀 |
| 0으로 채워진 스택 / RW 데이터 페이지 쓰레기 | 보조 현장 증거 |
| `LR`이 UnityFramework R-X 페이지 | `LR-4` 증거의 신뢰성 보장 |
| `LR-4` CPU 직독 | 체인 핸들러에서 `__TEXT(share=1/prot=5)`에 대한 `vm_read_overwrite`는 성공을 반환하지만 0을 채우므로 `*(volatile uint32_t *)(lr-4)` 사용 필수 |
| `bl imm26` / `blr Xn` 디코드 | `ucontext`의 PC를 실제 목표로 보정하고 `LR` 유지. 페이지 플립·훅 변경·AOT 및 모드 수정 없음 |

R266에서 잘못된 분기 상한을 256에서 **4096**으로 올려 R261 명령어 인출 fault 상한과 맞췄고, 상한 도달로 멈추는 문제를 없앴습니다.

## Dobby shim

- `R60`: Dobby를 메인 dylib에 정적 링크하지 않으면 체인로더가 `DllNotFoundException`을 던집니다.
- `R61`: BepInEx6 IL2CPP의 `DobbyDetour`는 2단계 `DobbyPrepare` / `DobbyCommit`을 사용하며 `nebula_dobby_shim.c`가 `DobbyHook` 위에 구현합니다.
- `R96b`: `DobbyDestroy`는 shim no-op 버전이어야 하고 업스트림 `dobby.cpp.o`는 제외해야 합니다. 그렇지 않으면 `UndoImpl`이 업스트림 `DobbyDestroy` → `DobbyCodePatch`를 호출해 서명된 코드 페이지에 쓰고 `SIGSEGV`가 납니다.
- `R85`: `kernel32.dll`을 dllmap으로 메인 dylib 자신에 매핑하고 `GetModuleHandle*` / `GetProcAddress` no-op stub을 강제 내보냅니다.
- `R64c`: `_SystemNative_IsATty`를 강제 내보내 CoreLib P/Invoke 누락을 방지합니다.

`build_ios.sh`가 위 심볼을 모두 검증하며 하나라도 없으면 산출을 거부합니다.

## Cecil IL 패치 (R266 – R268)

`tools/patch_trycast_classptr`가 빌드 시 `Il2CppInterop.Runtime.dll`에 멱등 IL 패치를 적용합니다:

- `Il2CppObjectBase.TryCast<T>()` 및 `UnboxUnsafe<T>()`에서 `Il2CppClassPointerStore<T>.NativeClassPtr == 0`이면 `GetNativeClassPointer(typeof(T))`로 폴백하고 클래스 포인터를 기록합니다.
- `TryCast<T>()` / `Cast<T>()` / `UnboxUnsafe<T>()` 진입부에 `this == null → default(T)` 가드를 추가해 `UnityAction`2.op_Addition`이 null 대리자에 `Cast`를 호출할 때 발생하는 NRE를 수정합니다(PC 의미와 동일).
- **R268 삽입 순서**: R266 프리픽스를 먼저 넣고 null `this` 가드를 뒤에 넣어 가드의 `brtrue`가 프리픽스 진입점을 가리켜야 합니다(`orig` 금지). R267처럼 `brtrue -> orig`면 non-null `this`가 `NativeClassPtr` 폴백을 건너뛰어 `TryCast[Object]` `ArgumentException`이 재발합니다. 검증은 최종 IL 레이아웃에서 수행합니다.
- 정상 경로는 `brtrue`로 원래 진입점에 바로 분기해 추가 비용이 없습니다.
- IL 스택 자체 검사를 포함하며 `dotnet` / `BEPINEX_CORE_DIR` / 도구가 없으면 빌드가 산출을 거부합니다.

## 알려진 제약

- 아직 배포 후보가 없습니다. `Chainloader startup complete` 이후 전체 게임 시작 흐름에 대한 실기기 검증이 진행 중입니다.
- 에뮬레이션과 데스크톱 스모크 테스트는 실기기 검증을 대체할 수 없습니다. AOT 잘못된 분기와 W^X 경합은 실기기에서만 발생합니다.

## MethodInfo 가독성 가드 (R125 → R294c)

`vm_region_64`는 조회 주소 이상의 첫 region 시작만 반환하므로 `a == page`가 아닌 `a <= page < a+sz`로 판정하고 `vm_read_overwrite`로 `methodPointer@+8` 포함 16바이트를 실측해야 한다; R294c 전 오판으로 `il2cpp_runtime_invoke`가 항상 0을 반환했다.
R295는 위 가드 위에 `nebula_method_resolve`를 추가해 `methodPointer==0`일 때 `il2cpp_method_get_name` / `il2cpp_method_get_declaring_type` / `il2cpp_method_get_param_count` + `il2cpp_class_get_method_from_name`으로 바인딩된 `MethodInfo*`를 재바인딩한다; 정상 경로는 원래 포인터 반환.
R296은 R291–R293에서 비활성화된 `il2cpp_resolve_icall` 죽은 분기를 제거하고 재해석 로직을 `EmitBynameRebind`로 통합했다; 빌드 측 `run_patch`는 40개 패치 호출·인자를 그대로 유지한다.
