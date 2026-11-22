# SMS Gateway Device

Embedded SMS gateway device using ESP32 with SIM800 module, integrated with the ServerBootShutdownManagement automation platform.

**Monorepo:** In [ServerBootShutdownManagemement](https://github.com/tinel-c/ServerBootShutdownManagemement) this firmware is a **git submodule** at `device/PlatformIO_esp32-sms-gateway` (clone the parent with `git clone --recurse-submodules` or run `git submodule update --init --recursive` after clone).

## Overview

This device provides SMS send/receive and voice calls through MQTT, so the automation platform can send texts, place a call, or ring a number five times and hang up as an alarm.

**Hardware:** LilyGo T-Call SIM800  
**Framework:** PlatformIO with Arduino  
**Communication:** MQTT over WiFi (or GPRS)

## Features

- ✅ **Send SMS** via MQTT commands
- ✅ **Voice call** and a **5-call alarm** (`fw` ≥ 1.1.5): each alarm attempt rings about 15 s, then the modem hangs up
- ✅ **Receive SMS** and publish to MQTT
- ✅ **MQTT Integration** with project's topic structure
- ✅ **Timestamp Support** via NTP
- ✅ **WiFi or GPRS** connectivity options
- ✅ **Status Monitoring** via MQTT
- ✅ **Self-Recovery** - Automatic reconnection for WiFi and MQTT
- ✅ **Reset Detection** - Announces device resets via MQTT and SMS
- ✅ **Emergency SMS Alerts** - Sends SMS when WiFi/MQTT fails
- ✅ **Watchdog Timer** - Prevents system hangs
- ✅ **Robust Error Handling** - Handles connection failures gracefully

## Hardware Requirements

- **LilyGo T-Call SIM800** development board
  - ESP32 microcontroller
  - SIM800 GSM/GPRS module
  - IP5306 power management
  - BME280 sensor (optional)
- **SIM Card** with SMS capability
- **Micro USB cable** for programming and power

## Installation

### 1. Prerequisites

- [PlatformIO](https://platformio.org/) installed (VS Code extension recommended)
- USB drivers for ESP32
- Active SIM card with SMS capability

### 2. Clone and setup

**Standalone (this repository only):**
```bash
git clone https://github.com/tinel-c/PlatformIO_esp32-sms-gateway.git
cd PlatformIO_esp32-sms-gateway
```

**Inside the automation monorepo** (this folder is a submodule):
```bash
cd device/PlatformIO_esp32-sms-gateway
```
Use from repo root: `cd device/PlatformIO_esp32-sms-gateway` after `git submodule update --init --recursive`.

### 3. Configuration

1. **Copy configuration template:**
   ```bash
   cp include/passwords.h.example include/passwords.h
   ```

2. **Edit `include/passwords.h`** with your settings:
   ```cpp
   // WiFi credentials (if using WiFi)
   const char* ssid = "YOUR_WIFI_SSID";
   const char* password = "YOUR_WIFI_PASSWORD";

   // MQTT Broker
   const char* mqtt_server = "192.168.1.100";
   const int mqtt_port = 1883;
   const char* mqtt_username = "your_username";
   const char* mqtt_password = "your_password";

   // MQTT Client ID
   const char* mqtt_client_id = "PlatformIO_esp32-sms-gateway";

   // GPRS/APN (if using GPRS)
   const char apn[] = "net";
   const char user[] = "";
   const char pass[] = "";
   
   // Emergency SMS notification (optional)
   // Phone number to receive alerts when WiFi/MQTT fails
   #define EMERGENCY_PHONE_NUMBER "+1234567890"  // Include country code
   
   // OTA (Over-The-Air) update password (optional but recommended)
   #define OTA_PASSWORD "your_ota_password"  // Leave empty to disable password
   ```

3. **Configure YAML** (optional, for reference):
   ```bash
   cp config/.env.example config/.env
   # Edit config/.env with your values
   ```

### 4. Build and Upload

```bash
# Build the project
pio run

# Upload to device
pio run --target upload

# Monitor serial output
pio device monitor
```

## MQTT Topic Structure

The device follows the project's MQTT topic convention: `{domain}/{location}/{device}/{type}/{action}`

### Command Topics (Subscribe)

| Topic | Direction | Description |
|-------|-----------|-------------|
| `sms/gateway/command/send` | Dashboard → Device | Send SMS command |
| `sms/gateway/command/call` | Dashboard → Device | Voice call, hang up, or 5-call alarm (`fw` ≥ 1.1.5) |
| `sms/gateway/watchdog/enroll` | Device → Gateway | Enroll / update monitored device (`name`, optional `interval` s) |
| `sms/gateway/watchdog/delete` | Client → Gateway | Remove monitored device (`name`) |
| `sms/gateway/watchdog/heartbeat` | Device → Gateway | Heartbeat for enrolled device (`name`) |

**Send SMS Command Format:**
```json
{
  "to": "+1234567890",
  "text": "Hello from automation!"
}
```

**Voice call (`fw` ≥ 1.1.5):** `{"action":"call","to":"40740244845"}` dials until `{"action":"hangup"}` or 60 s. `{"action":"alarm","to":"40740244845"}` dials five times; each attempt rings about 15 s and then the modem hangs up. Progress is published on `sms/gateway/call/status`.

**Watchdog enroll / heartbeat:** ESP devices self-register with [`sms_watchdog_client.h`](../templates/platformio-esp32/include/sms_watchdog_client.h) (`name` = fleet id, default interval 60 s). The watch list is RAM-only (max 10). From `fw` 1.1.3, re-enroll with the same name and interval is a silent no-op (no SMS); a changed interval still sends an “updated” SMS. The status topic marks a device offline after **2 × interval** once it has heartbeated. From `fw` 1.1.4 an SMS is sent only after **10 minutes** continuously offline, at most one “lost” text per device every **30 minutes**, and one “online” text only after that lost text. Short flaps produce no SMS.

### Status Topics (Publish)

| Topic | Direction | Description |
|-------|-----------|-------------|
| `sms/gateway/status` | Device → Dashboard | Fleet JSON: `device`, `fw`, `ip`, `ota_port`, `wifi`, `mqtt`, `gsm`, `uptime_s`, `rssi`, `boot_count`, `timestamp` |
| `sms/gateway/status/timestamp` | Device → Dashboard | ISO8601 clock string |
| `sms/gateway/watchdog/status` | Device → Dashboard | JSON array of enrolled devices (`name`, `interval`, `online`, `age`) |
| `sms/gateway/call/status` | Device → Dashboard | Call progress (`state`, `to`, `attempt`, `times`, `alarm`, `detail`) |

### Receive Topics (Publish)

| Topic | Direction | Description |
|-------|-----------|-------------|
| `sms/gateway/receive/from` | Device → Dashboard | Phone number of received SMS |
| `sms/gateway/receive/text` | Device → Dashboard | Text content of received SMS |
| `sms/gateway/receive/timestamp` | Device → Dashboard | Timestamp when SMS was received |

### Send Topics (Publish)

| Topic | Direction | Description |
|-------|-----------|-------------|
| `sms/gateway/send/response` | Device → Dashboard | Send operation result |
| `sms/gateway/send/timestamp` | Device → Dashboard | Timestamp when SMS was sent |
| `sms/gateway/reset` | Device → Dashboard | Device reset announcement |
| `sms/gateway/error` | Device → Dashboard | Error notifications |
| `sms/gateway/ota/status` | Device → Dashboard | `device`, `fw`, `state`, `detail` |
| `sms/gateway/ota/progress` | Device → Dashboard | `device`, `progress`, `total`, `percent` |

**Send Response Format:**
```json
{
  "success": true,
  "to": "+1234567890",
  "timestamp": "2026-01-25T17:00:00+00:00"
}
```

## Usage Examples

### Send SMS via MQTT

```bash
# Using mosquitto_pub
mosquitto_pub -h 192.168.1.100 \
  -t "sms/gateway/command/send" \
  -m '{"to": "+1234567890", "text": "Server is online!"}'
```

### Place a call or a 5-call alarm

```bash
mosquitto_pub -h 192.168.1.100 \
  -t "sms/gateway/command/call" \
  -m '{"action":"alarm","to":"40740244845","times":5}'

mosquitto_pub -h 192.168.1.100 \
  -t "sms/gateway/command/call" \
  -m '{"action":"hangup"}'
```

`action` `call` stays connected until hang up or 60 s. Progress is on `sms/gateway/call/status`.

### Monitor Received SMS

```bash
# Monitor received SMS messages
mosquitto_sub -h 192.168.1.100 -t "sms/gateway/receive/+" -v
```

### Check Device Status

```bash
# Monitor device status
mosquitto_sub -h 192.168.1.100 -t "sms/gateway/status" -v
```

## Integration with Automation Platform

The SMS gateway integrates with the automation platform's SMS/Notification domain (500-599):

- **Domain:** SMS/Notifications (500-599)
- **Device:** SMS Gateway (510-519)
- **Node-RED Flows:** Can be added to `nodered/flows/510-sms-gateway-controls.json`

### Example Node-RED Integration

Create a Node-RED flow to send SMS from automation:

```json
{
  "id": "sms_send_flow",
  "type": "mqtt out",
  "topic": "sms/gateway/command/send",
  "qos": 1,
  "payload": "{\"to\": \"{{msg.phone}}\", \"text\": \"{{msg.message}}\"}"
}
```

## Configuration Files

- **`include/passwords.h`** - WiFi, MQTT, and GPRS credentials (not in git)
- **`include/config.h`** - Hardware pins, MQTT topics, timing (in git)
- **`config/sms_gateway_config.yaml`** - YAML configuration reference
- **`config/.env.example`** - Environment variables template

## Self-Recovery Features

The device includes robust self-recovery mechanisms:

### Automatic Reconnection
- **WiFi**: A periodic reconnection path runs (see `WIFI_RECONNECT_ATTEMPTS` and `WIFI_CHECK_INTERVAL` in `include/config.h`). The firmware also **syncs the internal WiFi-connected flag to `WiFi.status()` every main-loop iteration**, so if the ESP32 stack **auto-reconnects** after the AP or power returns, MQTT recovery is not blocked while waiting for the next slow timer tick.
- **MQTT**: Automatically reconnects with up to 5 failed attempts per alert cycle, with **rate limiting** between tries. Before each connect, the firmware **resets the underlying TCP client** (drops stale sessions after long outages) so the device can reach the broker again without a full reboot.
- **GSM**: Modem is reinitialized on startup

### Reset Detection
- Device tracks boot count using RTC memory
- Announces resets via MQTT (`sms/gateway/reset`)
- Sends SMS notification if MQTT unavailable (if emergency number configured)

### Emergency SMS Alerts
When WiFi or MQTT fails, the device can send SMS alerts:
- Configure `EMERGENCY_PHONE_NUMBER` in `include/passwords.h`
- Alerts sent when:
  - **Device comes online** - SMS notification after successful initialization
  - WiFi connection fails on boot
  - WiFi reconnection attempts exhausted
  - MQTT connection attempts exhausted (repeated in cycles; counter resets to limit spam)
  - **MQTT recovers after an outage** - optional **“MQTT connection restored”** SMS when reconnecting after at least one failed connect in that recovery (omitted on a clean first MQTT connect at boot)
  - Device resets (if MQTT unavailable)

**Device Online Notification:**
After successful initialization, the device automatically sends an SMS with:
- Boot count
- WiFi connection status and IP address
- MQTT connection status
- GSM module status

Example message:
```
SMS Gateway: Device is ONLINE
Boot #5
WiFi: Connected
IP: 192.168.1.50
MQTT: Connected
GSM: Ready
```

### Watchdog Timer
- 60-second watchdog timer prevents system hangs
- Automatic reset if main loop stops responding

### OTA (Over-The-Air) Updates

Firmware `1.1.0` and later uses the same fleet OTA path as the illumination board.

- Status `sms/gateway/status` includes `device`, `fw`, `ip`, and `ota_port` (3232).
- `ArduinoOTA.begin()` runs only after Wi-Fi has an address. `ArduinoOTA.handle()` runs from `loop()`.
- There is no MQTT enable command. Serial logs `[OTA] listening on x.x.x.x:3232`.
- `pio run -e lilygo-t-call` builds, then `scripts/ota_after_build.py` calls the monorepo fleet tool when this repo is checked out as a submodule.
- First flash is UART: `SKIP_FLEET_OTA=1 pio run -e lilygo-t-call -t upload --upload-port COMx`.
- Optional `OTA_PASSWORD` in `include/passwords.h`. Leave it empty for no password.
- MQTT client id is `PlatformIO_esp32-sms-gateway` (`DEVICE_ID` in `include/config.h`).

```bash
# Day-to-day, from this directory, inside the monorepo:
pio run -e lilygo-t-call

# Watch progress
mosquitto_sub -h 192.168.2.4 -t "sms/gateway/ota/+" -v
```

On Windows, local `espota` often fails after the UDP invite. The fleet tool retries over SSH on `192.168.2.4`. Set `SKIP_FLEET_OTA=1` to build without flashing.

## Troubleshooting

### Device Not Connecting to MQTT

1. Check WiFi credentials in `include/passwords.h`
2. Verify MQTT broker is accessible
3. Check serial monitor for connection errors
4. Verify MQTT username/password are correct
5. Device will automatically retry - check serial monitor for retry attempts

### SMS Not Sending

1. On boot, serial should show `[GSM] Modem already on` or `[GSM] Modem detected`. `Modem not responding` means the SIM800 never answered `AT`. Firmware `1.1.2` enables the IP5306 boost, probes `AT` before touching PWRKEY (so an OTA reboot does not toggle a running modem off), then pulses PWRKEY low for 1 s and releases it.
2. Verify SIM card is active and has credit
2. Check signal strength (should be visible in serial monitor)
3. Verify phone number format includes country code (e.g., +1234567890)
4. Check serial monitor for AT command errors

### SMS Not Receiving

1. Verify SIM card supports SMS reception
2. Check that SMS buffer is being read (see serial monitor)
3. Ensure device is powered and connected to network

### Serial Monitor Debugging

Enable AT command debugging by uncommenting in `src/main.cpp`:
```cpp
#define DUMP_AT_COMMANDS
```

## Hardware Pin Reference

| Pin | Function | Description |
|-----|----------|-------------|
| 5 | MODEM_RST | SIM800 reset & IP5306 IRQ |
| 4 | MODEM_PWKEY | SIM800 power key |
| 23 | MODEM_POWER_ON | SY8089 4V4 regulator enable |
| 27 | MODEM_TX | SIM800 TX (to ESP32 RX) |
| 26 | MODEM_RX | SIM800 RX (from ESP32 TX) |
| 35 | ADC_BAT | Battery voltage ADC |

## Library Dependencies

- **TinyGSM** - GSM/GPRS communication
- **PubSubClient** - MQTT client
- **ArduinoJson** - JSON parsing
- **SparkFun BME280** - Environmental sensor (optional)

## Development

### Project Structure

```
PlatformIO_esp32-sms-gateway/   (repository root, or device/PlatformIO_esp32-sms-gateway/ in the monorepo)
├── src/
│   └── main.cpp              # Main application code
├── include/
│   ├── config.h              # Configuration constants
│   ├── passwords.h.example   # Credentials template
│   └── passwords.h           # Your credentials (not in git)
├── config/
│   ├── sms_gateway_config.yaml # YAML config reference
│   └── .env.example          # Environment variables template
├── platformio.ini            # PlatformIO configuration
├── .gitignore                # Git ignore rules
└── README.md                 # This file
```

### Building

```bash
# Build for LilyGo T-Call
pio run

# Or specify environment explicitly
pio run -e lilygo-t-call

# Clean build
pio run --target clean
```

### Uploading

**Serial Upload (Initial Setup):**
```bash
# Upload to device via USB
pio run --target upload

# Upload and monitor
pio run --target upload && pio device monitor
```

**OTA upload (after the first UART flash):**
```bash
pio run -e lilygo-t-call
```

That build calls the monorepo fleet tool. Do not pass the device IP to `pio run -t upload` (that target is esptool on a serial port).

**Find Device IP:**
- Serial log: `[OTA] listening on <ip>:3232`
- MQTT `sms/gateway/status` field `ip`

## License

This repository may be used standalone or as a submodule of [ServerBootShutdownManagemement](https://github.com/tinel-c/ServerBootShutdownManagemement); see the monorepo root for the project `LICENSE` when distributed together.

## References

- [LilyGo T-Call SIM800](https://github.com/Xinyuan-LilyGO/LilyGo-T-Call-SIM800)
- [TinyGSM Library](https://github.com/vshymanskyy/TinyGSM)
- [PlatformIO Documentation](https://docs.platformio.org/)
- [Project MQTT Protocol](../docs/MQTT_PROTOCOL.md)
- [OTA Developer Guide](../docs/developer/OTA_DEVICE_UPDATES.md) - Complete OTA development guide

## Support

For issues and questions:
- Check [Troubleshooting](#troubleshooting) section
- See main project [Troubleshooting Guide](../docs/TROUBLESHOOTING.md)
- Review [MQTT Protocol Documentation](../docs/MQTT_PROTOCOL.md)
