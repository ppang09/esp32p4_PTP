# ESP32-P4 Canon PTP 테더링

[Waveshare ESP32-P4-WIFI6](https://docs.waveshare.com/ESP32-P4-WIFI6)를 USB 호스트로 사용해 Canon EOS의 JPEG 또는 RAW 파일을 PC로 전송하는 ESP-IDF 프로젝트입니다. 대상 보드는 ESP32-P4NRW32, 32MB NOR Flash, 32MB PSRAM, 온보드 ESP32-C6 구성입니다.

## 현재 데이터 경로

```text
Canon EOS
  -> USB PTP GetObject
  -> 32MB PSRAM에서 객체 크기/CRC/JPEG 경계 검증
  -> 인증 TCP 전송
  -> PC에서 크기/CRC 검증 후 ACK
  -> PSRAM 해제
```

- microSD 마운트, FAT 파일 기록, `.part`/rename, 전송 저널, 부팅 복구 스캔, SD 파일 탐색/삭제 UI를 제거했습니다.
- 촬영 파일은 보드의 NOR Flash에도 기록하지 않습니다. NOR Flash는 펌웨어와 NVS용이며, 반복 촬영에 따른 플래시 마모를 피합니다.
- PC가 꺼져 있으면 완성 이미지는 PSRAM에 유지한 채 TCP 전송을 재시도합니다.
- 기본 이미지 캐시 한도는 28MiB입니다. ESP-Hosted, USB, TCP와 태스크용 여유를 4MiB 남깁니다.
- 단일 파일이 캐시 한도를 넘거나 연속된 PSRAM 블록을 확보하지 못하면 해당 객체를 카메라에 남겨 다음 스캔에서 재시도합니다.
- PSRAM은 휘발성이므로 재부팅하거나 전원이 끊기면 대기 중인 전송 상태는 복구되지 않습니다. 원본은 카메라에 남아 있습니다.

## 보드 설정

| 항목 | 설정 |
| --- | --- |
| 대상 | ESP32-P4 칩 rev v1.3 (`<3.0` 프로파일, 최소 v1.0) |
| NOR Flash | 32MB, QIO |
| PSRAM | 32MB, 200MHz |
| L2 cache | 256KiB, 128-byte line |
| Wi-Fi 보조 칩 | 온보드 ESP32-C6, ESP-Hosted SDIO 4-bit |
| C6 SDIO | D0~D3 GPIO 14~17, CLK 18, CMD 19, Reset 54 |
| 화면 | 기본 비활성화 |

보드 회로와 부품은 [공식 회로도 PDF](https://files.waveshare.com/wiki/ESP32-P4-WIFI6/ESP32-P4-WIFI6-datasheet.pdf)를 기준으로 했습니다. 온보드 C6의 SDIO는 무선 통신용이며 제거한 microSD 기록 기능과는 별개입니다.

현재 프로파일은 실제 보드에서 `esptool`로 확인된 칩 rev v1.3용입니다. ESP-IDF에서 rev v0.x/v1.x와 rev v3.x 지원은 상호 배타적이므로, 추후 rev v3.x 칩이 장착된 보드를 사용한다면 `CONFIG_ESP32P4_SELECTS_REV_LESS_V3`를 끄고 최소 리비전을 다시 선택한 뒤 전체 재빌드해야 합니다.

주요 기본값은 [`sdkconfig.defaults`](sdkconfig.defaults)에 있습니다.

## 빌드와 설정

ESP-IDF 6.0.2에서 빌드를 확인했습니다. Waveshare는 ESP-IDF 5.4 이상을 요구합니다.

```powershell
idf.py set-target esp32p4
idf.py menuconfig
idf.py build
idf.py -p COM_PORT flash monitor
```

`menuconfig -> Canon PTP tethering`에서 다음 값을 실제 환경에 맞게 설정합니다.

- Wi-Fi SSID와 비밀번호
- PC 수신기 IPv4 주소와 TCP 포트
- 기본값이 아닌 충분히 긴 인증 토큰
- `Completed image PSRAM cache limit (MiB)` — 기본 28MiB

인증 정보가 들어간 `sdkconfig`와 수신기 설정 파일은 외부에 배포하지 마십시오.

## 화면과 택트 스위치

화면과 버튼은 연결되지 않은 상태를 기본값으로 하므로 `CONFIG_LS013B7DH03_ENABLE`은 꺼져 있습니다. 이 상태에서는 관련 GPIO를 초기화하지 않고 헤드리스 테더링만 실행합니다.

연결한 뒤 `menuconfig -> Component config -> Sharp LS013B7DH03 Memory LCD`에서 다음 순서로 설정합니다.

1. `Enable LS013B7DH03 display`를 켭니다.
2. SPI host, SCLK, MOSI, CS를 실제 배선에 맞게 지정합니다.
3. `Enable status and image-format UI`를 켜고 Down, Select, Up 버튼 GPIO를 지정합니다.
4. 풀업을 사용하는 GND 연결 택트 스위치라면 `Buttons are active-low with internal pull-ups`를 유지합니다.

설정 심볼은 다음과 같습니다.

- 화면: `CONFIG_LS013B7DH03_SPI_HOST`, `..._GPIO_SCLK`, `..._GPIO_MOSI`, `..._GPIO_CS`
- 버튼: `CONFIG_LS013B7DH03_BUTTON_DOWN_GPIO`, `..._SELECT_GPIO`, `..._UP_GPIO`
- 버튼 극성: `CONFIG_LS013B7DH03_BUTTON_ACTIVE_LOW`

현재 Kconfig 예시 기본값은 화면 GPIO 20/21/22, 버튼 GPIO 27/33/36입니다. 실제 연결 전에는 사용되지 않습니다. 온보드 C6가 점유하는 GPIO 14~19와 54는 화면/버튼에 할당하지 마십시오.

화면을 켜면 상태 화면에서 현재 파일, 네트워크 상태, PSRAM 사용량/한도와 큐 상태를 확인하고 JPEG/RAW 전송 형식을 선택할 수 있습니다. SD 파일 브라우저와 삭제 메뉴는 없습니다.

## PC 수신기

권장 수신기는 [`pc_receiver_go`](pc_receiver_go/README_KO.md)입니다.

```powershell
cd pc_receiver_go
go run .
```

명령줄로 실행하려면 펌웨어와 같은 토큰을 지정합니다.

```powershell
go run . --bind 0.0.0.0 --port 5001 --output C:\Photos\Canon --token "<동일한-토큰>"
```

수신기는 `.part`에 먼저 기록하고 크기와 CRC32를 확인한 뒤 최종 파일명으로 변경합니다. `device_id + transfer_id` 이력으로 중복 수신도 방지합니다. 기존 Python 수신기는 [`pc_receiver/receiver.py`](pc_receiver/receiver.py)에 유지되어 있습니다.

## 원격 촬영

`udp_remote` 컴포넌트는 HMAC-SHA256 인증 UDP 명령으로 촬영과 조리개 변경을 지원합니다. 이 기능은 이미지 저장 경로와 독립적입니다. `menuconfig -> Component config -> UDP camera remote`에서 포트, 인증 키, 허용 송신자를 설정하십시오.

## 구현 구조

| 파일 | 역할 |
| --- | --- |
| [`main/main.c`](main/main.c) | USB Host, Canon PTP, PSRAM 수신과 검증 |
| [`main/transfer_queue.c`](main/transfer_queue.c) | PSRAM 소유권과 전송 작업 큐 |
| [`main/image_sender.c`](main/image_sender.c) | 인증 TCP 전송, ACK와 재시도 |
| [`main/wifi_station.c`](main/wifi_station.c) | ESP32-C6 기반 Wi-Fi 연결 |
| [`main/display_ui.c`](main/display_ui.c) | 선택적 상태/포맷 UI와 헤드리스 스텁 |
| [`components/ls013b7dh03`](components/ls013b7dh03) | 선택적 Sharp Memory LCD 드라이버와 GPIO Kconfig |

카메라에서 이미지를 읽는 생산자가 PSRAM 버퍼를 할당하고, 큐 등록이 성공하면 소유권을 sender에 넘깁니다. sender는 PC의 성공 ACK 또는 포맷 변경으로 작업을 폐기할 때에만 버퍼를 해제합니다. 큐 등록 전 오류는 생산자가 직접 해제합니다.
