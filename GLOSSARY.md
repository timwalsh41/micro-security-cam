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
