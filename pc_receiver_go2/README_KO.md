# Go PC Receiver

`pc_receiver`의 Python 수신기를 Go로 옮긴 구현입니다. 수신 로직은 Go 표준 라이브러리로 구성하고, Windows 로컬 UI에는 Walk를 사용합니다. CGO 없이 Windows 실행 파일을 만들 수 있습니다.

## 제공 기능

- ESP32-P4 TCP 전송 프로토콜 v1과 토큰 인증
- 파일 크기와 CRC32 검증, 실패 시 `ACK_RETRY`
- `.part` 임시 파일과 검증 완료 후 최종 이름 변경
- 장치 ID/transfer ID 기반 영구 중복 수신 방지
- JPEG 최신 이미지 미리보기, RAW(CR2/CR3/CRW) 원본 저장
- HMAC-SHA256 기반 UDP 조리개/촬영 명령
- UDP 5003 S3 대상 provisioning과 인증 ACK 확인
- Python `receiver_config.json`의 문자열/숫자 혼합 설정 호환
- 브라우저가 필요 없는 Windows 로컬 UI와 이미지 미리보기
- 호환용 loopback(`127.0.0.1`) 웹 UI 옵션

중복 수신 이력은 SQLite 대신 외부 의존성이 없는 append-only `receiver_history.jsonl`에 저장합니다. 기존 Python의 `receiver.db` 내용은 자동 이관하지 않으므로, 두 수신기를 처음 전환할 때 이미 받은 사진이 한 번 다시 전송될 수 있습니다. 같은 파일명이 있으면 transfer ID를 붙여 원본을 덮어쓰지 않습니다.

## 단일 카메라 수신 최적화

송신 프로토콜과 `READY → FILE_DATA → FILE_END → ACK` 순서는 변경하지 않고 수신 내부만 최적화했습니다.

- 최대 16MiB인 `FILE_DATA` payload를 통째로 할당하지 않고 256KiB 고정 버퍼로 스트리밍합니다.
- 고정 버퍼는 `sync.Pool`로 재사용하며 TCP 읽기와 파일 기록, CRC32 계산을 한 경로에서 처리합니다.
- TCP 수신 버퍼는 1MiB로 요청하고 128KiB buffered reader로 작은 헤더 읽기를 묶습니다.
- 기존 연결 시작 시점 기준 30초 만료 대신, 읽기/쓰기 활동마다 갱신되는 30초 무활동 타임아웃을 사용합니다.
- TCP keepalive를 활성화해 끊어진 연결을 운영체제가 정리할 수 있게 했습니다.
- 단일 카메라의 전송 순서를 보존하기 위해 연결과 파일을 불필요하게 병렬화하지 않습니다.

개발 PC의 8MiB loopback 수신 벤치마크(`-benchtime=5x`, 3회)에서는 메모리 할당량이 약 8.40MiB/op에서 59~164KiB/op로 감소했습니다. 처리량 중앙값은 약 201MB/s에서 244MB/s로 측정됐습니다. 이는 로컬 디스크 캐시가 포함된 비교 수치이며 실제 촬영 전송 속도는 Wi-Fi, ESP32 송신 및 SD 카드 속도에 좌우됩니다.

## 실행

개발 실행:

```powershell
cd pc_receiver_go
go run .
```

인자 없이 실행하면 Windows 로컬 UI 창이 표시됩니다. UI에서 펌웨어의 `CONFIG_TETHER_AUTH_TOKEN`과 같은 토큰을 입력하고 서버를 시작합니다.

로컬 UI 창을 닫으면 TCP 수신 서버를 정리한 뒤 Go 프로세스도 함께 종료됩니다. 기존 웹 UI가 필요한 경우 `--web-ui`를 사용하며, 이 모드에서는 마지막 UI 탭을 닫았을 때 프로세스가 종료됩니다.

명령줄 수신:

```powershell
go run . `
  --bind 0.0.0.0 `
  --port 5001 `
  --output C:\Photos\Canon `
  --token "<펌웨어와-같은-토큰>"
```

주요 옵션:

| 옵션 | 기본값 | 설명 |
| --- | --- | --- |
| `--gui` | 인자 없을 때 자동 | Windows 로컬 UI 실행 |
| `--web-ui` | 꺼짐 | 호환용 로컬 웹 UI 실행 |
| `--no-browser` | 꺼짐 | 웹 UI 실행 시 브라우저 자동 열기 비활성화 |
| `--web-address` | `127.0.0.1:0` | 웹 UI의 loopback 주소. 포트 `0`은 자동 선택 |
| `--history` | 실행 파일 옆 `receiver_history.jsonl` | 중복 수신 이력 |
| `--db` | 없음 | 기존 명령과의 호환을 위한 `--history` 별칭 |
| `--config` | 실행 파일 옆 `receiver_config.json` | UI 설정 파일 |

## 테스트와 Windows 빌드

```powershell
cd pc_receiver_go
go test -count=1 ./...
go test -run '^$' -bench '^BenchmarkReceiveEightMiB$' -benchmem ./...
.\build.ps1
```

빌드 결과:

- `dist\CanonTetherReceiverGo.exe`: 콘솔 창 없는 GUI 실행 파일
- `dist\CanonTetherReceiverGoCLI.exe`: 로그를 볼 수 있는 CLI 실행 파일

두 실행 파일 모두 Go 런타임이나 Python 설치 없이 단독 실행할 수 있습니다. `build.ps1`은 `CanonTetherReceiverGo.ico`와 DPI 매니페스트를 Windows 리소스로 포함합니다.

## 데이터와 보안

- 설정, 수신 이력, 기본 수신 폴더는 실행 파일 옆에 생성됩니다. 쓰기 가능한 폴더에 실행 파일을 두십시오.
- 설정 파일에는 TCP 토큰과 UDP HMAC 키가 평문으로 저장됩니다.
- 웹 UI는 loopback 요청만 허용합니다. TCP 5001은 기존 수신 동작을 위해 설정한 바인드 주소에 열립니다.
- TCP 구간은 토큰과 CRC를 사용하지만 TLS가 아닙니다. 신뢰할 수 있는 LAN/VPN에서 사용하십시오.
