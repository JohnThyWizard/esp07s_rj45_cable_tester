# ESP-07S RJ45 Cable Tester over Wi-Fi HTTP

A two-board RJ45 cable tester built with two ESP-07S / ESP8266 modules. The master unit, ESP A, provides the web interface and controls the slave unit, ESP B, through HTTP over the same home Wi-Fi network. The project checks RJ45 continuity and detects common wiring faults such as open wires, shorts, and crossed wires.

This repository contains the V19 master firmware with live wire-by-wire progress in the browser, a Greek/English GUI language option, plus the V17 slave firmware.

## Current firmware

| Unit | Firmware | Role |
| --- | --- | --- |
| ESP A | `A_V19_WIFI_HTTP_PROGRESS_OLD_GUI_LANG` | Master, web GUI, cable test logic, Greek/English UI option |
| ESP B | `B_V17_WIFI_HTTP_ROBUST` | Slave, remote GPIO probe API |

The V19 master version keeps the older RJ45-style GUI, but the test status is now updated progressively. Instead of showing all results only at the end, the browser can display wires as they are being tested. The GUI defaults to the original Greek text and includes a language selector that can switch the browser interface to English.


## GUI language option

The ESP A browser GUI defaults to Greek, keeping the original Greek messages such as `Έτοιμο — πάτα TEST`, `Δοκιμή σε εξέλιξη`, and `Βρέθηκαν προβλήματα!`. A language selector is available inside the ESP A main page and can switch the visible interface text to English.

The selected language is stored in the browser with `localStorage`, so it does not change the EEPROM settings and does not affect the cable test logic. If a different phone or computer opens the tester page, it will use Greek by default until changed.

## What it can test

The tester is intended for practical cable wiring checks:

- straight continuity per RJ45 wire
- open wire detection
- short detection on ESP A side and ESP B side
- crossed wire detection
- visual result display through the ESP A browser GUI

It is not a CAT5e/CAT6 certification device. It does not measure Ethernet bandwidth, attenuation, NEXT, return loss, cable category, or real link speed.

## Hardware

Required parts:

- 2 × ESP-07S / ESP8266 modules
- 2 × RJ45 sockets or breakout boards
- stable 3.3 V power for both ESP boards
- pull-up / boot-safe wiring as needed for your ESP-07S modules
- access to a home Wi-Fi network for ESP A and ESP B communication

Important note: GPIO0, GPIO2, and GPIO3/RXD0 are used in the pin layout. These pins can affect ESP8266 boot mode or serial behaviour. For reliable booting, avoid connecting a cable under test while flashing or resetting if the cable/pin state pulls boot pins incorrectly.

## Pin layout

The complete pin layout is included in:

```text
/docs/PIN_LAYOUT_V16_WIFI_HTTP.txt
```

Short summary:

### ESP A / Master

| RJ45 wire | T568B color | ESP A GPIO |
| --- | --- | --- |
| 1 | white-orange | GPIO3 / RXD0 |
| 2 | orange | GPIO4 |
| 3 | white-green | GPIO5 |
| 4 | blue | GPIO12 |
| 5 | white-blue | GPIO13 |
| 6 | green | GPIO14 |
| 7 | white-brown | GPIO0 |
| 8 | brown | GPIO2 |

### ESP B / Slave

| RJ45 wire | T568B color | ESP B GPIO |
| --- | --- | --- |
| 1 | white-orange | GPIO4 |
| 2 | orange | GPIO5 |
| 3 | white-green | GPIO12 |
| 4 | blue | GPIO13 |
| 5 | white-blue | GPIO14 |
| 6 | green | GPIO3 / RXD0 |
| 7 | white-brown | GPIO0 |
| 8 | brown | GPIO2 |

## Folder structure

```text
firmware/
  ESP_A_Master_V19/
    ESP_A_Master_V19.ino
  ESP_B_Slave_V17/
    ESP_B_Slave_V17.ino
docs/
  PIN_LAYOUT_V16_WIFI_HTTP.txt
README.md
CHANGELOG.md
.gitignore
```

Each `.ino` file is placed inside a folder with the same name, so it can be opened directly in Arduino IDE.

## Arduino IDE setup

Use the ESP8266 Arduino core and install/select an ESP8266 board profile compatible with ESP-07S. The firmware uses these libraries from the ESP8266 Arduino core:

```cpp
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPUpdateServer.h>
#include <ESP8266HTTPClient.h>   // ESP A only
#include <WiFiClient.h>          // ESP A only
#include <WiFiUdp.h>
#include <EEPROM.h>
```

Typical upload flow:

1. Open `firmware/ESP_A_Master_V19/ESP_A_Master_V19.ino` and upload it to ESP A.
2. Open `firmware/ESP_B_Slave_V17/ESP_B_Slave_V17.ino` and upload it to ESP B.
3. Configure home Wi-Fi on both devices from their local AP pages.
4. Open the ESP A web page and run the cable test.

## Default access points and OTA update

ESP A creates this recovery/config AP:

```text
SSID: ETH_TESTER
PASS: 12345678
IP:   192.168.4.1
OTA:  /update
User: admin
Pass: rj45ota
```

ESP B creates this recovery/config AP:

```text
SSID: ETH_TESTER_B
PASS: 12345678
IP:   192.168.5.1
OTA:  /update
User: admin
Pass: rj45ota
```

These credentials are suitable for development/testing. Change them before using the project in an untrusted environment or publishing a modified public build.

## How the Wi-Fi HTTP version works

ESP B exposes simple HTTP endpoints used by ESP A:

```text
/api/info
/api/ping
/api/release
/api/probe?d=<driveMask>&p=<pullMask>
```

ESP A discovers ESP B through UDP beacon messages or through a manually configured B IP/host value. ESP A then drives local pins, asks ESP B to apply probe modes, reads the returned bitmap, and classifies each RJ45 wire.

## V19 behaviour

V19 keeps the old GUI style but improves perceived responsiveness. The master exposes:

```text
/api/teststart
/api/teststatus
/api/test
```

The browser starts a test with `/api/teststart` and polls `/api/teststatus`. While the test is running, `/api/teststatus` returns progress information such as phase, current wire, and per-wire status.

## Known limitations

This tester uses ESP8266 GPIO logic and HTTP round-trips over Wi-Fi. It is a wiring tester, not a professional Ethernet cable certifier. Wi-Fi quality can affect test duration. Very noisy wiring, long unshielded leads, unstable power, or boot-pin interference can cause unreliable results.

## License

No license has been selected yet. Add a license file before publishing if you want others to reuse or modify the project under clear terms.
