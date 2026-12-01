# ESP32 Study Timer

A standalone study timer with goal tracking, built on an ESP32 with a 1.3" OLED screen, a joystick and a buzzer. Everything runs on the device, with no app and no computer needed after uploading.

## What it does

1. Pick a study length (15–60 min) and a break length (5–15 min)
2. Set a session goal (pages, problems, cards or tasks)
3. 3-2-1 countdown, then the study timer starts (click = pause/resume, hold = cancel)
4. Enter how much you actually did and rate the session quality (1–3)
5. Score screen: how much of your goal you finished, and whether you beat your plan
6. Break timer, then back to the start

Every finished session is saved to the ESP32's flash memory. There's also a stats screen (push down on the first screen).

## Parts

- ESP32 dev board
- 1.3" I2C OLED (SH1106) or 0.96" (SSD1306)
- HW-504 joystick module
- Active or passive buzzer
- Breadboard (a big one, or two, since the ESP32 is wide) and jumper wires
- Power bank or USB power

## Wiring

| Part | Pin | ESP32 |
|---|---|---|
| OLED | SDA | GPIO 21 |
| OLED | SCL | GPIO 22 |
| Joystick | VRx | GPIO 34 |
| Joystick | VRy | GPIO 35 |
| Joystick | SW | GPIO 32 |
| Buzzer | + | GPIO 25 |
| All | VCC | 3.3V |
| All | GND | GND |

Power everything from the **3.3V** pin, not 5V. The ESP32's pins work at 3.3V and are not 5V tolerant.

## Setup

1. Install the **esp32** board package by Espressif in the Arduino IDE
2. Install the **U8g2** library by olikraus (Library Manager)
3. Open `study_timer/study_timer.ino`, select **ESP32 Dev Module**, and upload

## Settings

All settings are at the top of the code:

- `OLED_IS_SH1106`: `1` for SH1106 (most 1.3" screens), `0` for SSD1306. Flip it if the picture looks shifted.
- `BUZZER_PASSIVE`: `false` for an active buzzer (plain beep), `true` for a passive one (plays tones)
- `TEST_MODE`: `true` makes one minute last 3 seconds, so you can test the whole flow quickly
- `STUDY_OPTIONS`, `BREAK_OPTIONS`, `UNITS`: the choices shown on screen
- `WIFI_SSID` / `WIFI_PASS`: optional. Only used once to get the date for "today" and streak stats. Without WiFi, the stats screen shows total sessions and average.

## Session data

Sessions are saved as CSV lines: `epoch,study_min,goal,done,quality,unit_index`.
Open the Serial Monitor at 115200 baud and send `d` to print them, or `z` to delete them.
