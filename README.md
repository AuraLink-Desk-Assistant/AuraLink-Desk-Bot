# AuraLink Desk Bot

**AI-powered personal desk assistant** (ESP32 + ST7789 UI Node)

AuraLink Desk Bot is a compact, always-on desk companion that brings key ambient info and AI interaction to a small screen: live sensor metrics, chat history, unread email summaries, and a one-button voice assistant toggle.

This repository contains the **ESP32 UI Node firmware** for a **320×240 landscape** interface running on an **ST7789 (240×320) panel**.

---

## What it does

### On-device UI (4 pages)

- **Dashboard**
  - Shows: **Temp, Humidity, Gas, Light, Motion**
  - Shows: **Server status** + **mail badge** (unread count)
  - Shows: **Voice status** (ON/OFF)
- **Chat**
  - Displays recent chat history (user/AI lines) from the server session
- **Mail**
  - Displays summaries for **latest unread emails** (up to 2 shown)
  - Highlights when a new unread appears
- **Settings**
  - Displays SSID, IP, RSSI, selected server, health, chat session, voice status

### Buttons

- **GPIO27** — Navigation + Refresh  
  - Short press: next page  
  - Long press: refresh current page data
- **GPIO26** — Voice toggle  
  - Short press: enable/disable voice on the server and refresh UI

### Server failover

You can provide multiple server base URLs. The firmware:

- probes candidates via `GET /health`
- uses the first healthy server
- auto-fails over after repeated HTTP failures

---

## Hardware

### Required

- **ESP32**
- **ST7789 240×320 TFT** (used in **landscape 320×240** via rotation)
- **2 momentary buttons** wired to GND (using internal pull-ups)

### Wiring (SPI)

| Signal | ESP32 Pin        |
| ------:| ----------------:|
| SCK    | 18               |
| MOSI   | 23               |
| CS     | 14               |
| DC     | 16               |
| RST    | 17               |
| BL     | 32 (or tie high) |

### Buttons

| Button       | ESP32 Pin | Notes                             |
| ------------:| ---------:| --------------------------------- |
| Nav/Refresh  | 27        | `INPUT_PULLUP`, active-low to GND |
| Voice Toggle | 26        | `INPUT_PULLUP`, active-low to GND |

---

## Firmware dependencies

Install these Arduino libraries:

- **WiFi** (ESP32 core)
- **HTTPClient** (ESP32 core)
- **ArduinoJson**
- **Adafruit GFX Library**
- **Adafruit ST7789 and ST7735 Library**
- **SPI** (core)

---

## Configuration

Edit these constants in the sketch:

```cpp
const char* WIFI_SSID = "MY_WIFI";
const char* WIFI_PASS = "PASS_123";

const char* SERVER_CANDIDATES[] = {
  "http://server.auralink.com"
};

String CHAT_SESSION_ID = "display";
```
