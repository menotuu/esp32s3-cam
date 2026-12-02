# MJPEG2SD migration build

This branch builds the upstream [s60sc/ESP32-CAM_MJPEG2SD](https://github.com/s60sc/ESP32-CAM_MJPEG2SD) application for the GOOUUU ESP32-S3-CAM V1.5 / OV3660 board.

The GitHub Actions workflow fetches upstream at build time and enables:
- PIR peripherals (GPIO 14 is reserved for the external PIR sensor)
- MQTT
- Home Assistant MQTT discovery
- RTSP

The upstream camera pin map is selected as `CAMERA_MODEL_ESP32_S3_CAM`. Face recognition is not included.

## First boot and setup
1. Insert a supported microSD card; the upstream application uses it for recordings and its web UI data.
2. Flash the merged image at address `0x0`.
3. Connect to the camera's initial Wi-Fi access point and complete network setup in its web UI.
4. In the web UI, enable/configure the PIR input and set its pin to GPIO 14.
5. Configure the MQTT broker and topic prefix in the web UI; enable MQTT/Home Assistant discovery.

The upstream project currently provides RTSP but does not document ONVIF support. ONVIF is therefore not claimed by this migration.

The firmware package is produced as a GitHub Actions artifact named `esp32s3-camera-firmware`.
