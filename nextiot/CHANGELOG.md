# Changelog

The library is pre-1.0: the API can still change between minor versions.

## 0.6.0

- **MIT license, public repositories.** The library is MIT licensed and has a
  public repository under https://github.com/nextlabs-iot; the ESP-IDF
  component manager can fetch it from there.
- **First release of NextIoT for ESP-IDF**, with what NextIoT for Arduino
  0.6.0 does: timestamped values with an outbox kept in NVS, HTTPS or MQTT,
  dashboard switches (`nextiot_bind_output`) and commands, settings from the
  console, device logs, the clock from NextIoT, deep sleep, signed updates
  over the air with rollback, CA changes from the console, and set-up from
  the console or a phone. The same NVS keys as Arduino: a board keeps its
  set-up when it moves from one to the other (the Arduino outbox is removed).
- Uses only ESP-IDF's own components; any ESP32 with Wi-Fi or Ethernet,
  ESP-IDF 5.1 or newer.
- Replaces `nextiot_ota` (the update client alone, which needed your own
  signature check): `nextiot.h` does it all.
