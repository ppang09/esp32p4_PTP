# ESP32-P4 Canon PTP 테더링

[Waveshare ESP32-P4-WIFI6](https://docs.waveshare.com/ESP32-P4-WIFI6)를 USB 호스트로 사용해 Canon EOS 5D Mark IV에서 새로 촬영한 JPEG 또는 RAW 파일을 받아 Windows PC로 전송하는 ESP-IDF 프로젝트입니다.

보드는 이미지를 microSD나 NOR Flash에 저장하지 않습니다. 카메라에서 읽은 파일을 32MB PSRAM에 임시 보관하고, PC가 크기와 CRC32 검증을 마친 뒤 성공 ACK를 보냈을 때만 PSRAM을 해제합니다. Canon 카메라의 원본 파일은 삭제하지 않습니다.

## 구현 현황

| 영역 | 현재 구현 |
| --- | --- |
| 대상 보드 | ESP32-P4NRW32, 32MB NOR Flash, 32MB PSRAM, 온보드 ESP32-C6 Wi-Fi |
| 카메라 | Canon EOS 5D Mark IV (`VID:PID 04A9:3281`)를 정확히 일치시켜 연결 |
| USB/PTP | USB Host 열거, Still Image 인터페이스 탐색, `GetDeviceInfo`, `OpenSession`, Canon EOS remote/event mode |
| 촬영 감지 | Canon `GetEvent` 기반 새 객체 감지와 `GetObjectHandles` 폴백 스캔 |
| 이미지 | JPEG(`JPG/JPEG`) 또는 RAW(`CR2/CR3/CRW`) 중 한 형식을 선택해 전송 |
| 임시 저장 | PSRAM 전용 캐시, 기본 한도 28MiB, 기본 전송 작업 슬롯 8개 |
| PC 전송 | 토큰 인증 TCP 프로토콜 v1, CRC32, 중복 방지, 재시도, 연결 재사용 |
| Wi-Fi | ESP-Hosted SDIO 기반 STA, 재연결 backoff, 유휴 절전/전송 성능 모드 전환 |
| 원격 제어 | HMAC-SHA256 인증 UDP로 조리개 한 단계 변경과 AF 촬영 |
| 화면 | Sharp LS013B7DH03 128×128 Memory LCD 상태 UI와 3버튼 조작, 기본 비활성화 |
| PC 앱 | Go 기반 Windows 로컬 UI/CLI/웹 UI, JPEG 미리보기, RAW 저장, S3 리모컨 설정 |
| 보조 리모컨 | ESP32-S3 Super Mini 물리 버튼 리모컨과 BLE HID 호환 모드 |

## 전체 구성

```text
                         ┌─ 선택 기능: LS013B7DH03 상태/포맷 UI
                         │
Canon EOS 5D Mark IV     ▼
  └─ USB PTP ──> ESP32-P4
                   ├─ Canon GetEvent + 폴백 객체 스캔
                   ├─ GetObject 이중 버퍼 USB 스트리밍
                   ├─ PSRAM 크기/CRC/JPEG 경계 검증
                   └─ ESP32-C6 Wi-Fi ──> 인증 TCP ──> CanonTetherReceiver
                                                        ├─ .part 기록
                                                        ├─ 크기/CRC 검증
                                                        ├─ 중복 수신 방지
                                                        └─ 최종 파일 + JPEG 미리보기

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

## 빠른 시작

### 1. 펌웨어 설정과 빌드

ESP-IDF 6.0.2에서 빌드한 프로젝트입니다. Waveshare 문서상 요구 버전은 ESP-IDF 5.4 이상이지만 현재 의존성과 설정은 6.0.2 기준입니다.

```powershell
idf.py set-target esp32p4
idf.py menuconfig
idf.py build
idf.py -p COM_PORT flash monitor
```

`menuconfig -> Canon PTP tethering`에서 최소한 다음 값을 설정합니다.

- `Wi-Fi SSID`, `Wi-Fi password`
- `PC receiver IPv4 address`, `PC receiver TCP port`
- `Tether device identifier`
- 기본 문자열이 아닌 충분히 긴 `PC receiver authentication token`
- 필요하면 `Completed image PSRAM cache limit (MiB)`

프로젝트의 주요 하드웨어·네트워크 기본값은 [`sdkconfig.defaults`](sdkconfig.defaults), 전체 선택지는 [`main/Kconfig.projbuild`](main/Kconfig.projbuild)에 있습니다. `sdkconfig`에는 실제 Wi-Fi 비밀번호와 인증 키가 들어갈 수 있으므로 외부에 배포하거나 커밋하지 마십시오.

### 2. PC 수신기 실행

권장 구현은 [`pc_receiver_go`](pc_receiver_go/README_KO.md)입니다.

```powershell
cd pc_receiver_go
go run .
```

인자 없이 실행하면 Windows 로컬 UI가 열립니다. UI에서 펌웨어와 같은 TCP 포트·토큰, 저장 폴더를 설정하고 서버를 시작합니다.

명령줄만 사용할 수도 있습니다.

```powershell
go run . `
  --bind 0.0.0.0 `
  --port 5001 `
  --output C:\Photos\Canon `
  --token "<펌웨어와-같은-토큰>"
```

### 3. 카메라 연결과 촬영

1. PC 수신 서버를 먼저 시작합니다.
2. P4에 Canon EOS 5D Mark IV를 USB로 연결합니다.
3. 모니터에서 `Canon EOS passive tether armed`를 확인합니다.
4. 카메라의 물리 셔터 또는 UDP 리모컨으로 새 사진을 촬영합니다.
5. PC의 최종 파일 생성과 P4의 `transferred` 로그를 확인합니다.

연결 전에 카메라에 있던 파일은 의도적으로 가져오지 않습니다.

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
- `.part` 임시 파일에 스트리밍 기록 후 크기/CRC32 검증과 최종 이름 변경
- `device_id + transfer_id` 기반 append-only `receiver_history.jsonl` 중복 방지
- 동일 이름 충돌 시 transfer ID를 붙여 기존 파일 보존
- 최신 JPEG 미리보기와 RAW 원본 저장
- 256KiB 재사용 버퍼, 1MiB TCP 수신 버퍼, 활동 기준 무활동 timeout, keepalive
- P4 UDP 원격 명령과 ESP32-S3 대상 provisioning UI

Windows 실행 파일 빌드와 테스트 방법은 수신기 README에 있습니다. 기존 Python 구현은 호환·참고용으로 [`pc_receiver/receiver.py`](pc_receiver/receiver.py)에 유지되어 있습니다.

## 코드 구조

| 경로 | 역할 |
| --- | --- |
| [`main/main.c`](main/main.c) | 선택 기능 초기화와 USB/Wi-Fi/전송 태스크 기동 |
| [`main/canon_ptp_host.c`](main/canon_ptp_host.c) | USB Host 상태 머신, 장치 식별, 인터페이스 수명주기 |
| [`main/ptp_transport.c`](main/ptp_transport.c) | PTP 컨테이너와 동기 전송, 재사용 슬롯, 이중 버퍼 스트림 |
| [`main/canon_eos.c`](main/canon_eos.c) | Canon 이벤트 파싱, passive tether, 조리개와 셔터 명령 |
| [`main/ptp_object.c`](main/ptp_object.c) | 객체 감지·정보 파싱·PSRAM 다운로드·검증·폴백 스캔 |
| [`main/transfer_queue.c`](main/transfer_queue.c) | PSRAM 할당 회계, 버퍼 소유권, 작업 풀과 전송 큐 |
| [`main/image_sender.c`](main/image_sender.c) | 인증 TCP 세션, 파일 프레임, ACK 처리와 재시도 |
| [`main/wifi_station.c`](main/wifi_station.c) | ESP32-C6 Wi-Fi 연결, backoff, 절전과 자동 정지 |
| [`main/display_ui.c`](main/display_ui.c) | 선택적 상태/포맷 UI와 헤드리스 스텁 |
| [`components/ls013b7dh03`](components/ls013b7dh03) | 128×128 Sharp Memory LCD 드라이버 |
| [`components/udp_remote`](components/udp_remote) | 인증 UDP 명령 수신, ACK, 중복 제거와 큐 |
| [`pc_receiver_go`](pc_receiver_go/README_KO.md) | 권장 Windows PC 수신기 |
| [`tools/mini_s3_lrc_idf`](tools/mini_s3_lrc_idf/README.md) | ESP32-S3 물리 리모컨 펌웨어 |

## 검증 명령

```powershell
# P4 펌웨어
idf.py build

# Go PC 수신기
cd pc_receiver_go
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
- PC 설정 파일에는 TCP 토큰과 UDP HMAC 키가 평문으로 저장될 수 있습니다.
- 실제 인증 정보가 든 `sdkconfig`, PC 설정 파일, 수신 이력과 촬영 파일을 공개 저장소에 올리지 마십시오.
