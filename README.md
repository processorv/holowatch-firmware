# HoloWatch firmware

Firmware for the Waveshare ESP32-S3-Touch-AMOLED-1.75 holographic watch prototype.

- Every push to `main` that touches `holowatch/` builds the firmware on GitHub Actions and publishes a release.
- The watch checks the newest release every 5 minutes (and on boot) and updates itself over Wi-Fi.
- First boot: the watch makes a hotspot called **HoloWatch-Setup** with a password shown only on its screen. Join it on your phone and pick your home Wi-Fi. The Wi-Fi password is stored on the watch only, never in this repo.

## First (USB) flash

Board settings: core `esp32:esp32@3.3.10`, FQBN
`esp32:esp32:esp32s3:FlashSize=16M,PartitionScheme=app3M_fat9M_16MB,CDCOnBoot=cdc`,
libraries from `examples/arduino/libraries` in
https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.75 plus `WiFiManager@2.0.17`.

Or flash `holowatch.ino.merged.bin` from the latest release at address `0x0`.
