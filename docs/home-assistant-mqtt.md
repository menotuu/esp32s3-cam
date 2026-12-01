# Home Assistant MQTT

## Broker setup

1. Enable the MQTT integration in Home Assistant and configure the Mosquitto broker add-on.
2. Create an MQTT user/password for the camera.
3. In the camera WebUI, open **AI Features** and enable **Home Assistant MQTT**.
4. Enter the broker's LAN IP address, port (normally 1883), username and password.
5. Save and reboot the camera. Discovery is published automatically after the MQTT connection succeeds.

Use the broker's IP address if the add-on hostname (for example, `core-mosquitto`) is not resolvable from the camera's LAN. This implementation currently uses plain MQTT on the configured port; it does not configure TLS.

## Discovered entities

- `binary_sensor.mibee_motion`: combined PIR OR AI motion
- `binary_sensor.mibee_pir_motion`: PIR input
- `binary_sensor.mibee_ai_motion`: AI frame-difference motion (score threshold 15)
- `binary_sensor.mibee_ai_face`: face detected (not general person detection)
- `select.mibee_detection_mode`: PIR / AI / PIR+AI / OFF

The discovery unique IDs include the factory eFuse serial, so multiple cameras do not share entity identities.

## PIR wiring

The firmware reads the PIR module's digital output on GPIO14. Select HIGH or LOW as the active level in the camera WebUI. Verify the exact board revision before wiring. ESP32-S3 GPIOs are **not 5 V tolerant**: the PIR module's output must not exceed 3.3 V; use a level shifter or divider if required by the module. Power the module according to its datasheet.

The broker host, port and credentials are stored in NVS. Passwords are masked by the config API and are not committed to the repository.
