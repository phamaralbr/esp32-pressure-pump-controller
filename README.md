# ESP32 Pressure Pump Controller

Automatic pressure pump controller using an ESP32 (Wemos S2 Mini) with a built-in web dashboard, daily scheduling, multi-signal pressostat confirmation, hardware watchdog protection, and OTA firmware updates.

![Pump Controller Web UI](docs/ui-preview.jpg)

---

## Features

- **Daily `HH:MM` Schedule**: Configure up to 10 daily refill times (e.g. `14:00`, `23:30`) synced via NTP (`BRT3` by default) and persisted in NVS flash (`Preferences`).
- **Multi-Signal Pressostat Confirmation**: Runs a fill cycle until the pressostat hits `HIGH` for `minHighMs` a configurable number of times (`signalsRequired`, default `2`), pausing for `cooldownMs` (`3000 ms`) between checks so pressure settles.
- **Tactile Web Dashboard**: Served directly from ESP32 flash ([ui_html.h](file:///home/pedro/Documents/esp32-pressure-pump-controller/ui_html.h)) with AMOLED Dark & Light mode toggle, live telemetry, manual fill/stop/unlock controls, and parameter tuning without reflashing.
- **Live Browser Demo**: Open [ui/index.html](file:///home/pedro/Documents/esp32-pressure-pump-controller/ui/index.html) directly in any browser to test UI changes and simulate pressostat signals, WiFi drops, and safety timeouts before flashing.
- **Anti-Freeze & WiFi Recovery**:
  - Disables WiFi modem sleep (`WiFi.setSleep(false)`), auto-reconnects every 30s, and reboots if disconnected for `wifiRebootMin` (default `120` minutes).
  - Enables the ESP32 Task Watchdog Timer (30s timeout) to recover from CPU hangs.
- **Safe Ring-Buffer Event Log**: Stores up to 40 events in fixed memory (`SCHEDULED_FILL`, `MANUAL_FILL`, `SAFETY_TIMEOUT`, `WIFI_REBOOT`, `BOOT` with `esp_reset_reason()`).
- **OTA Firmware Updates**: Upload firmware over WiFi via `ArduinoOTA`.

---

## Hardware

- ESP32 (Tested on Wemos S2 Mini)
  - `pinPressostato`: GPIO `18` (`INPUT_PULLUP`)
  - `pinBomba`: GPIO `35` (`OUTPUT`, initialized `LOW` at boot)
- 12V diaphragm pump + MOSFET driver module
- 12V power supply + 12V → 5V step-down converter

---

## Developing the UI

1. Edit [ui/index.html](file:///home/pedro/Documents/esp32-pressure-pump-controller/ui/index.html) and open it directly in your browser (it runs in **Demo Mode** automatically on `file://` or `?demo=1`).
2. Regenerate the compressed C header [ui_html.h](file:///home/pedro/Documents/esp32-pressure-pump-controller/ui_html.h):
   ```bash
   python3 scripts/build_ui.py
   ```
3. Compile and flash [pump_controller.ino](file:///home/pedro/Documents/esp32-pressure-pump-controller/pump_controller.ino) in Arduino IDE (uses built-in ESP32 libraries only—no external libraries required).
