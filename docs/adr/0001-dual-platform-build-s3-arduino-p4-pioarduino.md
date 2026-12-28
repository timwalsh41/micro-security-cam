# Dual-platform build: official espressif32 for S3, pioarduino fork for P4

The firmware builds for two hardware platforms from one codebase. The Seeed XIAO ESP32S3 target stays on the official `espressif32 @ 7.0.1` platform (Arduino framework), which is the proven-good stack and does not support the ESP32-P4. The Waveshare ESP32-P4 target uses the community-maintained `pioarduino/platform-espressif32` fork, since PlatformIO's official platform has no ESP32-P4 support. Both platform pins live in `platformio.ini` as separate environments so either target can be built independently.

## Considered Options

- Official `espressif32` only — rejected: no P4 support, would require leaving PlatformIO
- Single platform source for both targets — rejected: migrating S3 off the pinned proven stack risks regressions on the shipping platform
- Separate repository/branch per platform — rejected: splits shared service logic, doubles maintenance

## Consequences

- The project depends on a community fork for the P4 target; fork release channels move fast, so the P4 platform pin must be pinned to a specific release
- The S3 framework decision (stay on Arduino vs migrate to ESP-IDF) is deliberately deferred until after P4 bring-up
