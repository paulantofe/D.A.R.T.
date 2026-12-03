# D.A.R.T. Rover
**Dual Architecture Rover Technology**

D.A.R.T. is a dual-MCU, 2WD rover prototype designed for real-time teleoperation. The ESP32-CAM provides the network-facing browser interface and live camera stream, while an STM32F407 performs deterministic motion control, hardware safety handling, and sensor processing.

The project combines embedded firmware, a web server and browser dashboard, a framed inter-MCU protocol, and a modular service architecture intended to support reliable rover operation and low-friction feature growth.

## Features

- ESP32-CAM web dashboard served from LittleFS.
- Live MJPEG camera stream on a dedicated HTTP server.
- mDNS rover discovery at `http://dart.local`.
- WASD and pointer-based rover control.
- Single-client control ownership.
- Target-speed controls from `0` to `200 mm/s` in `10 mm/s` steps.
- Arrow Up/Down target-speed shortcuts; movement remains WASD-only.
- Headlight control.
- ESP32-to-STM32 UART transport using the shared Rover Data Transport (RDT) protocol.
- STM32 differential-drive motion service with encoder feedback and PID motor control.
- Link, browser, and control watchdogs with failsafe behavior.
- INA219-based power monitoring with filtered battery percentage estimation and undervoltage fault logic.
- WS2812 LEDs for system-state indication and rover headlights.
- Lightweight, custom-developed drivers for DC motors, encoders, the INA219, and WS2812 LEDs.
- 3D-printed, custom-designed rover chassis.

## System architecture

```mermaid
flowchart LR
    Browser[Browser dashboard]
    WiFi[Wi-Fi network]
    ESP[ESP32-CAM<br/>Web server + camera + RDT endpoint]
    STM[STM32F407<br/>Motion + safety + sensors]
    RDT[UART 115200 8N1<br/>RDT frames]
    Driver[Motor driver]
    Motors[Left and right DC motors]
    Encoders[Quadrature encoders]
    INA[INA219 power monitor]

    Browser -->|HTTP assets and WebSocket /ws| WiFi
    WiFi --> ESP
    ESP -->|RDT control, 50 ms| RDT
    RDT --> STM
    STM -->|RDT status, 500 ms| RDT
    STM -->|PWM and direction| Driver
    Driver --> Motors
    Motors --> Encoders
    Encoders --> STM
    INA -->|I2C2| STM
    ESP -->|MJPEG stream, port 81| Browser
```

### ESP32-CAM

The ESP32 owns:

- Wi-Fi provisioning through WiFiManager.
- mDNS name `dart.local`.
- The browser dashboard and its WebSocket control endpoint.
- The native camera stream server on port `81`.
- RDT frame encoding, decoding, handshake supervision, and status publication.
- Periodic transmission of the current motor, headlight, and speed command.

The web assets are in `esp32_network_controller/data/` and are served explicitly by `server.cpp`:

| Resource | Purpose |
| --- | --- |
| `/` | Dashboard HTML |
| `/style.css` | Dashboard styling |
| `/script.js` | Dashboard behavior |
| `/ws` | Single-client WebSocket control and telemetry |
| `http://<host>:81/stream` | MJPEG camera stream |

Only one WebSocket client may control the rover. The active client sends the browser heartbeat message `P`; a missing heartbeat causes the ESP32 to disconnect the client, clear the command, and stop active movement input.

### STM32F407

The STM32 owns:

- Manual peripheral configuration and HAL startup.
- The RDT UART receive/transmit service.
- Motion direction and target-speed handling.
- Two RMC motor-controller instances with PWM, direction GPIO, encoders, and PID control.
- Lighting control.
- System-state transitions, failsafe handling, and status reporting.
- INA219 power monitoring through I2C2.

The application superloop processes the link, motion, system-state, and lighting services.

## Browser controls

| Input | Effect |
| --- | --- |
| `W` | Forward |
| `A` | Turn left |
| `S` | Reverse |
| `D` | Turn right |
| Pointer buttons | Same movement commands |
| `F` | Toggle headlight |
| Arrow Up | Increase target speed |
| Arrow Down | Decrease target speed |
| Speed `-` / `+` buttons | Change target speed |

Movement keys can be combined to produce diagonal commands. Opposing inputs on the same axis are remembered, so releasing the active direction can restore the other held direction.

Target speed is sent independently from movement as a WebSocket text message:

```text
V<speed_mm_s>
```

Examples: `V0`, `V100`, and `V200`. The ESP32 accepts only decimal values from `0` through `200`, and only the active driver can change the setpoint.

## Rover Data Transport (RDT)

RDT is the shared binary protocol between the ESP32 and STM32.

### Physical link

- UART
- `115200` baud
- `8N1`
- No hardware flow control
- ESP32 `Serial1`
- STM32 `USART1`

### Frame format

```text
Start | Escaped Type | Escaped Length | Escaped Payload | Escaped CRC-8
```

| Field | Value |
| --- | --- |
| Start byte | `0xAA` |
| Escape byte | `0x7D` |
| CRC polynomial | `0x07` |
| CRC input | Unescaped Type, Length, and Payload bytes |
| Control type | `0x01` |
| Status type | `0x02` |
| Handshake type | `0x03` |

The CRC is calculated before escaping and does not include the start byte. Escaping is then applied to every byte after the start byte, including the CRC itself. The escape byte followed by `0xAA` represents a literal `0xAA`; the escape byte followed by `0x7D` represents a literal `0x7D`.

### Control payload

Control payload length is `3` bytes:

```text
[motor command] [headlight command] [target speed in mm/s]
```

The target-speed byte is limited to `0` through `200`. The ESP32 transmits the current control payload every `50 ms` while the link is online.

| Command | Meaning |
| --- | --- |
| `0x80` | Forward |
| `0x81` | Forward-left |
| `0x82` | Left |
| `0x83` | Backward-left |
| `0x84` | Backward |
| `0x85` | Backward-right |
| `0x86` | Right |
| `0x87` | Forward-right |
| `0x88` | Stop |
| `0x91` | System fault |
| `0x92` | Failsafe |

Headlight commands are `0x93` (on) and `0x94` (off).

### Status payload

Status payload length is `13` ASCII bytes:

```text
[battery percent: 000-100][current: +00.00/-00.00][speed: +000/-000]
```

The STM32 sends status every `500 ms`. The ESP32 decodes the payload and publishes battery, measured speed, link state, system state, and Wi-Fi RSSI to the active browser client every `300 ms`.

### Handshake and watchdogs

1. The STM32 sends a handshake request (`0x60`) every `50 ms`.
2. The ESP32 requires three valid requests within the request interval.
3. The ESP32 replies with handshake acknowledgment (`0x61`) and marks the link online.
4. The STM32 accepts the link after a valid acknowledgment.

| Watchdog | Timeout |
| --- | ---: |
| Handshake request interval | `100 ms` |
| Handshake establishment | `1000 ms` |
| STM32 control frame watchdog | `200 ms` |
| ESP32 status frame watchdog | `1500 ms` |
| Browser heartbeat watchdog | `1500 ms` |

Only complete, valid, CRC-checked frames refresh the corresponding link watchdog. A control timeout stops the STM32 motion service and restarts the handshake in failsafe. A status timeout puts the ESP32 link offline and clears its active movement and speed commands.

## STM32 services

### Motion service

The motion service converts a requested direction and non-negative linear speed into left and right wheel targets. It supports straight, turning, and diagonal commands, limits wheel targets to `200 mm/s`, and delays large direction reversals until the motors are near rest.

Measured wheel speed is calculated from encoder counts at the `10 ms` control interval. The service maintains a ten-sample moving average and an EMA for reported rover speed.

Current motor configuration:

- Wheel circumference: `204 mm`
- Encoder resolution: `2475 ticks/revolution`
- Nominal motor speed: `90 RPM`
- PID gains: `kp = 1.0`, `ki = 3.0`, `kd = 0.0`

### Power service

The power service owns the INA219 instance and exposes:

```c
P_Init()
P_Process()
P_ReadBusVoltage_V()
P_ReadShuntVoltage_mV()
P_ReadCurrent_A()
P_ReadPower_W()
P_ReadBatteryPercent()
```

`P_Process()` performs periodic power tasks:

1. Read the raw bus voltage every `500 ms`.
2. Apply a ten-sample moving-window average.
3. Apply an EMA with `alpha = 0.20`.
4. Convert the filtered voltage to a cached battery percentage.
5. Request `SS_State_Systemfault` when raw voltage is at or below `6.0 V` continuously for at least `2 s`.

The modeled battery range is `6.0 V` to `8.4 V` for a 2S Li-ion pack. The percentage is a **filtered linear approximation**, not an accurate state-of-charge estimator.

## System states

The STM32 system-state service uses:

- `Boot`
- `Idle`
- `Moving`
- `Failsafe`
- `Systemfault`

The ESP32 exposes corresponding browser-facing states as `offline`, `idle`, `moving`, `failsafe`, and `systemfault`. Failsafe is intended to recover after communication is restored. System fault is terminal for the current boot and requires a reboot or power cycle.

## Repository layout

```text
esp32_network_controller/
  data/       LittleFS dashboard assets
  include/    ESP32 public headers
  src/        ESP32 application, server, camera, and RDT code

stm32_motor_controller/
  Application/ STM32 services
  BSP/         Motor and INA219 drivers
  Core/        HAL startup, callbacks, and peripheral configuration
  Drivers/     Vendored CMSIS and STM32 HAL sources

shared/
  rdt_protocol/ Shared RDT framing, CRC, encode, and decode implementation
```
