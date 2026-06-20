# Changelog

## V19

- Added ESP A GUI language selector: Greek remains the default, English is optional.
- The language choice is stored in browser `localStorage`; firmware test logic is unchanged.
- Restored the project to the Wi-Fi HTTP RJ45 tester without CAT/speedtest features.
- ESP A firmware provides live wire-by-wire progress through `/api/teststatus`.
- Keeps the old RJ45-style GUI.
- Uses faster HTTP timeout/retry constants compared with the slow V17 scan.
- Uses fast-safe continuity mapping with voting instead of the original full O(N²) scan.
- ESP B remains on V17 robust HTTP firmware.

## V17

- ESP-NOW removed.
- ESP A and ESP B communicate through HTTP over the home Wi-Fi LAN.
- ESP B provides `/api/probe`, `/api/release`, `/api/info`, and `/api/ping`.
