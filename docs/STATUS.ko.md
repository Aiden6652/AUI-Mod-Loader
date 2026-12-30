# 실기기 상태와 검증

[简体中文](STATUS.md) · [English](STATUS.en.md)

> 최종 업데이트: 2026-12-31 / R266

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
| R266 | 상한 4096으로 상향, `TryCast` / `UnboxUnsafe` `NativeClassPtr` 폴백 패치 추가; CI 빌드 및 실기기 재검증 진행 중 |

## 현재 결론

- BepInEx 체인로더가 실기기에서 `Chainloader startup complete`까지 실행됩니다.
- 명령어 인출 fault와 잘못된 분기는 모두 자가 복구됩니다. 로그에 jetsam / `SIGKILL`이 없으며 **OOM이 아닙니다**.
- 아직 배포 후보가 아닙니다. R266 실기기 재검증으로 잘못된 분기 상한이나 `NativeClassPtr == 0`으로 전체 시작 흐름이 막히지 않는지 확인해야 합니다.

## 다음 단계

1. R266 실기기 재검증: `[R266]` 배너, `PatchAll seq=339 ok=330`, `Chainloader startup complete` 이후 게임 시작 흐름이 계속 진행되는지 확인
2. 누락된 잘못된 분기 패턴이 있으면 `[R262] 退回LR取证` 및 `[R264] LR-4直读` 현장 증거로 판정 기준 확장
3. 공식 BepInEx 6 전체 체인의 iOS 네이티브 포트인 [iceInEx](https://github.com/Aiden6652/iceInEx)와 상호 검증 후, iceInEx 실기기 통과 시 ice star의 로드 체인을 교체
