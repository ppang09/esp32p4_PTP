# Go PC Receiver

`pc_receiver`의 Python 수신기를 Go로 옮긴 구현입니다. 수신 로직은 Go 표준 라이브러리로 구성하고, Windows 로컬 UI에는 Walk를 사용합니다. CGO 없이 Windows 실행 파일을 만들 수 있습니다.

## 제공 기능

- ESP32-P4 TCP 전송 프로토콜 v1과 토큰 인증
- Canon EOS 5D Mark IV용 인증 FTP 서버와 TCP/FTP 선택 설정
- FTP 액티브(`PORT`)·패시브(`PASV`) 전송, 대상 폴더 생성/탐색
- 파일 크기와 CRC32 검증, 실패 시 `ACK_RETRY`
- `.part` 임시 파일과 검증 완료 후 최종 이름 변경
- 장치 ID/transfer ID 기반 영구 중복 수신 방지
- JPEG 최신 이미지 미리보기, RAW(CR2/CR3/CRW) 원본 저장
- HMAC-SHA256 기반 UDP 조리개/촬영 명령
- UDP 5003 S3 대상 provisioning과 인증 ACK 확인
- shared HMAC 인증 S3 자동 discovery와 기존 config v1 호환
- Python `receiver_config.json`의 문자열/숫자 혼합 설정 호환
- P4 COM/HELLO 자동 탐색과 최초 실행 Walk Setup Wizard
- P4 Wi-Fi 스캔, PC route IPv4 자동 선택, 256-bit token 자동 생성
- 브라우저가 필요 없는 미리보기 중심 Windows UI와 Settings/Advanced
- 호환용 loopback(`127.0.0.1`) 최소 웹 UI

중복 수신 이력은 SQLite 대신 외부 의존성이 없는 append-only `receiver_history.jsonl`에 저장합니다. 기존 Python의 `receiver.db` 내용은 자동 이관하지 않으므로, 두 수신기를 처음 전환할 때 이미 받은 사진이 한 번 다시 전송될 수 있습니다. 같은 파일명이 있으면 transfer ID를 붙여 원본을 덮어쓰지 않습니다.

FTP 업로드도 임시 파일에 먼저 기록한 뒤 데이터 연결이 정상 종료된 경우에만 최종 이름으로 바뀝니다. FTP에는 P4의 transfer ID가 없으므로 `receiver_history.jsonl` 중복 판정은 적용하지 않으며, 같은 이름이 이미 있으면 기존 파일 대신 고유 접미사가 붙은 새 파일로 저장합니다.

## Canon 5D Mark IV FTP 설정

Settings / Advanced의 **수신 방식**에서 `FTP (Canon 5D Mark IV)`를 선택하고 FTP 사용자 이름과 비밀번호를 지정합니다. 기본 제어 포트는 `2121`, 패시브 데이터 포트는 `50020`입니다. 기존 설정 파일에는 `receive_mode`가 없으므로 자동으로 TCP 모드로 유지됩니다.

카메라의 FTP 연결 설정은 다음 값으로 맞춥니다.

1. FTP 모드는 `FTP`를 선택합니다. 이 수신기는 FTPS가 아닙니다.
2. 서버 주소에는 카메라와 같은 네트워크에서 보이는 PC의 IPv4 주소를 입력합니다.
3. 포트는 Receiver의 `FTP port`와 같은 값(기본 `02121`)을 입력합니다.
4. 로그인 방식은 로그인 이름/비밀번호를 사용하고 Receiver 설정과 같은 값을 입력합니다.
5. 대상 폴더는 루트 폴더 또는 카메라가 생성할 하위 폴더를 선택할 수 있습니다. `Directory structure: Camera`도 지원합니다.
6. 카메라의 `Passive mode`를 켜면 Receiver의 `Passive port`도 사용합니다. 끄면 카메라가 연 데이터 포트로 Receiver가 접속하는 액티브 모드를 사용합니다.

Windows 방화벽에는 선택한 네트워크 프로필에 대해 Receiver 실행 파일을 허용해야 합니다. 패시브 모드에서는 TCP `2121`과 `50020`(설정값을 바꾸었다면 그 두 포트)의 인바운드 연결을 모두 허용합니다. Canon 공식 설명도 일반 FTP 포트가 21이며, 오류 41이 발생할 때 패시브 모드를 켜 볼 수 있다고 안내합니다: [EOS 5D Mark IV Wi-Fi 기능 사용 설명서](https://gdlp01.c-wss.com/gds/5/0300024975/02/eos5d-mk4-wff-im2-en.pdf).

## 단일 카메라 수신 최적화

송신 프로토콜과 `READY → FILE_DATA → FILE_END → ACK` 순서는 변경하지 않고 수신 내부만 최적화했습니다.

- 최대 16MiB인 `FILE_DATA` payload를 통째로 할당하지 않고 256KiB 고정 버퍼로 스트리밍합니다.
- 고정 버퍼는 `sync.Pool`로 재사용하며 TCP 읽기와 파일 기록, CRC32 계산을 한 경로에서 처리합니다.
- TCP 수신 버퍼는 1MiB로 요청하고 128KiB buffered reader로 작은 헤더 읽기를 묶습니다.
- 기존 연결 시작 시점 기준 30초 만료 대신, 읽기/쓰기 활동마다 갱신되는 30초 무활동 타임아웃을 사용합니다.
- TCP keepalive를 활성화해 끊어진 연결을 운영체제가 정리할 수 있게 했습니다.
- 단일 카메라의 전송 순서를 보존하기 위해 연결과 파일을 불필요하게 병렬화하지 않습니다.

개발 PC의 8MiB loopback 수신 벤치마크(`-benchtime=5x`, 3회)에서는 메모리 할당량이 약 8.40MiB/op에서 59~164KiB/op로 감소했습니다. 처리량 중앙값은 약 201MB/s에서 244MB/s로 측정됐습니다. 이는 로컬 디스크 캐시가 포함된 비교 수치이며 실제 촬영 전송 속도는 Wi-Fi, ESP32 송신 및 SD 카드 속도에 좌우됩니다.

## 최초 실행 USB Setup

fresh `receiver_config.json`에서는 메인 창 앞에 Setup Wizard가 열립니다.

1. P4 programming/debug USB-C를 연결합니다. Windows COM 후보를 동시에 열어 `P4PV` HELLO에 정상 응답한 장치만 P4로 인정합니다. CH343P의 DTR/RTS는 비활성 idle 상태로 열고, open 시 reset될 수 있는 경우 부팅 완료까지 HELLO를 재시도합니다.
2. P4/C6가 주변 AP를 검색합니다. UI에는 중복 SSID를 줄인 RSSI 순 목록이 표시됩니다.
3. 사용자는 Wi-Fi와 비밀번호, 저장 폴더만 선택합니다. Wi-Fi 비밀번호는 Receiver 설정 파일에 저장하지 않습니다.
4. P4가 association/DHCP를 마치면 Receiver가 P4 목적지 route를 이용해 Windows의 올바른 로컬 IPv4를 선택합니다. 기본 Receiver port는 5001입니다.
5. Receiver가 `crypto/rand`로 256-bit token을 만들고 서버를 시작한 뒤 endpoint/token을 P4 NVS에 전달합니다.
6. P4가 기존 TCP `HELLO` 인증 경로를 재사용해 실제 연결 probe를 수행합니다. 모든 필수 검사 성공 후에만 P4와 PC 양쪽에 `provisioning_complete=true`가 저장됩니다.
7. S3는 선택 단계입니다. P4에서 물리 USB로 읽은 기존 shared key가 유효하면 같은 Wi-Fi에 있는 S3를 인증 broadcast로 찾고 설정합니다. S3가 없거나 key가 비활성 상태여도 기본 tether setup은 완료됩니다.

P4 USB 분리, Wi-Fi 인증 실패, DHCP timeout, Receiver TCP timeout과 인증 거부는 단계별 오류로 표시하며 완료되지 않은 설정은 다음 실행에서 Wizard로 복구합니다. Settings의 `장치 설정 다시 실행`은 기존 token을 유지하고 Wi-Fi를 바꿀 수 있습니다. `P4 provisioning 초기화`는 P4의 `tether_cfg` namespace만 지우며 사진·수신 이력은 건드리지 않습니다.

## 두 번째 실행

새 schema의 완료된 TCP 설정, 유효한 legacy 설정 또는 인증 정보가 갖춰진 FTP 설정은 Wizard 없이 로드되고 선택한 Receiver가 자동 시작됩니다. TCP 모드에서는 P4도 NVS에서 Wi-Fi와 Receiver endpoint/token을 복구하므로 평상시에는 programming USB가 필요하지 않습니다. FTP 모드는 P4 provisioning 없이 Canon 카메라가 PC Receiver에 직접 업로드합니다.

## 실행

개발 실행:

```powershell
cd pc_receiver_go
go run .
```

인자 없이 실행하면 Windows 로컬 UI 창이 표시됩니다. 평상시 메인 화면은 최근 사진 preview, P4/Wi-Fi/Receiver/S3 상태, 작은 activity log와 Settings 버튼만 표시합니다. token/HMAC key는 메인 UI나 상태 snapshot에 노출하지 않습니다.

로컬 UI 창을 닫으면 선택한 수신 서버를 정리한 뒤 Go 프로세스도 함께 종료됩니다. 기존 웹 UI가 필요한 경우 `--web-ui`를 사용합니다. 완료/legacy/FTP 설정은 자동 시작하고 fresh TCP 설정은 서버를 시작하지 않은 채 Native Setup Wizard 사용 안내를 표시합니다. 마지막 UI 탭을 닫으면 프로세스가 종료됩니다.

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
- 설정 파일에는 TCP 토큰, FTP 비밀번호와 UDP HMAC 키가 평문으로 저장됩니다.
- `/api/state`와 Native snapshot에는 token/FTP 비밀번호/HMAC key 값이 포함되지 않습니다. 웹 Settings의 부분 업데이트는 화면에 보이지 않는 기존 secret을 덮어쓰지 않습니다.
- 웹 UI는 loopback 요청만 허용합니다. 선택한 TCP 또는 FTP 서버만 설정한 바인드 주소에 열립니다.
- TCP 구간은 토큰과 CRC를 사용하지만 TLS가 아닙니다. 신뢰할 수 있는 LAN/VPN에서 사용하십시오.
- FTP는 암호화되지 않으므로 사용자 이름, 비밀번호와 사진이 네트워크에서 평문으로 전달됩니다. 신뢰할 수 있는 사설 LAN에서만 사용하십시오.
