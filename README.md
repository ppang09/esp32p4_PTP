# ESP32-P4 Canon PTP 테더링

[Waveshare ESP32-P4-WIFI6](https://docs.waveshare.com/ESP32-P4-WIFI6)를 USB 호스트로 사용해 Canon EOS 5D Mark IV에서 새로 촬영한 JPEG 또는 RAW 파일을 받아 Windows PC로 전송하는 ESP-IDF 프로젝트입니다. PC 수신기는 이 ESP32-P4 TCP 경로와 카메라 내장 FTP 기능을 이용한 직접 수신 경로 중 하나를 선택할 수 있습니다.

TCP 모드에서 보드는 이미지를 microSD나 NOR Flash에 저장하지 않습니다. 카메라에서 읽은 파일을 32MB PSRAM에 임시 보관하고, PC가 크기와 CRC32 검증을 마친 뒤 성공 ACK를 보냈을 때만 PSRAM을 해제합니다. P4 펌웨어는 Canon 카메라의 원본 파일을 삭제하지 않습니다. FTP 모드에서는 이 P4 경로를 우회해 카메라가 PC 수신기에 직접 업로드합니다.

## 구현 현황

| 영역 | 현재 구현 |
| --- | --- |
| 대상 보드 | ESP32-P4NRW32, 32MB NOR Flash, 32MB PSRAM, 온보드 ESP32-C6 Wi-Fi |
| 카메라 | Canon EOS 5D Mark IV (`VID:PID 04A9:3281`)를 정확히 일치시켜 연결 |
| USB/PTP | USB Host 열거, Still Image 인터페이스 탐색, `GetDeviceInfo`, `OpenSession`, Canon EOS remote/event mode |
| 촬영 감지 | Canon `GetEvent` 기반 새 객체 감지와 `GetObjectHandles` 폴백 스캔 |
| 이미지 | JPEG(`JPG/JPEG`) 또는 RAW(`CR2/CR3/CRW`) 중 한 형식을 선택해 전송 |
| 임시 저장 | PSRAM 전용 캐시, 기본 한도 28MiB, 기본 전송 작업 슬롯 8개 |
| 이미지 소유권 | Rust `no_std` 상태 머신과 generation handle로 수신·검증·큐·ACK/폐기 수명주기 보호 |
| PC 전송 | 토큰 인증 TCP 프로토콜 v1, CRC32, 중복 방지, 재시도, 연결 재사용 |
| 카메라 직접 전송 | Canon 내장 FTP 클라이언트용 인증 FTP 서버, 액티브/패시브 전송과 대상 폴더 지원 |
| Wi-Fi | ESP-Hosted SDIO 기반 STA, 재연결 backoff, 유휴 절전/전송 성능 모드 전환 |
| 원격 제어 | HMAC-SHA256 인증 UDP로 조리개 한 단계 변경과 AF 촬영 |
| 화면 | Sharp LS013B7DH03 128×128 Memory LCD 상태 UI와 3버튼 조작, 기본 비활성화 |
| PC 앱 | Go 기반 Windows 로컬 UI/CLI/웹 UI, JPEG 미리보기, RAW 저장, S3 리모컨 설정 |
| 보조 리모컨 | ESP32-S3 Super Mini 물리 버튼 리모컨과 BLE HID 호환 모드 |
| 최초 설정 | CH343P programming UART 자동 탐색, P4 Wi-Fi 스캔, Receiver 자동 구성/인증 검사 |
| 런타임 설정 | Wi-Fi·Receiver endpoint·tether token·device ID를 P4 `tether_cfg` NVS에 보존 |

## 전체 구성

```text
TCP 모드
  Canon EOS 5D Mark IV ── USB PTP ──> ESP32-P4
                                           ├─ Canon GetEvent + 폴백 객체 스캔
                                           ├─ GetObject → PSRAM
                                           ├─ Rust 이미지 소유권 상태 머신
                                           └─ ESP32-C6 Wi-Fi ── 인증 TCP ──┐
                                                                            │
FTP 모드                                                                    ▼
  Canon EOS 5D Mark IV ── 카메라 내장 Wi-Fi/FTP ─────────────────> CanonTetherReceiver
                                                                            ├─ .part 기록
                                                                            ├─ 안전한 최종 이름 확정
                                                                            └─ 파일 저장 + JPEG 미리보기

ESP32-S3 리모컨 ── HMAC UDP ──> ESP32-P4 ── Canon EOS PTP 조리개/셔터 제어
          ▲
          └──── PC Receiver가 P4 주소를 인증 UDP로 설정
```

### 새 촬영 파일 처리

1. USB 장치를 열고 Canon EOS 5D Mark IV인지 확인합니다.
2. PTP 세션을 열고 Canon remote mode와 event mode를 활성화합니다.
3. 연결 직후 이벤트 큐와 객체 목록은 기준점만 만들고, 카메라에 이미 있던 사진은 전송하지 않습니다.
4. 이후 `ObjectAdded` 이벤트가 오면 `GetObjectInfo`로 이름·형식·크기를 확인합니다.
5. 선택된 형식의 객체만 `GetObject`로 읽어 PSRAM에 적재합니다.
6. 수신 크기와 CRC32를 계산하고, JPEG이면 SOI `FFD8`/EOI `FFD9` 경계도 확인합니다.
7. 검증된 버퍼의 소유권을 전송 큐에 넘깁니다.
8. PC 수신기가 성공 ACK 또는 이미 받은 파일이라는 `SKIP`을 반환하면 버퍼를 해제합니다.

Canon 이벤트가 정상일 때는 기본 15초마다 객체 목록을 보조 확인합니다. 이벤트 전송·파싱이 실패하거나 한 응답에 객체 이벤트가 너무 많으면 즉시 폴백 모드로 전환하고 기본 1.5초 간격으로 스캔합니다. 촬영 직후 3초 동안은 이벤트 폴링도 기본 750ms에서 100ms로 빨라집니다.

### PSRAM 소유권과 장애 처리

PSRAM 이미지의 합법적인 수명주기는 Rust `no_std` 컴포넌트가 관리하고, 기존 C 코드는 USB/PTP·FreeRTOS 큐·송신기와의 연동 및 실제 PSRAM 할당 회계를 담당합니다. C에는 원시 포인터 대신 generation이 포함된 64-bit handle을 전달하므로 해제 후 남은 오래된 handle, 잘못된 상태의 접근과 중복 해제를 거부합니다.

```text
Receiving(쓰기 가능) → Validated(읽기 전용) → TransferJob(재시도 동안 소유)
                                                   ├─ ACK/SKIP → Acked → 해제
                                                   └─ 명시적 취소 → Discarded → 해제
```

- Rust 쪽에는 최대 64개의 ownership slot이 있고 원자적 상태 전이로 handle을 검사합니다. 전송 작업 풀의 기본 슬롯 8개와는 별도입니다.
- 큐 제출이 실패하면 `TransferJob`을 `Validated`로 되돌려 생산자가 다시 처리할 수 있습니다.
- 정상 경로에서는 PC의 `ACK_OK` 또는 `SKIP` 이후에만 해제합니다. 형식 변경, USB 오류나 명시적 취소는 `Discarded` 경로로만 해제합니다.
- 최종 상태 전이가 성공한 경우에만 Rust가 C의 `transfer_cache_release_owned()` 경계를 호출합니다. 소유권 오류가 나면 재사용하지 않고 격리해 손상 전파를 막습니다.

- 이미지 캐시 기본 한도는 28MiB입니다. 나머지 약 4MiB는 ESP-Hosted, USB, TCP, 태스크 데이터용 여유입니다.
- 단일 파일이 캐시 한도를 넘거나 필요한 연속 PSRAM 블록을 확보하지 못하면 다운로드하지 않고 카메라에 남겨 다음 스캔에서 다시 시도합니다.
- PC가 꺼져 있거나 네트워크가 끊기면 완성된 버퍼를 PSRAM에 유지하며 2초에서 최대 60초까지 단계적으로 재시도합니다.
- 고정 크기 작업 풀과 포인터 큐를 사용하며, 이중 해제·외부 포인터 해제를 방지하는 캐시 레지스트리가 있습니다.
- PSRAM은 휘발성입니다. P4의 전원 차단이나 재부팅 시 대기 중인 전송 상태는 사라지지만 원본은 카메라에 남습니다.
- 촬영 이미지는 NOR Flash나 microSD에 기록하지 않습니다. NOR Flash는 펌웨어와 NVS 용도로만 사용합니다.

### TCP 전송

펌웨어와 PC 수신기는 다음 순서의 프로토콜 v1을 사용합니다.

```text
HELLO(device_id, token) → HELLO_OK
FILE_BEGIN(transfer_id, size, crc32, filename) → READY 또는 SKIP
FILE_DATA × N → FILE_END → ACK_OK 또는 ACK_RETRY
```

- 기본 데이터 프레임은 32KiB이며 PSRAM에서 직접 보냅니다.
- 한 번 인증한 TCP 연결은 여러 파일에 재사용하고, 설정된 유휴 시간이 지나면 닫습니다.
- `transfer_id`는 파일명·크기·CRC32로 만들기 때문에 재연결 후에도 PC가 중복을 판별할 수 있습니다.
- 전송 중에는 Wi-Fi power save를 끄고, 유휴 상태에서는 `WIFI_PS_MAX_MODEM`으로 전환합니다.
- Wi-Fi 재연결은 1, 2, 4, 8, 16, 최대 30초 backoff를 사용합니다.
- 카메라가 분리되고 전송 큐도 비어 있으면 설정된 유휴 시간 뒤 Wi-Fi를 자동 정지할 수 있습니다.

### FTP 직접 수신

- PC 앱의 Settings에서 `FTP (Canon 5D Mark IV)`를 선택하면 TCP 수신기 대신 인증 FTP 서버를 시작합니다.
- Canon이 사용하는 `USER`/`PASS`, `PORT`/`PASV`, `STOR`, 폴더 생성·이동·목록 조회와 파일 메타데이터 명령을 지원합니다. anonymous와 FTPS는 지원하지 않습니다.
- 업로드 데이터는 같은 저장 폴더의 임시 파일에 먼저 쓰고 정상 종료된 경우에만 최종 파일명으로 원자적으로 바꿉니다.
- FTP에는 P4의 `transfer_id`와 CRC32 교환이 없으므로 TCP 수신 이력 기반 중복 판정을 적용하지 않습니다. 같은 이름이 이미 있으면 고유 접미사를 붙여 기존 파일을 보존합니다.
- FTP 제어 연결의 상대 IP와 다른 `PORT` 주소 및 저장 폴더 밖으로 나가는 경로는 거부합니다.
- FTP는 사진 전송 전용입니다. AF·셔터·라이브뷰 제어는 별도의 PTP/EOS Utility 계열 연결이 필요합니다.

## 빠른 시작

### 1. 펌웨어 빌드와 최초 USB Setup

ESP-IDF 6.0.2에서 빌드한 프로젝트입니다. Waveshare 문서상 요구 버전은 ESP-IDF 5.4 이상이지만 현재 의존성과 설정은 6.0.2 기준입니다.

이미지 소유권 컴포넌트 때문에 Rust/Cargo와 `riscv32imafc-unknown-none-elf` target도 필요합니다. CMake가 `idf.py build` 중 [`components/image_ownership_rust`](components/image_ownership_rust)를 release 모드로 자동 빌드하고 C FFI archive를 펌웨어에 링크합니다.

```powershell
rustup target add riscv32imafc-unknown-none-elf
idf.py set-target esp32p4
idf.py menuconfig
idf.py build
idf.py -p COM_PORT flash monitor
```

정상 사용 경로에서는 `menuconfig`에 Wi-Fi SSID/비밀번호, PC IP 또는 tether token을 입력하지 않습니다. 펌웨어를 한 번 플래시한 뒤 P4 programming/debug USB-C(CH343P)를 PC에 연결하고 Receiver를 실행합니다. Setup Wizard는 UART0의 기존 console 핀을 재설정하지 않은 채 framed provisioning protocol로 P4를 식별합니다.

Wizard에서 사용자가 선택하는 값은 Wi-Fi와 비밀번호, 사진 저장 폴더입니다. 나머지는 자동 처리합니다.

1. P4/C6가 주변 2.4GHz AP를 스캔하고 RSSI 순으로 반환합니다.
2. P4가 AP 연결과 DHCP를 완료해 자신의 IPv4를 반환합니다.
3. Windows가 그 P4로 라우팅되는 NIC의 로컬 IPv4를 선택합니다.
4. Receiver가 256-bit tether token과 기본 TCP 5001 endpoint를 구성합니다.
5. P4가 Receiver에 실제 TCP `HELLO` 인증 probe를 수행합니다.
6. 필수 검사가 성공한 뒤에만 양쪽의 `provisioning_complete`를 기록합니다.

P4는 Wi-Fi, Receiver IPv4/port, token, device ID를 `tether_cfg` NVS namespace에 저장합니다. 전원을 껐다 켜도 복구되며 provisioning reset은 이 namespace만 초기화합니다. 개발·마이그레이션용 compile-time 설정이 필요하면 `TETHER_USE_KCONFIG_FALLBACK`을 명시적으로 켤 수 있지만 기본값은 꺼짐입니다. UDP Remote/S3 shared HMAC key는 기존 장치와 일치해야 하므로 자동 회전하지 않습니다.

### 2. PC 수신기 실행

권장 구현은 [`pc_receiver_go`](pc_receiver_go/README_KO.md)입니다.

```powershell
cd pc_receiver_go
go run .
```

인자 없이 실행하면 Windows 로컬 UI가 열립니다. Settings에서 기존 ESP32-P4 TCP 수신과 Canon EOS 5D Mark IV 직접 FTP 수신 중 하나를 선택할 수 있습니다. fresh TCP 설정이면 Setup Wizard가 먼저 열리고, 완료된 설정 또는 유효한 legacy/FTP 설정이면 선택한 Receiver가 자동 시작됩니다.

FTP 모드의 기본 제어 포트는 `2121`, 패시브 데이터 포트는 `50020`입니다. 카메라의 FTP 서버 주소에는 PC Wi-Fi 동글의 **실제 IPv4 주소**를 입력하고 두 TCP 포트를 Windows 방화벽에서 허용합니다. Receiver의 bind `0.0.0.0`은 모든 로컬 인터페이스에서 수신한다는 뜻이며, TCP Setup의 `Manual PC IPv4` 값은 FTP 접속 주소를 바꾸지 않습니다. 사용자 이름·비밀번호와 상세 카메라 설정은 [수신기 README](pc_receiver_go/README_KO.md#canon-5d-mark-iv-ftp-설정)에 있습니다.

명령줄만 사용할 수도 있습니다.

```powershell
go run . `
  --bind 0.0.0.0 `
  --port 5001 `
  --output C:\Photos\Canon `
  --token "<펌웨어와-같은-토큰>"
```

### 3. 카메라 연결과 촬영

TCP 모드는 다음 순서로 사용합니다.

1. 최초 Setup을 완료하거나 기존 설정으로 PC 수신 서버가 `Listening`인지 확인합니다.
2. P4에 Canon EOS 5D Mark IV를 USB로 연결합니다.
3. 모니터에서 `Canon EOS passive tether armed`를 확인합니다.
4. 카메라의 물리 셔터 또는 UDP 리모컨으로 새 사진을 촬영합니다.
5. PC의 최종 파일 생성과 P4의 `transferred` 로그를 확인합니다.

연결 전에 카메라에 있던 파일은 의도적으로 가져오지 않습니다.

FTP 모드에서는 P4 USB/PTP 경로를 거치지 않습니다. 카메라의 통신 설정에서 Receiver와 동일한 서버 주소·포트·계정을 설정하고 촬영 이미지의 자동 전송을 활성화합니다. FTP는 파일 전송 프로토콜이므로 이 연결만으로 PC가 카메라에 AF나 촬영 명령을 내릴 수는 없습니다. 원격 촬영은 ESP32-P4/PTP, Canon EOS Utility/EDSDK 같은 별도 제어 경로가 필요합니다.

## 보드 설정

| 항목 | 설정 |
| --- | --- |
| 대상 | ESP32-P4 칩 rev v1.3용 `<3.0` 프로파일, 최소 rev v1.0 |
| NOR Flash | 32MB, QIO 기본값 |
| PSRAM | 32MB, 200MHz |
| L2 cache | 256KiB, 128-byte line |
| Wi-Fi 보조 칩 | 온보드 ESP32-C6, ESP-Hosted SDIO 4-bit |
| C6 SDIO | D0~D3 GPIO 14~17, CLK 18, CMD 19, Reset 54 |
| 화면 | 기본 비활성화 |

보드 배선은 [Waveshare 공식 회로도 PDF](https://files.waveshare.com/wiki/ESP32-P4-WIFI6/ESP32-P4-WIFI6-datasheet.pdf)를 기준으로 했습니다. 온보드 C6의 SDIO는 Wi-Fi 통신용이며 제거된 microSD 이미지 저장 기능과는 별개입니다.

현재 칩 프로파일은 실제 보드에서 확인한 rev v1.3용입니다. ESP-IDF에서 rev v0.x/v1.x와 rev v3.x 지원은 상호 배타적이므로 rev v3.x 보드를 사용한다면 `CONFIG_ESP32P4_SELECTS_REV_LESS_V3`를 끄고 최소 리비전을 다시 선택한 뒤 전체 재빌드해야 합니다.

## 선택 기능

### UDP 카메라 리모컨

[`components/udp_remote`](components/udp_remote)는 HMAC-SHA256 인증 명령을 받아 PTP 소유 태스크에서 순서대로 실행합니다.

| 명령 | 동작 |
| --- | --- |
| `APERTURE_UP` | 카메라가 제공한 조리개 목록에서 한 단계 이동 |
| `APERTURE_DOWN` | 반대 방향으로 한 단계 이동 |
| `SHOOT` | 반셔터 AF → 완전 누름 → 완전/반셔터 해제 |

`menuconfig -> Component config -> UDP camera remote`에서 기능을 켜고 UDP 포트, 16자 이상의 HMAC 키, 허용 sender ID를 설정합니다. 송신기와 P4의 포트·키·sender ID가 모두 일치해야 합니다.

구현된 보호 장치는 다음과 같습니다.

- HMAC-SHA256 결과 앞 16바이트를 상수 시간 비교
- `(sender_id, sequence)` 최근 이력으로 UDP 재전송 중복 제거
- 허용 sender ID 필터와 고정 길이 명령 큐
- 촬영/조리개 명령별 TTL과 최소 실행 간격
- 카메라 세션이 없거나 TTL이 지난 명령은 폐기
- 인증 실패 ACK는 설정에 따라 숨길 수 있음

UDP의 `ACCEPTED`/`DUPLICATE` ACK는 P4 명령 큐 접수 성공을 뜻하며, Canon 카메라 동작 완료를 보장하지 않습니다. 상세 패킷 형식과 ESP32-S3 리모컨 설정은 [`tools/mini_s3_lrc_idf/README.md`](tools/mini_s3_lrc_idf/README.md)를 참고하십시오. PC에서 직접 시험하려면 [`tools/udp_remote_sender.py`](tools/udp_remote_sender.py)도 사용할 수 있습니다.

### ESP32-S3 Super Mini 리모컨

[`tools/mini_s3_lrc_idf`](tools/mini_s3_lrc_idf/README.md)는 별도의 ESP-IDF 6.0.2 프로젝트입니다.

- UP/DOWN/SHOOT 물리 버튼과 HMAC UDP ACK 재시도
- UDP와 BLE HID(F10/F11/F12) 모드 전환, 선택값 NVS 저장
- PC Receiver가 P4 주소·포트를 S3에 인증 provisioning
- shared HMAC으로 인증한 `S3DQ/S3DR` broadcast discovery 후 기존 `S3CF/S3CA` v1 설정
- SSD1306 OLED, WS2812 상태 LED, ADC 배터리 측정
- Wi-Fi 재연결, modem power save, tickless idle/light sleep
- P4 없이 시험할 수 있는 Python mock 서버와 프로토콜 테스트

### Sharp Memory LCD UI

화면 미연결 상태가 기본이므로 `CONFIG_LS013B7DH03_ENABLE`은 꺼져 있고 관련 GPIO도 초기화하지 않습니다. 연결 후 `menuconfig -> Component config -> Sharp LS013B7DH03 Memory LCD`에서 다음을 설정합니다.

1. `Enable LS013B7DH03 display`
2. SPI host와 SCLK/MOSI/CS GPIO
3. `Enable status and image-format UI`
4. Down/Select/Up 버튼 GPIO와 버튼 극성

현재 Kconfig 예시 GPIO는 화면 20/21/22, 버튼 27/33/36입니다. 실제 배선 전에는 사용되지 않습니다. 온보드 C6가 점유하는 GPIO 14~19와 54는 할당하지 마십시오.

UI에서는 다음을 확인하거나 변경할 수 있습니다.

- 최근 파일과 네트워크 상태
- 전송 큐와 송신 동작 여부
- 이미지 캐시 사용량, 전체 PSRAM 사용량, 가장 큰 연속 여유 블록
- JPEG/RAW 전송 형식 선택

SD 파일 브라우저나 삭제 메뉴는 없습니다. 포맷 선택은 카메라의 촬영 설정을 바꾸지 않고 어떤 객체를 P4가 내려받을지만 결정합니다.

## PC 수신기

### Go 수신기(권장)

[`pc_receiver_go`](pc_receiver_go/README_KO.md)는 다음 기능을 제공합니다.

- Windows 네이티브 UI, CLI, 선택적 loopback 웹 UI
- Settings에서 ESP32-P4 TCP / Canon 5D Mark IV FTP 수신 선택
- 사용자/비밀번호 인증 FTP, 액티브(`PORT`)·패시브(`PASV`) 전송과 Canon 대상 폴더 탐색/생성
- 최초 실행 Walk Setup Wizard와 P4 COM/HELLO 자동 탐색
- TCP 파일은 `.part`에 기록한 뒤 크기/CRC32를 검증하고 `device_id + transfer_id` 기반 `receiver_history.jsonl`로 중복 수신 방지
- FTP 파일은 임시 파일에 기록한 뒤 데이터 전송이 정상 종료될 때 원자적으로 확정하고, 동일 이름이면 고유 접미사를 붙여 기존 파일 보존
- 최신 JPEG 미리보기와 RAW 원본 저장
- 256KiB 재사용 버퍼, 1MiB TCP 수신 버퍼, 활동 기준 무활동 timeout, keepalive
- P4 UDP 원격 명령과 ESP32-S3 대상 provisioning UI
- 미리보기 중심 메인 화면, P4/Wi-Fi/Receiver/S3 상태, 최근 로그와 별도 Settings

Windows 실행 파일 빌드와 테스트 방법은 수신기 README에 있습니다.

## 코드 구조

| 경로 | 역할 |
| --- | --- |
| [`main/main.c`](main/main.c) | 선택 기능 초기화와 USB/Wi-Fi/전송 태스크 기동 |
| [`main/canon_ptp_host.c`](main/canon_ptp_host.c) | USB Host 상태 머신, 장치 식별, 인터페이스 수명주기 |
| [`main/ptp_transport.c`](main/ptp_transport.c) | PTP 컨테이너와 동기 전송, 재사용 슬롯, 이중 버퍼 스트림 |
| [`main/canon_eos.c`](main/canon_eos.c) | Canon 이벤트 파싱, passive tether, 조리개와 셔터 명령 |
| [`main/ptp_object.c`](main/ptp_object.c) | 객체 감지·정보 파싱·PSRAM 다운로드·검증·폴백 스캔 |
| [`components/image_ownership_rust`](components/image_ownership_rust) | Rust `no_std` typestate, generation handle과 C FFI 소유권 경계 |
| [`main/transfer_queue.c`](main/transfer_queue.c) | PSRAM 할당 회계, Rust ownership 연동, 작업 풀과 전송 큐 |
| [`main/image_sender.c`](main/image_sender.c) | 인증 TCP 세션, 파일 프레임, ACK 처리와 재시도 |
| [`main/wifi_station.c`](main/wifi_station.c) | ESP32-C6 Wi-Fi 연결, backoff, 절전과 자동 정지 |
| [`main/tether_config.c`](main/tether_config.c) | thread-safe runtime 설정 snapshot과 `tether_cfg` NVS 영속화 |
| [`main/tether_provision.c`](main/tether_provision.c) | console UART 공존 framing, Wi-Fi/endpoint 설정과 TCP 인증 probe |
| [`main/display_ui.c`](main/display_ui.c) | 선택적 상태/포맷 UI와 헤드리스 스텁 |
| [`components/ls013b7dh03`](components/ls013b7dh03) | 128×128 Sharp Memory LCD 드라이버 |
| [`components/udp_remote`](components/udp_remote) | 인증 UDP 명령 수신, ACK, 중복 제거와 큐 |
| [`pc_receiver_go`](pc_receiver_go/README_KO.md) | 권장 Windows PC 수신기 |
| [`pc_receiver_go/ftp_server.go`](pc_receiver_go/ftp_server.go) | Canon용 인증 FTP 제어/데이터 세션과 안전한 파일 저장 |
| [`tools/mini_s3_lrc_idf`](tools/mini_s3_lrc_idf/README.md) | ESP32-S3 물리 리모컨 펌웨어 |

## 검증 명령

```powershell
# P4 펌웨어
idf.py build

# Rust ownership 컴포넌트만 확인
cargo build --manifest-path components\image_ownership_rust\Cargo.toml `
  --target riscv32imafc-unknown-none-elf --release --locked

# Go PC 수신기
cd pc_receiver_go
go vet ./...
go test -count=1 ./...

# P4 UDP 송신 도구
cd ..
python -m unittest discover -s tools -p "test_*.py" -v

# S3 리모컨 프로토콜
cd tools\mini_s3_lrc_idf
python -m unittest discover -s tools -p "test_*.py" -v
```

실제 하드웨어에서는 USB 재연결, PC 수신기 중단/복구, PSRAM 한도 초과, 첫 UDP ACK 유실, 카메라 세션이 없는 상태의 오래된 SHOOT 폐기를 함께 확인하는 것이 좋습니다.

## 현재 제약과 보안

- 펌웨어는 Canon EOS 5D Mark IV의 USB VID/PID만 허용합니다. 다른 Canon 모델은 PTP 명령이 비슷해도 현재 지원 대상으로 볼 수 없습니다.
- 연결 또는 재연결 시 이미 존재하던 카메라 파일은 기준점으로만 사용하며 자동 다운로드하지 않습니다.
- Canon `RequestObjectTransfer` 직접 전송 변형은 메타데이터만 기록하고 partial-object 다운로드는 구현하지 않았습니다.
- 한 번에 JPEG와 RAW를 모두 보내지 않고 UI에서 선택한 한 형식만 처리합니다. 기본 헤드리스 선택은 JPEG입니다.
- 포맷 선택은 소급 적용되지 않습니다. 이전 선택에서 건너뛴 카메라 객체는 나중에 자동 전송되지 않고, 선택을 바꿀 때 큐에 남은 반대 형식의 PSRAM 작업은 해제됩니다. 카메라 원본은 그대로 유지됩니다.
- microSD 저장, 전송 저널, 부팅 후 대기 파일 복구, 카메라 파일 삭제는 구현하지 않습니다.
- TCP는 토큰과 CRC를 사용하지만 TLS 암호화는 아닙니다. 신뢰할 수 있는 LAN 또는 VPN에서 사용하십시오.
- FTP는 암호화되지 않으며 신뢰할 수 있는 사설 LAN에서만 사용해야 합니다.
- FTP 모드는 카메라에서 PC로 파일을 업로드할 뿐 AF, 셔터나 라이브뷰를 제어하지 않습니다.
- PC 설정 파일에는 TCP 토큰, FTP 비밀번호와 UDP HMAC 키가 평문으로 저장될 수 있습니다.
- Native/Web 상태 snapshot과 `/api/state`는 token/FTP 비밀번호/HMAC key를 반환하지 않으며 웹 부분 설정 저장은 숨겨진 key를 보존합니다.
- 실제 인증 정보가 든 `sdkconfig`, PC 설정 파일, 수신 이력과 촬영 파일을 공개 저장소에 올리지 마십시오.
