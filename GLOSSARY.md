# Micro Security Cam

Firmware domain for a small networked security camera. One codebase builds for multiple hardware platforms behind a common HAL seam.

## Language

**Platform**:
A supported hardware target the firmware builds for, identified by a PlatformIO environment (e.g. the Seeed XIAO ESP32S3 Sense, the Waveshare ESP32-P4 dev kit).
_Avoid_: board, device, variant (for the target as a whole)

**Bring-up**:
The milestone of work that makes a new platform build, boot, and reach feature parity with existing platforms behind the existing HAL interfaces — before any platform-specific feature work.

**HAL seam**:
The boundary of abstract interfaces (`include/hal/`) that separates platform-agnostic services from platform-specific implementations; the point where a new platform plugs in.

**Feature parity**:
The state where a platform supports the same user-visible capabilities (stills capture, MJPEG recording and streaming, web UI, config) as the reference platform.

**Reference platform**:
The platform that defines feature parity and must stay regression-free; currently the Seeed XIAO ESP32S3.

**Firmware image**:
The complete binary that replaces the running application, including the platform header, segments, checksum and any appended digest.
_Avoid_: OTA file, update payload, bin (when referring to the application image as a whole)

**OTA slot**:
One of the flash app partitions that can hold a firmware image, written only while inactive so the running image stays intact.
_Avoid_: partition (when specifically referring to the OTA update target), slot pair

**otadata**:
The small metadata region that records which OTA slot the bootloader should boot and its validation state (including pending-verify rollback).
_Avoid_: OTA config, boot flags

**OTA applier**:
The platform-specific `hal::OtaHal` implementation that streams a firmware image into the inactive OTA slot, validates it and confirms a boot.
_Avoid_: OTA service, updater (for the platform HAL implementation specifically)

**Build identity**:
The version string that identifies the exact firmware build, formed from the base version and the git hash embedded at build time.
_Avoid_: version hash, firmware tag
