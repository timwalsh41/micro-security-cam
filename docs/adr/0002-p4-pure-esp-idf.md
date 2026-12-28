# P4 target builds on pure ESP-IDF, not Arduino

The ESP32-P4 environment is pure ESP-IDF (`framework = espidf`); its HAL implementations use ESP-IDF APIs directly (e.g. `esp_video`, `esp_cam_sensor`, `esp_h264`, `esp_wifi_remote`/`esp_hosted`, `esp_http_server`) with no Arduino layer. The Arduino `esp32-camera` library does not support the ESP32-P4, so the camera path requires ESP-IDF components regardless; keeping the whole P4 target on ESP-IDF avoids a hybrid Arduino+IDF stack on a fast-moving fork and matches Espressif's supported camera path. The S3 target keeps its Arduino-based implementations behind the same HAL interfaces; the HAL seam is what keeps the two platforms coexistable.

## Considered Options

- Arduino-as-component on P4 (arduino + espidf mixed) — rejected: hybrid stack, reuses Arduino WiFi/web HAL impls but couples P4 to Arduino core versions on a community fork while the camera still needs raw IDF components

## Consequences

- Every P4 HAL implementation is written against ESP-IDF APIs; Arduino-specific implementations are not shared across platforms
- The S3-vs-P4 framework unification question (migrate S3 to ESP-IDF too) remains open and is revisited after P4 bring-up
