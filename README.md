# esp32-wifi-ap
SD2PS ESP32 AP for datatransfer
# ESP32 Wi-Fi SD File Server

This project provides an ESP32-based Wi-Fi access point and SD card file server
that can be shared with a secondary MCU (such as an RP2040). The firmware
supports a first-boot captive portal for Wi-Fi provisioning and automatically
falls back to AP mode if station mode cannot connect.

## Features

- Captive portal access point (`PS2_Setup`) for initial Wi-Fi configuration.
- Stores Wi-Fi credentials in NVS using the Arduino `Preferences` API.
- mDNS advertisement at `http://ps2.local` when connected to an existing network.
- Automatic fallback to the captive portal if Wi-Fi connection fails.
- SD card sharing with a second MCU using a GPIO lock line.
- Web-based file manager with list, download, upload, rename, and delete actions.
- No SPIFFS usage; all storage lives on the SD card.

## Hardware wiring

Configure the SPI and lock pins to match your hardware:

| Signal       | Default pin |
|--------------|-------------|
| `SD_LOCK_PIN`| 15          |
| `SD_CS_PIN`  | 5           |
| `MOSI_PIN`   | 23          |
| `MISO_PIN`   | 19          |
| `SCK_PIN`    | 18          |

> **Note:** Ensure the RP2040 tri-states the shared SPI bus when the ESP32
> releases the `SD_LOCK_PIN` so that both controllers can safely share the SD
> card.

## Building

The sketch targets the Arduino-ESP32 core 2.0.x. Place `src/main.cpp` in your
Arduino project (or PlatformIO environment) and build/flash the firmware to your
ESP32 module. No additional libraries are required beyond those included with
the ESP32 Arduino core.

## Usage

1. Power on the ESP32. If no Wi-Fi credentials are stored, the device starts the
   `PS2_Setup` access point and displays a captive portal page for entering
   network credentials.
2. After saving credentials, the ESP32 restarts and attempts to join the
   configured Wi-Fi network. When connected, it advertises `ps2.local` via mDNS
   and serves the SD file manager on port 80.
3. If the connection fails (or later drops), the firmware automatically restarts
   the captive portal so you can update the credentials.
4. The SD card remains accessible to the RP2040 whenever the ESP32 releases the
   lock line. File operations from the web UI briefly take ownership of the SD
   bus and release it when complete.

## Notes

- Adjust the SPI clock speed in `beginSD()` if your wiring or SD card requires a
  lower frequency.
- Consider adding a password to the captive portal and HTTP authentication for
  production deployments.
- The file manager responds with HTML; you can adapt the handlers to provide a
  JSON API if you need automation hooks.
