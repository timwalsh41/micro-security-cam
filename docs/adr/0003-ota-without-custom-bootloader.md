# OTA updates use the stock ESP32 bootloader behind the `OtaHal` seam

Firmware updates on both ESP32 targets use the stock Espressif bootloader and its standard OTA app slots rather than a custom bootloader. The platform writes the incoming firmware image to the inactive OTA slot via `esp_ota_*`, relies on the stock bootloader to validate the image and select the boot slot, and uses its pending-verify rollback state to confirm a healthy boot. All platform-specific image validation, slot selection and rollback confirmation sit behind `hal::OtaHal`, so shared OTA code handles only opaque byte chunks and a size limit.

## Considered Options

- Custom bootloader with a bespoke staging or swap scheme — rejected: maintaining and validating custom boot code on both platforms adds brick risk without gaining capabilities the stock bootloader already provides (checksum, SHA-256, rollback)
- Calling `esp_ota_*` directly from shared OTA services — rejected: leaks ESP-IDF types, ESP32 image format and otadata concepts into platform-agnostic code, blocking a future non-ESP32 platform
- Staging firmware on SD with a custom bootloader — rejected: requires SD access during boot and duplicates the existing OTA app slots, while adding arbitration and failure modes

## Consequences

- Maximum image size is bounded by the inactive OTA app partition; declared sizes exceeding it are rejected before flashing
- Image format checks (magic, chip ID, header, segments, checksum, SHA-256) and boot-slot selection are platform-specific concerns of `hal::OtaHalImpl`
- Rollback confirmation depends on the bootloader's pending-verify state; `confirm_boot()` must be called only once the device has booted far enough to prove health, and returns false when no rollback is pending
- A future non-ESP32 platform can implement `hal::OtaHal` with its own bootloader or staging scheme without changing shared OTA service logic
