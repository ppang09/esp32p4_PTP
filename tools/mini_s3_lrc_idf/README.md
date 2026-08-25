# MiniS3 UDP Camera Remote

ESP-IDF v6.0.2 기반 ESP32-S3 Super Mini 리모컨 펌웨어입니다. 물리 버튼을 Wi-Fi UDP로 ESP32-P4 카메라 수신기에 전송해 Canon PTP 제어를 수행합니다. Arduino 프레임워크는 사용하지 않습니다.

`remote_command_submit()`이 버튼 입력과 전송 계층을 분리합니다. UDP 모드에서는 Wi-Fi만, BLE HID 모드에서는 BLE만 시작하므로 두 무선 스택이 동시에 연결 상태를 유지하지 않습니다.

## 기능

- `UP` / `DOWN` / `SHOOT` 버튼의 UDP 카메라 명령 전송
- HMAC-SHA256 인증과 ACK 검증
- ACK 유실 시 동일 sequence로 최대 3회 재전송
- sender ID와 sequence 기반 중복 촬영 방지
- Wi-Fi STA 자동 재연결 및 단계적 backoff
- BLE HID 호환 모드: F10 / F11 / F12
- MODE/PAIR 버튼 2초 길게 눌러 UDP ↔ BLE HID 전환, 선택값 NVS 저장
- SSD1306 OLED, WS2812 LED, ADC 배터리 측정, OLED 자동 꺼짐
- Windows용 UDP mock P4 서버와 Python 프로토콜 테스트

## 하드웨어와 핀맵

버튼은 GPIO와 GND 사이에 연결하는 active-low 방식이며 내부 pull-up을 사용합니다.

| 기능 | 기본 GPIO |
| --- | ---: |
| UP 버튼 | 7 |
| DOWN 버튼 | 6 |
| SHOOT 버튼 | 5 |
| MODE/PAIR 버튼 | 4 |
| 배터리 ADC | 3 |
| OLED SDA | 8 |
| OLED SCL | 9 |
| WS2812 | 48 |

모든 핀은 `idf.py menuconfig`의 **MiniS3 UDP Camera Remote**에서 변경할 수 있습니다.

## 동작 모드

기본 모드는 UDP입니다. MODE/PAIR 버튼을 2초 누르면 반대 모드를 NVS에 저장하고 재부팅하여 전환합니다.

| 모드 | UP | DOWN | SHOOT | 무선 스택 |
| --- | --- | --- | --- | --- |
| UDP | `APERTURE_UP` | `APERTURE_DOWN` | `SHOOT` | Wi-Fi STA |
| BLE HID | F10 | F11 | F12 | NimBLE |

BLE 모드에서 짧게 누른 MODE/PAIR 버튼은 60초 페어링 창을 엽니다.

## UDP 연결 설정

S3와 P4, CanonTetherReceiver PC를 동일한 2.4 GHz LAN에 연결합니다. P4 주소는
Receiver에서 S3로 전달하므로 DHCP 예약이나 고정 IP가 필요하지 않습니다.

```powershell
idf.py menuconfig
```

다음 항목을 설정합니다.

```text
MiniS3 UDP Camera Remote
  Default mode when NVS has no saved mode: UDP
  2.4 GHz Wi-Fi SSID
  Wi-Fi password
  Fallback ESP32-P4 IPv4 address: 비워도 됨
  ESP32-P4 UDP port: 5002
  S3 provisioning UDP port: 5003
  HMAC shared secret
```

P4 수신기와 S3의 UDP 포트 및 HMAC shared secret은 반드시 같아야 합니다. P4
대상 IP는 선택적인 fallback이며 비어 있어도 S3가 시작됩니다. 대상이 아직 없으면
명령 버튼을 거부하고 Receiver의 인증 설정 패킷을 기다립니다.

P4 홈 화면의 IP를 CanonTetherReceiver **P4 host**에 입력하고 P4 HMAC 키와 S3
sender ID를 맞춘 뒤 **Set S3**를 누릅니다. Receiver는 모든 활성 IPv4 네트워크
어댑터에서 UDP 5003으로 설정을 브로드캐스트하며 S3는 HMAC과 sender ID를 검증한 뒤
P4 IP/포트를 NVS에 저장합니다.
이 값은 menuconfig fallback보다 우선하며 재부팅 뒤에도 유지됩니다. 다른 P4 주소로
바꾸려면 새 주소를 입력하고 **Set S3**를 다시 누르면 됩니다.

Wi-Fi 비밀번호와 HMAC 키는 비밀값입니다. 실제 값을 `sdkconfig.defaults` 또는 Git에 커밋하지 마십시오.

## 명령과 패킷 프로토콜

명령은 UDP unicast 포트 5002로 전송됩니다.

| 명령 | 값 | P4 동작 |
| --- | ---: | --- |
| `APERTURE_UP` | 1 | 조리개 한 단계 증가 |
| `APERTURE_DOWN` | 2 | 조리개 한 단계 감소 |
| `SHOOT` | 3 | 반셔터 AF 완료 후 한 장 촬영 |

### 명령 패킷: 36 bytes

모든 다중 바이트 정수는 network byte order입니다.

| Offset | 크기 | 필드 |
| ---: | ---: | --- |
| 0 | 4 | magic: `P4RC` |
| 4 | 1 | version: `1` |
| 5 | 1 | command |
| 6 | 2 | flags (현재 0) |
| 8 | 4 | sender ID |
| 12 | 4 | sequence |
| 16 | 4 | uptime timestamp ms 하위 32 bit |
| 20 | 16 | HMAC-SHA256 앞 16 bytes |

HMAC 입력은 `auth_tag`를 제외한 앞 20 bytes입니다. ESP-IDF PSA Crypto API로 HMAC-SHA256을 계산합니다. 키와 전체 HMAC 값은 로그에 출력하지 않습니다.

### ACK 패킷: 32 bytes

| Offset | 크기 | 필드 |
| ---: | ---: | --- |
| 0 | 4 | magic: `P4RA` |
| 4 | 1 | version: `1` |
| 5 | 1 | result |
| 6 | 1 | command |
| 7 | 1 | reserved: `0` |
| 8 | 4 | sender ID |
| 12 | 4 | sequence |
| 16 | 16 | HMAC-SHA256 앞 16 bytes |

`ACCEPTED`와 `DUPLICATE`는 성공으로 취급합니다. 이는 P4 명령 큐 등록 성공을 뜻하며, Canon PTP 동작 완료를 뜻하지는 않습니다.

P4는 `SHOOT` 실행 시 Canon `RemoteReleaseOn(Half, AF)`로 반셔터 자동 초점을 먼저
수행합니다. 초점 호출이 끝난 뒤 `RemoteReleaseOn(Full, AF)`로 촬영하고 Full/Half
순서로 셔터를 해제합니다. 렌즈가 MF로 설정된 경우 카메라의 수동 초점 동작을 따릅니다.

## 재전송과 중복 방지

- ACK timeout: 기본 80 ms
- 최대 시도: 기본 3회
- 재시도 간격: 기본 30 ms
- 송신 큐 길이: 기본 8
- SHOOT TTL: 1000 ms
- 조리개 TTL: 2000 ms

재전송은 반드시 같은 sequence로 같은 패킷을 보냅니다. P4는 `(sender_id, sequence)`로 중복을 제거해야 합니다. 따라서 첫 ACK가 유실돼도 SHOOT가 중복 촬영되지 않습니다.

sender ID는 기본적으로 NVS에서 읽고, 없으면 난수로 한 번 생성해 저장합니다. sequence는 부팅마다 난수로 시작해 RAM에서 증가하며 32-bit wraparound를 허용합니다.

Wi-Fi가 끊긴 동안의 명령은 TTL이 지나면 폐기합니다. 연결 복구 후 오래된 SHOOT를 전송하지 않습니다.

## OLED와 LED

UDP 모드에서 Wi-Fi 연결 후 OLED는 큰 현재 F값과 오른쪽 상단의 작은 배터리 퍼센트만 표시합니다. 표시 단계는 `f/5, f/5.6, f/6.3, f/7.1, f/8, f/9, f/10, f/11`이며, 구버전 NVS에 저장된 인덱스는 최초 부팅 때 자동 변환됩니다. F값은 P4 ACK에 실제 조리개 값이 포함되지 않으므로 리모컨이 명령 전송 시 갱신하는 **로컬 추정값**입니다.

Wi-Fi 연결 전에는 `UDP REMOTE`와 `WIFI: CONNECTING`을 표시합니다. OLED는 사용자 입력 또는 상태 변경 후 3초 뒤 꺼집니다.

UDP 모드 LED 동작은 전력 절약을 우선합니다.

- Wi-Fi 미연결: 낮은 밝기 황색 점멸
- Wi-Fi 연결 후: 완전 소등

BLE HID 모드의 기존 페어링·연결 상태 LED 동작은 유지합니다.

## 배터리와 전력

- ADC oneshot + calibration
- 샘플 수 12, 기본 측정 주기 10분
- 분압: R1 100 kΩ / R2 200 kΩ
- 저역 필터 및 전압 기반 퍼센트 추정
- Wi-Fi `WIFI_PS_MIN_MODEM` 기본 활성화
- FreeRTOS tickless idle, PM/light sleep 사용
- CPU 최대/최소 주파수: 80 / 10 MHz

OLED과 LED는 전체 소비 전류에 영향을 줍니다. 대기 전류, 버튼→ACK 지연, 재연결 시간은 실제 배터리·AP 환경에서 측정하십시오.

## 빌드와 플래시

```powershell
idf.py set-target esp32s3
idf.py reconfigure
idf.py build
idf.py -p COMx flash monitor
```

모니터에서 다음과 비슷한 로그로 S3의 DHCP IP와 설정 수신 상태를 확인할 수 있습니다.

```text
REMOTE_WIFI: connected ip=172.30.1.x rssi=-51
UDP_CLIENT: P4 target not configured; use CanonTetherReceiver sender=00000001
UDP_CLIENT: waiting for authenticated config on UDP port 5003
UDP_CLIENT: P4 target provisioned as 192.168.70.42:5002 by 192.168.70.160
```

## P4 없이 mock 서버로 시험

PC에서 다음을 실행합니다. S3의 target IP는 이 PC의 IPv4 주소로 설정합니다.

```powershell
python tools\mock_p4_udp_server.py `
  --bind 0.0.0.0 `
  --port 5002 `
  --key "<same-hmac-secret>"
```

첫 ACK를 의도적으로 버려 재전송과 duplicate ACK를 확인하려면 다음을 사용합니다.

```powershell
python tools\mock_p4_udp_server.py `
  --bind 0.0.0.0 `
  --port 5002 `
  --key "<same-hmac-secret>" `
  --drop-first
```

Windows에서 mock 서버를 사용할 때만 PC 방화벽에 UDP 5002 인바운드 규칙이 필요합니다. S3가 P4로 직접 전송하는 실제 구성에는 Windows 방화벽 규칙이 필요하지 않습니다. AP의 client isolation도 비활성화해야 합니다.

프로토콜 Python 테스트:

```powershell
python -m unittest discover -s tools -p "test_*.py" -v
```

## 실제 P4/Canon 점검 순서

1. S3와 P4를 같은 2.4 GHz AP에 연결합니다.
2. P4가 UDP 5002를 listen하고 동일한 HMAC 키를 사용하는지 확인합니다.
3. Receiver에 P4 IP/HMAC 키/sender ID를 입력하고 **Set S3**를 누릅니다.
4. Receiver의 `S3_CONFIG APPLIED`와 S3의 `P4 target provisioned` 로그를 확인합니다.
5. UP, DOWN, SHOOT을 각각 한 번 눌러 P4 수신 로그와 Canon 동작을 확인합니다.
6. P4에서 첫 ACK를 차단해 S3가 같은 sequence로 재전송하고 `DUPLICATE`를 성공 처리하는지 확인합니다.
7. S3를 재부팅해 NVS의 P4 주소가 다시 로드되는지 확인합니다.

## 문제 해결

| 증상 | 점검 항목 |
| --- | --- |
| `UDP mode unavailable` | SSID, 포트, HMAC 키 설정 |
| `P4 target not configured` | Receiver에서 P4 주소 입력 후 **Set S3** 실행 |
| `S3 config failed` | 같은 LAN, UDP 5003, sender ID, HMAC 키, AP client isolation |
| Wi-Fi 연결 안 됨 | 2.4 GHz AP, SSID/비밀번호, AP client isolation |
| `NO ACK` | P4 IP/포트, P4 ACK 포맷·HMAC, 공유기 방화벽 |
| mock 서버에 패킷이 안 옴 | PC target IP, Windows UDP 5002 방화벽 규칙 |
| OLED F값이 실제 카메라와 다름 | 현재 프로토콜은 실제 F값 피드백이 없어 로컬 추정값만 표시 |
| SHOOT가 늦게 실행될까 우려됨 | 명령 TTL 만료 후 폐기되며 재연결 후 전송되지 않음 |
