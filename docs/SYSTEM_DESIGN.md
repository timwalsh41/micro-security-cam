# System Design

This document describes the architecture and key components of the ESP32 Photo Camera project.

## Overview

This project is a still photo and video camera built on the **Seeed XIAO ESP32S3 Sense** platform, which includes an onboard OV2640 camera and MicroSD card slot. The firmware captures JPEG images at a configurable interval and records MJPEG video in AVI containers to the SD card — optionally with PCM audio from the onboard PDM microphone in a dual-stream AVI — while an LED provides visual status feedback.

The design follows a layered architecture that separates hardware access from application logic, enabling thorough unit testing on a native host machine without any hardware dependencies.

## Architecture

```
┌─────────────────────────────────────────────────────────────┐
│                Application (CameraRunner)                   │
│  CameraRunner singleton: owns all objects, drives           │
│  setup() / loop(). main.cpp is trivial: delegates to        │
│  CameraRunner::init() and CameraRunner::loop()              │
└─────────────────────────────────────────────────────────────┘
                         │
                         ▼
┌─────────────────────────────────────────────────────────────┐
│              Orchestration / Command Layer                  │
│  SystemOrchestrator   (top-level coordinator)               │
│  CommandHandler       (protocol-agnostic dispatch)          │
│  WebCommandTransport  (HTTP → CommandHandler bridge)        │
│  SerialCommandTransport (UART → CommandHandler bridge)      │
└─────────────────────────────────────────────────────────────┘
                         │
                         ▼
┌─────────────────────────────────────────────────────────────┐
│                Service / Controller Layer                   │
│  CameraController    VideoController   LedStateMachine      │
│  SdController   AviClipSession     StreamService            │
│  MicService          ITimeService        LoggingService     │
│  TimeSyncService     ConfigService       IniParser          │
│  WifiService         WebServerService    FileService        │
└─────────────────────────────────────────────────────────────┘
                         │
                         ▼
┌─────────────────────────────────────────────────────────────┐
│                Hardware Abstraction Layer (HAL)             │
│  CameraHal       SdCardHal      ILogBackend                 │
│  GpioHal         TimeHal        SntpHal    WifiHal          │
│  MicHal          WebServerHal   SerialHal                   │
│  StreamFrameChannel                                         │
│  IHardwarePeripheralManager  (shared pin arbitration)       │
└─────────────────────────────────────────────────────────────┘
                         │
                         ▼
┌─────────────────────────────────────────────────────────────┐
│              Arduino Libraries & ESP32 Hardware             │
│  esp_camera   SD_MMC.h   GPIO   Serial   WiFi   WebServer   │
└─────────────────────────────────────────────────────────────┘
```

### FreeRTOS Tasks

The ESP32-S3 is a dual-core device (PRO_CPU = core 0, APP_CPU = core 1). The firmware runs several FreeRTOS tasks, each pinned to a specific core. Arduino's `setup()`/`loop()` run on core 1; the capture task is pinned to core 0 to keep core 1 free for WiFi, the web server, and LED management.

| Task | Created By | Layer | Core | Stack (bytes) | Priority | Scope / Responsibility |
|------|-----------|-------|------|---------------|----------|------------------------|
| `loopTask` | Arduino framework | Arduino framework | 1 | framework-managed | framework-managed | Runs `setup()` then `loop()`. `loop()` ticks the `CommandHandler` (polls serial/web transports), the `SystemOrchestrator`, and the `LedStateMachine`, emits the periodic heartbeat log, and ticks the `MultiLogBackend` so buffered backends (e.g. `SdLogWriter`) flush. |
| `capture` | `CaptureSchedulerEsp32::start()` | Application | 0 | 4096 | `configMAX_PRIORITIES - 1` | FreeRTOS capture task — the sole executor of capture-pipeline state. Blocks on a task notification from the timer ISR, then invokes `VideoController::capture_and_dispatch_frame()`, which first executes queued pipeline commands (start/stop of recording and streaming, consumer registration) against executor-owned state, drains audio from the PSRAM ring buffer (when audio is enabled), then captures a frame and dispatches it to registered consumers. Exits (and signals an exit semaphore) when `stop()` is requested. |
| `mic_task` | `MicService::start()` | Application | 1 | 4096 | `configMAX_PRIORITIES - 1` | FreeRTOS mic task — reads I2S PDM samples into a PSRAM ring buffer. Runs continuously while recording is active. The capture task drains audio from the ring buffer at frame activation boundaries and writes audio chunks to the AVI file. The mic task never writes to SD — the capture task is the sole SD writer. |
| `async_tcp` | `AsyncTCP` library | Arduino framework | 1 | library-managed | library-managed | AsyncTCP event loop task that services TCP connections for the `ESPAsyncWebServer`. |
| `wifi` | ESP-IDF | ESP-IDF framework | 0 | ESP-IDF-managed | ESP-IDF-managed | ESP-IDF WiFi driver task handling the WiFi MAC/PHY event loop. |
| `ipc0` / `ipc1` | ESP-IDF | ESP-IDF framework | 0 / 1 | ESP-IDF-managed | ESP-IDF-managed | ESP-IDF inter-processor call tasks used for cross-core function calls (e.g. cache flush, flash operations). |
| `Tmr Svc` | FreeRTOS | ESP-IDF framework | 1 | ESP-IDF-managed | ESP-IDF-managed | FreeRTOS software timer service task. |
| `esp_timer` | ESP-IDF | ESP-IDF framework | 0 | ESP-IDF-managed | ESP-IDF-managed | ESP-IDF high-resolution timer task that dispatches software timer callbacks. |

### Key Design Principles

- **Dependency Injection**: All service-layer classes accept HAL interfaces through constructor parameters, making them decoupled from any specific hardware implementation.
- **Single Responsibility**: Each class owns exactly one concern — the LED state machine handles only LED timing, the SD write controller handles only the chip select (CS) protocol, etc.
- **Tick-Driven State Machines**: Most service controls are implemented as non-blocking state machines advanced by periodic `tick()` calls from the main loop or higher level services. `VideoController` is an exception — it uses a FreeRTOS task driven by a hardware timer ISR for frame capture, decoupling it from the main loop tick.
- **Testability via Abstractions**: Abstract HAL interfaces allow full unit testing of service-layer logic on a native host (macOS/Linux) using mock implementations, with no ESP32 hardware required.

### Class Diagrams

The firmware is split into four class diagrams, one per architectural layer. Classes that a layer depends on but does not own (e.g. HAL interfaces used by services) appear in the dependent layer's diagram as reduced "external" stubs, marked with their home diagram. A few modules are intentionally **not** modeled as classes because they are not class-based: `hal/gpio_hal.h` and `hal/time_hal.h` expose free functions in namespace `hal` (`set_pin_as_output()`, `digital_write()`, `get_millis()`, `delay_ms()`/`delay_us()` plus the `millis_t` alias), `web_auth_util.h` provides the free function `check_basic_auth()` used by both `WebServerService` and `WebCommandTransport`, `log_level_parser.h` provides the free function `log_level::parse()` mapping a configured severity name to a `LogLevel` (used by the composition root when wiring a log sink from configuration), and `main.cpp` is a trivial composition root that delegates to `CameraRunner`. `CameraRunner` (defined in `src/camera_runner.cpp`) owns all application objects as private members of its singleton and drives the setup/loop lifecycle, while `main.cpp` just calls `CameraRunner::init()` and `CameraRunner::loop()`. The `lib/` directory currently contains only a `README` and no production code.

#### 1. Hardware Abstraction Layer (`include/hal/`, `src/hal/`)

```mermaid
---
title: "HAL - Interfaces & ESP32 Implementations"
---
classDiagram
    namespace HAL_IF["HAL interfaces"] {
        class CameraHal <<interface>> {
            +init(config : CameraConfig) : CameraInitResult
            +deinit()
            +capture() : CameraFrame
            +release()
            +is_initialized() : bool
            +get_capabilities() : CameraCapabilities
        }
        class SdCardHal <<interface>> {
            +init() : SdInitResult
            +open(path : const char*, mode : FileOpenMode) : bool
            +write(data : const uint8_t*, len : size_t) : bool
            +read(buffer : uint8_t*, len : size_t) : size_t
            +seek(pos : uint32_t) : bool
            +create_dir(path : const char*) : bool
            +exists(path : const char*) : bool
            +remove(path : const char*) : bool
            +list_dir(dir_path : const char*, callback : DirEntryCallback) : bool
            +file_size(path : const char*) : size_t
            +free_bytes() : uint64_t
            +total_bytes() : uint64_t
            +close()
            +is_initialized() : bool
        }
        class NvsHal <<interface>> {
            +begin(namespace_name : const char*) : bool
            +read_blob(key, buffer, buffer_size) : size_t
            +write_blob(key, data, len) : bool
            +erase_key(key) : bool
        }
        class SerialHal <<interface>> {
            +available() : int
            +read() : int
            +write(data : const uint8_t*, len : size_t) : size_t
            +flush()
        }
        class TimerHal <<interface>> {
            +init(interval_us : uint32_t, isr)
            +set_frequency(interval_us : uint32_t)
            +start()
            +stop()
        }
        class WifiHal <<interface>> {
            +mode(sta : bool, ap : bool)
            +begin_sta(ssid, password)
            +begin_ap(ssid, password)
            +status() : WifiStatus
            +local_ip() : const char*
            +config_static(ip, gateway, subnet) : bool
            +disconnect()
            +is_connected() : bool
        }
        class WebServerHal <<interface>> {
            +init(port : uint16_t) : bool
            +on(uri, method, handler)
            +stop()
        }
        class MicHal <<interface>> {
            +init(config : MicConfig) : MicInitResult
            +start()
            +stop()
            +deinit()
            +read_samples(buffer, count) : size_t
            +is_initialized() : bool
        }
        class IRequestRef <<interface>> {
            +uri() : const char*
            +method() : HttpMethod
            +arg(name) : const char*
            +form_value(name) : const char*
            +form_value_truncated(name) : bool
            +header(name) : const char*
            +auth_header() : const char*
            +send(code, content_type, content)
            +send_stream_response(channel, boundary, on_end) : bool
            +send_data_response(content_type, total_len, filler, filename = nullptr) : bool
        }
        class StreamFrameChannel {
            +push_part(data, len) : bool
            +pull(out, max_len) : size_t
            +close()
        }
        class ILogBackend <<interface>> {
            +write(level : LogLevel, line : const char*)
            +tick()
        }
        class IHardwarePeripheralManager <<interface>> {
            +cs_signal(signal : SdSignal)
            +update_led(led_on : bool)
            +read_temperature() : float
            +setup_shared_pin()
        }
        class OtaHal <<interface>> {
            +capabilities(capabilities_out : OtaCapabilities&) : bool
            +begin(image_size : size_t) : bool
            +write_chunk(data : const uint8_t*, len : size_t) : bool
            +finish() : bool
            +abort() : bool
            +confirm_boot() : bool
        }
    }
    namespace HAL_IMPL["ESP32 implementations"] {
        class CameraHalImpl {
            -m_initialized : bool
            -m_frame_acquired : bool
            -m_fb : camera_fb_t*
        }
        class SdCardHalImpl {
            -m_cs_pin : uint8_t
            -m_file_open : bool
        }
        class SerialHalImpl {
            -m_write_mutex : SemaphoreHandle_t
            write() serialised via mutex
        }
        class NvsHalImpl {
            -m_prefs : Preferences
            -m_open : bool
        }
        class TimerHalImpl {
            ESP-IDF timer_group ISR timer
        }
        class MicHalImpl {
            -m_initialized : bool
        }
        class WifiHalImpl {
            -m_connected : bool
            -m_ip_buffer : char[16]
        }
        class WebServerHalImpl {
            -m_server : AsyncWebServer*
        }
        class AsyncRequestRef {
            -m_request : AsyncWebServerRequest*
            -m_arg_store : RequestArgStore
        }
        class RequestArgStore {
            -m_entries : unique_ptr<Entry>[]
            +put(name, value) : const char*
            +get(name) : const char*
        }
        class AsyncWebServerResponse {
            ESPAsyncWebServer base response
        }
        class AsyncJpegStreamResponse {
            -m_channel : shared_ptr<StreamFrameChannel>
            +_fillBuffer(buf, maxLen) : size_t
        }
        class SerialLogBackend {
            -m_serial : SerialHal&
        }
        class SdLogWriter {
            -m_sd_controller : SdController&
            -m_time : ITimeService&
            -m_min_level : LogLevel
            -m_retention_days : uint8_t
            -m_buffer : char[4096]
            -m_buffer_pos : size_t
            -m_buffer_mutex : std::mutex
            -m_current_date : char[9]
            +write(level, line)
            +tick()
            +current_log_path() : const char*
            +current_date() : const char*
        }
        class MultiLogBackend {
            -m_backends : ILogBackend*[4]
            -m_min_levels : LogLevel[4]
            -m_backend_count : size_t
            -m_registry_mutex : std::mutex
            +add_backend(backend, min_level) : bool
            +write(level, line)
            +tick()
            +backend_count() : size_t
        }
        class HardwarePeripheralManagerImpl {
            -m_sd_active_mutex : SemaphoreHandle_t
        }
        class OtaHalImpl {
            -m_handle : esp_ota_handle_t
            -m_in_progress : bool
            -m_declared_size : size_t
            -m_written : size_t
            -m_target_partition : const esp_partition_t*
            -m_expected_chip_id : esp_chip_id_t
            -m_header : esp_image_header_t
            -m_header_bytes : size_t
        }
    }
    namespace HAL_VALUE["HAL value types"] {
        class CameraFrame <<struct>> {
            +data : const uint8_t*
            +len : size_t
        }
        class CameraCapabilities <<struct>> {
            +max_framesize : FrameSize
            +min_jpeg_quality : uint8_t
            +max_fb_count : uint8_t
            +max_width : uint16_t
            +max_height : uint16_t
        }
        class CameraConfig <<struct>> {
            +jpeg_quality : uint8_t
            +frame_size : FrameSize
            +fb_count : uint8_t
            +grab_mode : uint8_t
            +rotation : uint16_t
        }
        class FrameSize <<enumeration>> {
            QQVGA
            QVGA
            VGA
            SVGA
            XGA
            HD
            UXGA
        }
        class OtaCapabilities <<struct>> {
            +max_image_size : size_t
            +supports_rollback : bool
        }
    }
    CameraHalImpl --|> CameraHal
    SdCardHalImpl --|> SdCardHal
    SerialHalImpl --|> SerialHal
    TimerHalImpl --|> TimerHal
    WifiHalImpl --|> WifiHal
    WebServerHalImpl --|> WebServerHal
    AsyncRequestRef ..|> IRequestRef
    AsyncJpegStreamResponse --|> AsyncWebServerResponse
    SerialLogBackend --|> ILogBackend
    SdLogWriter --|> ILogBackend
    MultiLogBackend --|> ILogBackend
    HardwarePeripheralManagerImpl --|> IHardwarePeripheralManager
    OtaHalImpl --|> OtaHal
    SerialLogBackend -- SerialHal : writes log lines
    SdLogWriter -- SdController : buffered SD writes
    SdLogWriter -- ITimeService : day rotation timestamps
    MultiLogBackend -- ILogBackend : fans out to
    WebServerHalImpl -- AsyncRequestRef : creates per request
    IRequestRef -- StreamFrameChannel : send_stream_response()
    AsyncJpegStreamResponse -- StreamFrameChannel : pulls parts
```

Note: `hal/gpio_hal.h` and `hal/time_hal.h` are free-function modules within namespace `hal` (`set_pin_as_output()`, `digital_write()`, `get_millis()`, `delay_ms()`/`delay_us()`) and are therefore not shown as classes.

#### 2. Service Layer

```mermaid
---
title: "Service Layer - Time, Logging, LED, SD, Streaming, Config, WiFi, Web"
---
classDiagram
    namespace Services["Services"] {
        class ITimeService <<interface>> {
            +now() : millis_t
            +delay_ms(ms)
            +delay_us(us)
            +set_unix_offset(unix_time, system_ms)
            +is_time_set() : bool
            +unix_now() : uint32_t
            +localtime() : std::tm
            +elapsed_ms(since, now) : millis_t$
        }
        class RealTimeService {
            -m_offset_pair : atomic<uint64_t>
            -m_time_set : atomic<bool>
        }
        class TimeSyncService {
            -m_mode : NtpMode
            -m_server : char[]
            -m_running : bool
            -m_manual_override : bool
            +start_auto_sync(mode, server)
            +tick()
            +sync_now() : bool
            +note_manual_time_set()
            +is_auto_sync_suppressed() : bool
        }
        class NtpMode <<hal>> {
            OFF
            STARTUP
            CONTINUOUS
        }
        class LogLevel <<hal>> {
            DEBUG
            INFO
            WARNING
            ERROR
        }
        class LoggingService {
            -m_backend : ILogBackend&
            -m_time : ITimeService&
            +log(level, subsystem, fmt)
            +debug(subsystem, fmt)
            +info(subsystem, fmt)
            +warn(subsystem, fmt)
            +error(subsystem, fmt)
        }
        class LedMode <<enumeration>> {
            OFF
            ON
            PULSE_ON
            BLINK
        }
        class LedStateMachine {
            -m_mode : LedMode
            -m_on_duration_ms : millis_t
            -m_off_duration_ms : millis_t
            +set_mode(mode, on_ms, off_ms)
            +tick() : bool
        }
        class SdSignal <<peripherals>> {
            IDLE
            CS_ACTIVE
            CS_INACTIVE
        }
        class SdController {
            -m_state : SdState
            -m_sd_hal : SdCardHal&
            -m_cs_signal_fn : CsSignalFn
            +tick() : SdSignal
            +start_write(path, data, len, mode)
            +start_read(path, buffer, buffer_size)
            +init_card() : SdInitResult
            +is_card_available() : bool
            +write_sync(path, data, len, mode) : bool
            +read_sync(path, buffer, size) : size_t
            +write_at_sync(path, offset, data, len) : bool
            +read_at_sync(path, offset, buffer, len) : size_t
            +size_sync(path) : size_t
            +free_bytes_sync() : uint64_t
            +total_bytes_sync() : uint64_t
            +create_dir_sync(path) : bool
            +exists_sync(path) : bool
            +remove_sync(path) : bool
            +list_dir_sync(dir_path, callback) : bool
        }
        class IStreamService <<interface>> {
            +deliver_frame(data : const uint8_t*, len : size_t)
            +stop_all_streams()
        }
        class StreamService {
            +MAX_STREAMS = 8
            -m_slots : StreamSlot[MAX_STREAMS]
            -m_max_streams : uint8_t
            +init(max_streams : uint8_t)
            +start_stream(channel : shared_ptr<StreamFrameChannel>) : int
            +stop_stream(slot : uint8_t)
            +stop_all_streams()
            +deliver_frame(data, len)
            +on_stream_ended(channel : StreamFrameChannel*)
            +active_slot_count() : uint8_t
        }
        class ConfigService {
            -m_logger : LoggingService&
            -m_config : ConfigData
            -m_mutex : std::mutex
            +load(data : const uint8_t*, length : size_t) : bool
            +overlay(data : const uint8_t*, length : size_t) : bool
            +config() : const ConfigData&
            +mutable_config() : ConfigData&
            +get_config_value(key, value_out, max_len) : bool
            +set_config_value(key, value) : bool
            +serialize(buffer, buffer_size) : size_t
            +load_nvs(nvs : NvsHal&) : bool
            +save_nvs(nvs : NvsHal&) : bool
            +load_sd(sd : SdController&) : bool
            +save_sd(sd : SdController&) : bool
        }
        class WifiService {
            -m_hal : WifiHal&
            -m_connected : bool
            +init(sta : WifiConfig, ap : ApConfig, timeout_secs : uint16_t)
            +is_connected() : bool
            +local_ip() : const char*
            -start_ap(ap : ApConfig)
        }
        class WebServerService {
            -m_hal : WebServerHal&
            -m_password : char[]
            +init(config : WebConfig)
            -handle_index(request : IRequestRef&)
            -check_auth(request : IRequestRef&) : bool
        }
        class FileService {
            -m_sd : SdController&
            -m_cmd_handler : CommandHandler&
            -m_log : LoggingService&
            -m_active_clip : function
            -m_password : char[]
            +PAGE_SIZE = 12
            +LOG_TAIL_MAX_BYTES = 16384
            +DOWNLOAD_CHUNK_SIZE = 4096
            +init(web : WebServerHal&, password)
            +set_active_clip_provider(provider)
            +handle_list_files(payload, len, response, responseLen)
            -handle_files_request(request)
            -handle_download_request(request)
            -handle_logs_request(request)
            -handle_log_request(request)
            +is_valid_path(path) : bool$
            +is_allowed_listing_dir(dir) : bool$
            +is_allowed_download_path(path) : bool$
            +derive_download_filename(path, out, out_size)$
            +build_listing_json(dir, start, buf, max_len) : size_t
            -check_auth(request) : bool
        }
        class OtaState <<enumeration>> {
            IDLE
            UPLOADING
            APPLYING
            ERROR
        }
        class OtaService {
            +IDLE_TIMEOUT_MS = 30000
            -m_ota : hal::OtaHal&
            -m_restart : hal::RestartHal&
            -m_time : ITimeService&
            -m_log : LoggingService&
            -m_quiesce : QuiesceCallback
            -m_password : char[]
            -m_state : OtaState
            -m_declared_size : size_t
            -m_received_bytes : size_t
            +register_firmware_route(web, password)
            +set_quiesce_callback(callback)
            +is_busy() : bool
            +ota_status() : const char*
            +tick()
            +confirm_boot() : bool
            +handle_firmware_request(request)
            +handle_body_chunk(data, len, index, total) : bool
            +on_disconnect()
        }
    }
    namespace ExtHal["External (see Diagram 1 - HAL)"] {
        class ILogBackend <<interface>>
        class SdCardHal <<interface>>
        class NvsHal <<interface>>
        class WifiHal <<interface>>
        class WebServerHal <<interface>>
        class SntpHal <<interface>>
        class OtaHal <<interface>>
        class RestartHal <<interface>>
        class IRequestRef <<interface>>
        class StreamFrameChannel
    }
    namespace ExtOrch["External (see Diagram 3 - Orchestration)"] {
        class CommandHandler
    }
    namespace ExtUtil["External (see Diagram 4 - Utilities)"] {
        class ConfigData
        class IniParser
    }
    RealTimeService --|> ITimeService
    StreamService --|> IStreamService
    LoggingService --> ILogBackend : formats lines
    LoggingService --> ITimeService : timestamps
    LoggingService ..> LogLevel
    LedStateMachine --> ITimeService : elapsed time
    LedStateMachine ..> LedMode
    SdController --> SdCardHal : file I/O
    SdController --> ITimeService : CS timing
    SdController ..> SdSignal : tick() output
    StreamService *-- "0..8" StreamFrameChannel : stream slots
    StreamService --> LoggingService : diagnostics
    ConfigService --> LoggingService : diagnostics
    ConfigService *-- "1" ConfigData : owns
    ConfigService ..> IniParser : load()/overlay() parse via IniParser
    ConfigService ..> NvsHal : load_nvs()/save_nvs()
    ConfigService ..> SdController : load_sd()/save_sd()
    WifiService --> WifiHal : connection
    WifiService --> ITimeService : timeouts
    WifiService --> LoggingService : diagnostics
    TimeSyncService --> SntpHal : consumes sync events
    TimeSyncService --> ITimeService : set_unix_offset()
    TimeSyncService --> LoggingService : diagnostics
    TimeSyncService ..> NtpMode
    WebServerService --> WebServerHal : registers GET /
    WebServerService --> LoggingService : diagnostics
    WebServerService ..> IRequestRef : handle_index()
    FileService --> SdController_ext : listing / download / log-tail reads
    FileService --> CommandHandler : registers LIST_FILES (0x40)
    FileService ..> IRequestRef : /files, /download, /logs, /log handlers
    FileService --> LoggingService : diagnostics
    OtaService --> OtaHal : applies images
    OtaService --> RestartHal : deferred restart
    OtaService --> ITimeService : idle timeout
    OtaService --> LoggingService : diagnostics
    OtaService ..> OtaState
    OtaService ..> IRequestRef : /firmware handler
```

#### 3. Orchestration & Command Layer

```mermaid
---
title: "Orchestration & Command Layer - Orchestrator, Controllers, Dispatch"
---
classDiagram
    namespace CmdDispatch["Command dispatch framework"] {
        class CommandCode <<enumeration>> {
            GET_STATUS = 0x01
            START_RECORDING = 0x10
            STOP_RECORDING = 0x11
            TAKE_PHOTO = 0x12
            START_STREAM = 0x13
            STOP_STREAM = 0x14
            LIST_STREAMS = 0x15
            SET_CONFIG = 0x20
            GET_CONFIG = 0x21
            GET_CONFIG_VALUE = 0x22
            SET_CONFIG_VALUE = 0x23
            SET_TIME = 0x30
            LIST_FILES = 0x40
            GET_VERSION = 0x50
            REBOOT = 0x51
        }
        class CommandResult <<enumeration>> {
            SUCCESS = 0x00
            UNRECOGNIZED = 0x01
            INVALID_ARGS = 0x02
            INVALID_STATE = 0x03
            SD_UNAVAILABLE = 0x04
            UNAUTHORIZED = 0x05
            INTERNAL_ERROR = 0xFF
        }
        class ICommandTransport <<interface>> {
            +has_request() : bool
            +read_request(code, payload, payload_len)
            +send_response(result, data, len)
        }
        class WebCommandTransport {
            -m_web : WebServerHal&
            -m_handler : CommandHandler&
            -m_password : char[]
            +register_routes(password : const char*)
            -check_auth(request : IRequestRef&) : bool
            -map_cmd_string(cmd : const char*) : CommandCode
            -dispatch_and_respond(request, code)
            -handle_status(request : IRequestRef&)
            -handle_control(request : IRequestRef&)
        }
        class SerialCommandTransport {
            +LINE_BUFFER_SIZE = 128
            -m_serial : SerialHal&
            -m_line_buffer : char[128]
            -m_request_ready : bool
            -m_echo_enabled : bool
            +set_echo_enabled(enabled : bool)
            -echo_line()
            -parse_command(cmd, args, code, payload, payload_len) : bool
        }
        class CommandHandler {
            +MAX_RESPONSE_SIZE = 1280
            -m_log : LoggingService&
            -m_handlers : HandlerEntry[16]
            -m_transports : ICommandTransport*[4]
            +register_handler(code, handler)
            +add_transport(transport : ICommandTransport&)
            +tick()
            +dispatch(code, payload, len, response, responseLen) : CommandResult
        }
    }
    namespace Controllers["Controllers"] {
        class CameraController {
            -m_hal : CameraHal&
            -m_config : CameraConfig
            -m_initialized : bool
            -m_frame_acquired : bool
            -m_current_frame : CameraFrame
            -m_actual_params : ResolvedCameraParams
            +init() : CameraInitResult
            +init(params : ResolvedCameraParams) : CameraInitResult
            +deinit()
            +capture_frame() : CameraCaptureResult
            +get_frame() : CameraFrame
            +release_frame()
            +get_params() : const ResolvedCameraParams&
        }
        class VideoController {
            -m_slots : ConsumerSlot[3]
            -m_record_sink : RecordSink
            -m_stream_sink : StreamSink
            -m_clip_session : AviClipSession
            -m_stream_service : IStreamService*
            -m_requests : PipelineRequest[8]
            -m_executor_active : atomic<bool>
            -m_pipeline_drained : atomic<bool>
            -m_config : VideoConfig
            -m_width : uint16_t
            -m_height : uint16_t
            -m_mic : MicService*
            -m_audio_buffer : vector<int16_t>
            -m_audio_chunk_size : size_t
            +init(config : VideoConfig, width, height) : bool
            +set_mic_service(mic : MicService*)
            +start_recording() : bool
            +stop_recording()
            +capture_photo(path : const char*) : bool
            +make_unique_path(base_path, out, out_size) : bool
            +start_streaming() : bool
            +stop_streaming()
            +set_stream_service(stream_service)
            +register_frame_consumer(consumer) : int
            +unregister_frame_consumer(id)
            +is_recording() : bool
            +is_streaming() : bool
            +is_capture_active() : bool
            -capture_and_dispatch_frame()
            -drain_audio_to_clip()
            -handle_clip_closure()
            -process_requests() / execute_request()
            -executor_take_photo(path)
            -finish_command()
            -ensure_loop_running() : bool
        }
        class AviClipSession {
            -m_avi_writer : AviWriter
            -m_close_requested : atomic<bool>
            -m_close_pending : bool
            -m_frames_recorded : atomic<uint32_t>
            -m_audio_samples_recorded : atomic<uint32_t>
            -m_file_size : atomic<uint32_t>
            -m_file_path : char[64]
            -m_clip_path : char[64]
            +open() : bool
            +close()
            +append_frame(data, len)
            +append_audio_chunk(data, len)
            +request_close() / consume_close_request() : bool
            +is_open() / close_pending() : bool
            +frames_recorded() / file_size() : uint32_t
            +audio_samples_recorded() : uint32_t
            +is_audio_enabled() : bool
        }
        class AviWriter {
            -m_header : vector<uint8_t>
            -m_frame_chunk : vector<uint8_t>
            -m_index_entries : vector<IndexEntry>
            +open(path, fps, width, height) : bool
            +write_frame(jpeg_data, jpeg_len) : bool
            +close() : bool
            +header() : AviBytes
            +last_frame_chunk() : AviBytes
            +patched_header() : AviBytes
            +index() : AviBytes
            +open_audio(sample_rate, bits_per_sample, channels) : bool
            +write_audio_chunk(audio_data, audio_len) : bool
            +last_audio_chunk() : AviBytes
        }
        class MicService {
            -m_hal : MicHal&
            -m_log : LoggingService&
            -m_config : ConfigService&
            -m_ring_buffer : int16_t*
            -m_write_idx : atomic<size_t>
            -m_read_idx : atomic<size_t>
            -m_capturing : volatile bool
            -m_task_handle : void*
            +init() : bool
            +start() : bool
            +stop() : bool
            +deinit()
            +get_audio_chunk(buffer, max_samples) : size_t
            +available_samples() : size_t
            +generate_wav_header(header, header_size, data_size) : bool
            +sample_rate() : uint32_t
            +is_capturing() : bool
            +mic_loop()
        }
        class ICaptureScheduler <<interface>> {
            +start(interval_ms, frame_callback) : bool
            +stop()
            +on_frame_capture()
        }
        class CaptureSchedulerEsp32 {
            -m_timer : TimerHal&
            -m_task : atomic<TaskHandle_t>
            -m_stop_requested : atomic<bool>
            -m_exit_sem : SemaphoreHandle_t
        }
    }
    class SystemOrchestrator {
        -m_video : VideoController&
        -m_camera : CameraController&
        -m_cmd_handler : CommandHandler&
        -m_streams : StreamService&
        -m_stream_password : char[]
        -m_sd : SdController&
        -m_nvs : NvsHal&
        -m_restart : RestartHal&
        -m_hw_periph : IHardwarePeripheralManager&
        -m_wifi : WifiService&
        -m_sd_available : bool
        +init()
        +tick()
        +is_sd_available() : bool
        -register_commands()
        -register_stream_route()
        -handle_get_status()
        -handle_start_recording()
        -handle_stop_recording()
        -handle_take_photo()
        -handle_set_time()
        -handle_set_config()
        -handle_get_config()
        -handle_get_config_value()
        -handle_set_config_value()
        -handle_start_stream()
        -handle_stop_stream()
        -handle_list_streams()
        -handle_get_version()
        -handle_reboot()
        -handle_stream_request(request : IRequestRef&)
    }
    namespace ExtHal["External (see Diagram 1 - HAL)"] {
        class CameraHal <<interface>>
        class SerialHal <<interface>>
        class TimerHal <<interface>>
        class WebServerHal <<interface>>
        class NvsHal <<interface>>
        class RestartHal <<interface>>
        class IHardwarePeripheralManager <<interface>>
    }
    namespace ExtSvc["External (see Diagram 2 - Services)"] {
        class IStreamService <<interface>>
        class ConfigService
        class LoggingService
        class SdController
        class StreamService
        class ITimeService <<interface>>
        class TimeSyncService
        class WifiService
    }
    namespace ExtUtil["External (see Diagram 4 - Utilities)"] {
        class ResolvedCameraParams
    }
    WebCommandTransport --|> ICommandTransport
    SerialCommandTransport --|> ICommandTransport
    CaptureSchedulerEsp32 --|> ICaptureScheduler
    CommandHandler o--> "0..4" ICommandTransport : polled in tick()
    CommandHandler --> LoggingService : diagnostics
    CommandHandler ..> CommandCode
    CommandHandler ..> CommandResult
    WebCommandTransport --> WebServerHal : registers /status, /control
    WebCommandTransport --> CommandHandler : dispatch()
    SerialCommandTransport --> SerialHal : line protocol
    SerialCommandTransport --> ITimeService : echo timestamps
    SystemOrchestrator --> VideoController : record control
    SystemOrchestrator --> VideoController : photo capture
    SystemOrchestrator --> CommandHandler : register handlers
    SystemOrchestrator --> ConfigService : config access
    SystemOrchestrator --> SdController : SD availability + config save
    SystemOrchestrator --> NvsHal : config save
    SystemOrchestrator --> LoggingService : diagnostics
    SystemOrchestrator --> StreamService : stream control
    SystemOrchestrator --> ITimeService : time ops
    SystemOrchestrator --> TimeSyncService : set_time override + ntp_sync
    SystemOrchestrator --> WebServerHal : /stream route
    SystemOrchestrator --> RestartHal : deferred restart
    CameraController --> CameraHal : clamps against capabilities
    VideoController *-- "1" AviClipSession : owns
    AviClipSession *-- "1" AviWriter : owns
    VideoController --> CameraController : capture cycle
    VideoController --> SdController : sync writes
    VideoController --> LoggingService : diagnostics
    VideoController --> ITimeService : clip duration
    VideoController --> ICaptureScheduler : frame pacing
    VideoController --> MicService : audio drain (optional)
    VideoController --> "0..1" IStreamService : optional frame sink + viewer teardown
    VideoController --> StreamService : set_stream_service() wiring
    VideoController o--> "0..3" IFrameConsumer : consumer registry
    CaptureSchedulerEsp32 --> TimerHal : periodic ISR
```

Note: `VideoController` owns its `AviClipSession` (composition), which owns the `AviWriter`; `AviWriter` performs no I/O — formatted bytes flow through `SdController`.

#### 4. Utilities & Configuration Data

```mermaid
---
title: "Utilities & Configuration Data"
---
classDiagram
    namespace Utilities["Utilities"] {
        class IniParser <<utility>> {
            +defaults() : ConfigData$
            +parse(content, length) : ConfigData$
            +overlay(base, content, length) : ConfigData$
            +serialize(data, buffer, buffer_size) : size_t$
        }
        class TimeFormatter <<utility>> {
            +format_date(unix_seconds, out, size) : bool$
            +format_time(unix_seconds, out, size) : bool$
        }
        class PathUtils <<utility>> {
            +make_unique_path(base_path, exists, out, out_size) : bool$
            +extract_parent_dir(path, out, out_size) : bool$
        }
        class PlatformInitializer <<utility>> {
            +init()
            -suppress_esp_idf_logging()
        }
    }
    namespace ConfigDataNS["Configuration / camera data structures"] {
        class ConfigData <<struct>> {
            +wifi : WifiConfig
            +ap : ApConfig
            +web : WebConfig
            +camera : CameraConfig
            +video : VideoConfig
            +logging : LoggingConfig
            +time : TimeConfig
            nested structs hold fixed-size
            char arrays with typed defaults
        }
        class CameraImageConfig <<struct>> {
            +resolution : const char*
            +jpeg_quality : uint8_t
            +fb_count : uint8_t
        }
        class ResolvedCameraParams <<struct>> {
            +hal_config : CameraConfig
            +width : uint16_t
            +height : uint16_t
        }
    }
    IniParser ..> ConfigData : parse() / serialize()
    CameraImageConfig ..> ResolvedCameraParams : build_camera_config()<br/>(free function in camera_controller.h)
```

Notes: all four utility classes are static-only (no instance state). The free function `check_basic_auth(auth_header, password)` (`web_auth_util.h`) is shared by `WebServerService` and `WebCommandTransport` for HTTP Basic validation and is likewise not a class. `PlatformInitializer` is instantiated once by `CameraRunnerImpl` and called at the top of `setup()`.

---

## Hardware Abstraction Layer (HAL)

The HAL provides abstract interfaces that wrap Arduino/ESP32 hardware calls. Each interface has a concrete implementation for the ESP32 target and a mock implementation for native tests.

### HAL Interfaces

| Interface | File | Responsibility |
|-----------|------|----------------|
| `CameraHal` | `include/hal/camera_hal.h` | Camera initialization, frame capture/release, capabilities query. Returns `CameraInitResult`, `CameraFrame`. |
| `SdCardHal` | `include/hal/sd_card_hal.h` | SD card initialization, file open/write/read/close/seek, directory creation/existence checks, file removal, and directory listing. Returns `SdInitResult`. File operations contract: must only be called when CS is asserted. |
| `NvsHal` | `include/hal/nvs_hal.h` | Non-volatile key-value blob storage within a named namespace. Provides `begin(namespace)`, `read_blob(key, buf, size)`, `write_blob(key, data, len)`, and `erase_key(key)`. Used for config persistence. |
| `TimerHal` | `include/hal/timer_hal.h` | Hardware timer abstraction for periodic ISR callbacks. Provides `init(interval_us, isr)`, `set_frequency()`, `start()`, `stop()`. |

**`hal::FileOpenMode`** — file open modes supported by `SdCardHal::open()`:

| Mode | Semantics |
|------|-----------|
| `READ` | Open for reading; file must exist |
| `WRITE` | Open for writing; truncates existing content |
| `APPEND` | Open for writing; preserves existing content, writes at end |
| `READ_WRITE` | Open for reading/writing; preserves existing content, writes at seek position (maps to `"r+"` in `SdCardHalImpl`) |
| `GpioHal` | `include/hal/gpio_hal.h` | Thin forwarding wrappers for `pinMode()` and `digitalWrite()`. No logic — pure indirection. |
| `TimeHal` | `include/hal/time_hal.h` | Forwarding functions for Arduino `millis()`, `delay()`, and microsecond delays. Defines the `millis_t` type alias. |
| `SntpHal` | `include/hal/sntp_hal.h` | Platform SNTP (network time) client. `start(server)` begins polling an NTP server; each completed synchronization delivers one sync event consumed via `take_sync_event(epoch_out)`; `stop()` ends polling. |
| `MicHal` | `include/hal/mic_hal.h` | I2S PDM microphone initialization, capture start/stop, and sample read. Returns `MicInitResult` and takes a `MicConfig` (sample rate, bit depth, channels, DMA buffer layout, PDM pins). |
| `ILogBackend` | `include/hal/log_backend.h` | Abstract interface for log output destinations. Receives fully formatted log lines from `LoggingService`. |
| `SerialHal` | `include/hal/serial_hal.h` | UART serial port abstraction. Wraps the Arduino `HardwareSerial` interface (`available`, `read`, `write`, `flush`) behind a mockable interface. |
| `RestartHal` | `include/hal/restart_hal.h` | Deferred device restart. `schedule_restart(delay_ms)` arms a platform restart that fires after the given delay, so a request handler can deliver its response before the device goes down. |
| `OtaHal` | `include/hal/ota_hal.h` | Firmware image application behind a platform-neutral seam. `capabilities(caps)` reports the maximum image size and rollback support; `begin(image_size)`, `write_chunk(data, len)`, `finish()` and `abort()` stream and validate an update into the inactive slot; `confirm_boot()` confirms a pending-verify boot. Returns `OtaCapabilities`. |

### Concrete ESP32 Implementations

All concrete HAL implementations live in `src/hal/` and directly call Arduino/ESP32 library functions:

| Implementation | Wraps |
|---------------|-------|
| `CameraHalImpl` | `esp_camera_*` functions, `esp_camera_init()`, `esp_camera_fb_get()`/`esp_camera_fb_return()` |
| `SdCardHalImpl` | Arduino `SD` library (`SD.begin()`, `File` open/write/read/close/seek) |
| `NvsHalImpl` | ESP32 `Preferences` library (NVS) — `Preferences::begin()`, `getBytes()`, `putBytes()`, `remove()` |
| `SntpHalImpl` | lwIP/ESP-IDF SNTP client — `sntp_init()`/`sntp_stop()`, with the sync notification callback capturing each completed synchronization's Unix epoch for `take_sync_event()`. Supports a single client instance per process (the platform callback registration is global). |
| `RestartHalImpl` | ESP-IDF `esp_timer` one-shot timer calling `esp_restart()` from the timer task once the requested delay elapses |
| `OtaHalImpl` | ESP-IDF `esp_ota_*` APIs (`esp_ota_get_next_update_partition`, `esp_ota_begin`/`write`/`end`/`abort`, `esp_ota_set_boot_partition`, `esp_ota_mark_app_valid_cancel_rollback`); enforces declared size against the inactive slot, checks the image magic and chip ID on the incoming header, relies on `esp_ota_end()` for full header/segment/checksum/SHA-256 verification, and selects the new boot partition only after `finish()` succeeds |
| `TimerHalImpl` | ESP-IDF `timer_group` APIs — 1 MHz clock, ISR-based periodic callbacks. `init()` and `stop()` are the sole toggle points for the registered ISR callback: `init()` attaches it, `stop()` removes it (along with pausing the counter) so no delayed alarm dispatch can invoke the callback after stop returns. Removal is idempotent by design — an attach-state flag guards both removal sites (`stop()` and `init()`'s repeat-teardown), since the ESP-IDF v4.4.7 driver frees the interrupt handle in `timer_isr_callback_remove()` without nulling its internally stored handle, making a second unguarded remove a use-after-free. `init()` re-arms the callback on every call; the ESP-IDF v4.4.7 driver re-initializes an in-use timer in place rather than refusing `timer_init()`, so the repeat-teardown in `init()` is what keeps each start cycle clean. `set_frequency()` only retargets the alarm value and does not affect callback attachment: it requires a running timer (one whose `init()` has attached the callback and whose `stop()` has not detached it) — after `stop()`, a restart must go through `init()` before callbacks dispatch again. |
| `GpioHal` | Arduino `pinMode()`, `digitalWrite()` |
| `MicHalImpl` | ESP-IDF I2S driver — `i2s_driver_install()`, `i2s_set_pin()` (PDM RX mode), `i2s_read()`, `i2s_driver_uninstall()` |
| `SerialHalImpl` | Arduino `HardwareSerial` (`Serial`) — wraps `available`, `read`, `write`, `flush` behind the `SerialHal` interface. Serial port is initialised in the constructor. |
| `SerialLogBackend` | Injected `SerialHal&` — writes formatted log lines via the shared serial HAL. Serial port lifecycle managed externally by the composition root. |
| `PlatformInitializer` | `esp_log_level_set()`, `esp_log_set_vprintf()` — ESP-IDF BSP-level init, not Arduino. Called once at the top of `setup()`. |
| `HardwarePeripheralManagerImpl` | Two FreeRTOS mutexes: one for shared GPIO pin (LED/SD CS) arbitration, one serializing `temperatureRead()` across tasks (the sensor's read sequence is stateful and must not interleave); delegates to `hal::digital_write()` and `hal::set_pin_as_output()` from `gpio_hal.h`. |

**Camera rotation** — `hal::CameraConfig` carries a `rotation` field (`0` or `180` only; any other value is clamped to `0` by `CameraController` before reaching the HAL). After a successful `esp_camera_init()`, `CameraHalImpl::init()` applies `rotation == 180` by writing the sensor hmirror + vflip registers via `esp_camera_sensor_get()`. Applying inside `init()` (rather than once at boot) re-applies rotation automatically on every camera re-init, since sensor flip state resets to defaults on each `esp_camera_init()` cycle. 90/270 degrees are not supported; they would require a software JPEG decode/rotate/re-encode path (see the `msc-image-rotation-feasibility` report §3.2).

### WifiHal

**File**: `include/hal/wifi_hal.h`

Abstract interface for WiFi operations. Provides STA/AP mode selection, connection management, and status queries.

| Method | Purpose |
|--------|---------|
| `mode(sta, ap)` | Set WiFi mode (station, access point, or both) |
| `begin_sta(ssid, password)` | Connect to a WiFi network as a station |
| `begin_ap(ssid, password)` | Start an access point |
| `status()` | Return connection status as a `WifiStatus` enum (`CONNECTED`, `DISCONNECTED`, etc.) |
| `local_ip()` | Return the assigned IP address. The returned pointer targets per-call member storage: an address set by `begin_ap()` is kept, otherwise the live STA address is formatted into a separate buffer on every call (the underlying `WiFi.localIP().toString()` temporary must never escape) |
| `config_static(ip, gateway, subnet)` | Configure static IP addressing for STA before `begin_sta()`; returns `false` if addresses are invalid |
| `disconnect()` | Disconnect from the network |
| `is_connected()` | Return whether the device is connected |

**ESP32 Implementation**: `WifiHalImpl` (`src/hal/wifi_hal_impl.cpp`) wraps the Arduino `WiFi` library. Uses `IPAddress::fromString()` for address parsing and `WiFi.config()` to apply the static configuration. `local_ip()` copies the formatted address into stable member storage before returning it.

**Mock**: `MockWifiHal` (`test/mocks/native_mocks/mock_wifi_hal.h`) provides configurable return values (`begin_sta_result`, `status_result` of type `WifiStatus`, `connected_result`, `ip_buffer`, `config_static_result`) and call tracking (`begin_sta_call_count`, `begin_ap_call_count`, `config_static_call_count`, etc.).

### WebServerHal

**File**: `include/hal/web_server_hal.h`

Abstract interface for HTTP server operations. Uses an **async, callback-driven** model: route handlers are registered as `std::function` closures, and the underlying server calls them when a matching request arrives.

Each request is represented by a per-request `IRequestRef` object that provides accessors for URI, method, query args, headers, and an `auth_header()` convenience accessor. Responses are sent through the `IRequestRef` object using `send()`.

| Method | Purpose |
|--------|---------|
| `init(port)` | Start the HTTP server on the given port |
| `on(uri, method, handler)` | Register a route handler (`std::function<void(IRequestRef&)>`) |
| `stop()` | Stop the server |

**`IRequestRef`** per-request object:

| Method | Purpose |
|--------|---------|
| `uri()` | Get the request URI |
| `method()` | Get the request HTTP method |
| `arg(name)` | Get a query parameter value; successive calls return independent, stable values, so a handler can hold one parameter's value while reading another (key + value, dir + start) |
| `form_value(name)` | Get a parsed POST form parameter value (application/x-www-form-urlencoded); implementations may use a larger buffer than `arg()` (the `AsyncRequestRef` form buffer holds a full serialized configuration, 1280 bytes) |
| `form_value_truncated(name)` | Report whether the named POST form value exceeded the form buffer and was truncated in transit; callers must reject truncated values instead of applying cut-down content |
| `header(name)` | Get a request header value |
| `auth_header()` | Get the `Authorization` header |
| `content_length()` | Get the declared body length in bytes, or 0 when `Content-Length` is absent |
| `on_body(handler)` | Register `BodyHandler = std::function<bool(const uint8_t* data, size_t len, size_t index, size_t total)>` for raw (non-form) body chunks; `auth_header()` and `content_length()` remain available during delivery |
| `on_disconnect(handler)` | Register a callback fired when the client disconnects before final delivery, before per-request transport state is released |
| `send(code, type, content)` | Send a complete response (string body) |
| `send(code, type, data, len)` | Send a complete response (binary body) |
| `send_stream_response(channel, boundary, on_end)` | Attach a live multipart streaming response to the request: the transport writes the HTTP headers, pulls pre-formatted multipart parts from `channel` under framework flow control, and fires `on_end` when the response is destroyed (used by the `/stream` MJPEG endpoint) |
| `send_data_response(content_type, total_len, filler, filename = nullptr)` | Attach a pull-driven response with known length: the transport sends headers with the content type and total length, then pulls body chunks from `filler(buf, max_len, offset)` under framework flow control until `total_len` bytes have been produced (the filler returns 0 on error or completion). Each filler invocation must be a short self-contained operation — used by the `/download` and `/log` endpoints to issue one bounded, CS-arbitrated SD read per chunk. When `filename` is supplied, the response carries a `Content-Disposition: attachment; filename="<filename>"` header so the client saves the transfer under the file's real name |

**Body-streaming contract**: `WebServerHal::on()` keeps its signature and existing route handlers remain unchanged. For raw (non-form) bodies, the transport invokes the route handler once when headers are complete so the handler can register `on_body()` and `on_disconnect()` and use `auth_header()` and `content_length()` to reject unauthorized or oversized uploads before consuming chunks; it then delivers chunks in order with byte offset `index` and declared `total`, and invokes the route handler again for final delivery. Form-encoded POST bodies are parsed into `form_value()` as before. When `BodyHandler` returns false, the transport sends one error response (400 `{"error":"body rejected"}` if the handler did not already send one), ignores remaining chunks, and suppresses final delivery without aborting the TCP connection. A premature disconnect fires `on_disconnect()` and releases the per-request state. Idle/stall timing is owned by the route (e.g. `OtaService`), which uses `content_length()`, `index`/`total` and `on_disconnect()` to detect shortfalls. This is the contract the ESP-IDF `esp_http_server` implementation for the P4 platform (MSC-016) must satisfy.

**ESP32 Implementation**: `WebServerHalImpl` (`src/hal/web_server_hal_impl.cpp`) wraps `ESPAsyncWebServer` (`AsyncWebServer` library), instantiating the server via `new`. Registrations made before the server exists are buffered and attached to the route table before `begin()`, so the server never serves a request with a partial route table. Routes are registered with `on()`, `onBody` and `onDisconnect` callbacks; a heap-allocated `AsyncRequestRef` (wrapping `AsyncWebServerRequest*`) lives on `AsyncWebServerRequest::_tempObject` so header setup, body chunks, disconnect and final delivery share per-request state, and is destroyed and freed on final delivery or disconnect (clearing `_tempObject` to avoid a double free). `AsyncRequestRef` stores query parameters per name in a `RequestArgStore` (`include/hal/request_arg_store.h`, platform-agnostic and covered by native tests), so every pointer returned by `arg()` stays valid while further parameters are read; `form_value()` keeps its own separate scratch buffer for full-configuration payloads.

**Mock**: `MockWebServerHal` (`test/mocks/native_mocks/mock_web_server_hal.h`) captures route registrations with their `std::function` handlers and provides `simulate_request(uri, method)`, `simulate_body_request(uri, method, chunks)` and `MockRequestRef::simulate_disconnect()` to drive handlers with a configurable `MockRequestRef`.

### SerialHal

**File**: `include/hal/serial_hal.h`

Abstract interface for UART serial port operations. Provides byte-level I/O and buffer management.

| Method | Purpose |
|--------|---------|
| `available()` | Return the number of bytes in the receive buffer |
| `read()` | Read a single byte, or -1 if none available |
| `write(data, len)` | Write a buffer of bytes |
| `flush()` | Wait for the transmit buffer to empty |

**ESP32 Implementation**: `SerialHalImpl` (`src/hal/serial_hal_impl.cpp`) wraps the Arduino `HardwareSerial` (`Serial`) object, forwarding each method directly.

**Mock**: `MockSerialHal` (`test/mocks/native_mocks/mock_serial_hal.h`) provides configurable return values, simulated input injection (`inject_input()`, `inject_bytes()`), captured output inspection (`output_as_string()`), and call tracking (`flush_call_count`).

### Mock Implementations (Native Tests)

Mock HAL classes live in `test/mocks/native_mocks/` and provide configurable return values plus call tracking:

| Mock | Tracks | Configurable |
|------|--------|-------------|
| `MockCameraHal` | `init_call_count`, `capture_call_count`, `release_call_count`, `deinit_call_count` | `init_result`, `capture_result`, `initialized_state`, `capabilities` |
| `MockSdCardHal` | `init_call_count`, `open_call_count`, `write_call_count`, `close_call_count`, `seek_call_count`, `exists_call_count`, `remove_call_count`, `list_dir_call_count` | `init_result`, `open_result`, `write_result`, `seek_result`, `files` (in-memory file store with real open-mode semantics), `directories` (in-memory set of created directories), `file_content` (seed content) |
| `MockLogBackend` | `write_call_count`, `last_message`, `messages` (vector of all captured lines), `last_level`, `levels` (vector of all captured levels) | N/A — captures output for assertion |
| `MockSerialHal` | `flush_call_count`, `output_buffer` (captured writes) | `input_buffer` for simulated serial input |
| `MockMicHal` | `init_call_count`, `start_call_count`, `stop_call_count`, `deinit_call_count`, `read_samples_call_count` | `init_result`, `initialized_state`, `sample_data` (vector of PCM samples served sequentially by `read_samples()`), `samples_per_read` (chunk size per read; 0 = all at once), plus `fill_sample_data()` / `fill_incremental_sample_data()` helpers |
| `MockWebServerHal` | `init_call_count`, `stop_call_count`, `registered_routes` | `init_result`; `MockRequestRef` carries configurable request state (`request_uri`, args, headers, auth) and captures `responses` plus attached streaming responses (`stream_responses` with channel and end callback; `end_stream_response(i)` simulates the transport ending a response) |
| `MockHardwarePeripheralManager` | N/A | `temperature_c` returned by `read_temperature()`; pin/LED operations are no-ops |
| `MockOtaHal` | `capabilities_call_count`, `begin_call_count`, `write_chunk_call_count`, `finish_call_count`, `abort_call_count`, `confirm_boot_call_count`, `last_image_size`, `last_chunk_len`, `written_chunks`, `written_image` | `capabilities_result`, `capabilities_available`, `begin_result`, `write_chunk_result`, `finish_result`, `abort_result`, `confirm_boot_result`; `reset()` clears recorded calls and chunks |
| Mock Arduino | N/A | Stub `String`, `HardwareSerial`, `millis()`, `delay()` for native compilation |

---

## Service Layer Classes

### ITimeService

**File**: `include/time_service.h`

Abstract interface for time acquisition. Provides `now()` (current milliseconds), `delay_ms()`, and `delay_us()`, plus a static `elapsed_ms()` utility that correctly handles 32-bit millisecond rollover using unsigned arithmetic.

`RealTimeService` delegates to the `TimeHal` functions (`hal::get_millis()`, `hal::delay_ms()`). A mock implementation returns a programmable value for deterministic testing.

`RealTimeService` also tracks whether `set_unix_offset()` has been called via an atomic `m_time_set` flag. `is_time_set()` returns this flag, allowing callers to gate time-dependent operations (e.g. SD log writing) until the real-time clock has been set via the `set_time` command.

### TimeSyncService

**File**: `include/time_sync_service.h`

Network time synchronization over the injected `SntpHal`. Configured from the `[time]` section (`time.ntp_mode`: `off` | `startup` | `continuous`, default `off`; `time.ntp_server`, default `pool.ntp.org`). The composition root calls `start_auto_sync()` once after WiFi STA is up and `tick()` from the main loop.

- `off` — never auto-syncs; the clock stays unset until `set_time` (preserves the cold-boot SD-logging gate).
- `startup` — auto-syncs once; `tick()` stops the SNTP client after the first applied sync.
- `continuous` — auto-syncs and leaves the client running so the SNTP cadence delivers re-syncs, each applied by `tick()`.

Every applied sync (auto or commanded) routes through `ITimeService::set_unix_offset()`, the same path as the `set_time` command, so gates keyed on `is_time_set()` open identically. A manual `set_time` calls `note_manual_time_set()`, which suppresses auto syncs until reboot or an explicit `sync_now()` (the `ntp_sync` command) and stops a running client so a background re-sync cannot revert the user-set time. `sync_now()` restarts an already-running client so the sync happens immediately rather than on the SNTP cadence, then waits up to 5 s for a completed sync and reports the outcome; it works regardless of mode.

### LedStateMachine

**File**: `include/led_state_machine.h`

A pure state machine with no hardware side effects. Operates in four modes:

- **OFF** — LED permanently off.
- **ON** — LED permanently on.
- **PULSE_ON** — LED on for a fixed duration, then off.
- **BLINK** — LED alternates on/off at configurable intervals.

The `tick()` method advances the state machine and returns the desired LED state (`true` = on, `false` = off). Callers are responsible for applying the result to a GPIO pin. Uses an injected `ITimeService` for all timing, enabling deterministic testing with mock time.

### SdController

**File**: `include/sd_controller.h`

Manages the SD card I/O lifecycle with a chip-select (CS) timing protocol. Supports read, write, write-at-offset, file-existence checks, and directory creation operations. Owns a state machine that sequences CS assertion and de-assertion around file I/O:

```
IDLE → PRE_DEACTIVATE_CS → ACTIVATE_CS → IO_ACTIVE → END_IO → POST_DEACTIVATE_CS → IDLE
```

The `tick()` method returns an `SdSignal` (`IDLE`, `CS_ACTIVE`, or `CS_INACTIVE`) that describes what the shared pin should do. When `IDLE`, the caller may apply the LED's request. When `CS_ACTIVE` or `CS_INACTIVE`, the SD card's signal takes precedence.

The constructor accepts an optional `CsSignalFn` callback that drives the CS pin directly during synchronous I/O operations. When provided, the synchronous methods bypass the state machine and use the callback to assert/deassert CS.

`init_card()` caches the most recent `SdInitResult`; `is_card_available()` reports `true` only after a successful initialization, latching unavailability (missing card or init failure) until a subsequent successful `init_card()` call. `SystemOrchestrator::init()` uses this to latch degraded mode (see [SD-Optional Boot and Degraded Mode](#sd-optional-boot-and-degraded-mode)).

### Non-Blocking API

- `start_write(path, data, len)` — initiates a write operation.
- `start_read(path, buffer, buffer_size)` — initiates a read operation.
- `start_create_dir(path)` — initiates a directory creation.
- `is_idle()` — returns `true` when the state machine has returned to `IDLE`.
- `get_write_result()` / `get_read_result()` / `get_create_dir_result()` / `get_bytes_read()` — result accessors after the cycle completes.
- `init_card()` — delegates to `SdCardHal::init()`.

### Synchronous API

The synchronous methods are intended for use from FreeRTOS task context where blocking is acceptable:

- `write_sync(path, data, len, mode)` — asserts CS, opens file, writes, closes, deasserts CS.
- `read_sync(path, buffer, buffer_size)` — asserts CS, opens file, reads, closes, deasserts CS.
- `create_dir_sync(path)` — asserts CS, creates directory, deasserts CS.
- `exists_sync(path)` — asserts CS, checks whether the file exists, deasserts CS. All SD I/O goes through this controller so the shared CS/LED pin remains properly arbitrated.
- `write_at_sync(path, offset, data, len)` — asserts CS, opens file in `READ_WRITE` mode (preserves existing content), seeks to offset, writes, closes, deasserts CS. Used for overwriting the AVI header at position 0 after recording.
- `read_at_sync(path, offset, buffer, len)` — asserts CS, opens file in `READ` mode, seeks to offset, reads, closes, deasserts CS. Returns the number of bytes read (0 on failure, missing file, or EOF). Each call is one self-contained transaction, so serving a large file issues one call per chunk (e.g. per download buffer).
- `size_sync(path)` — asserts CS, stats the file, deasserts CS. Returns the file size in bytes, or 0 when the file does not exist or the path names a directory.
- `free_bytes_sync()` / `total_bytes_sync()` — assert CS, query card free space / total capacity, deasserts CS. Return 0 when unknown or unavailable.
- `remove_sync(path)` — asserts CS, removes the file, deasserts CS. Returns `true` when the file is removed or did not exist.
- `list_dir_sync(dir_path, callback)` — asserts CS, enumerates directory entries through the callback, deasserts CS. The callback receives each entry as `(name, size, is_dir)`; `size` is valid for files and 0 for directories. Used by log retention to find expired daily log files in a single directory scan, and by `FileService` for listings and status counts.

### TimeFormatter

**Files**: `include/time_formatter.h`, `src/time_formatter.cpp`

Static UTC date/time formatting helpers used by file-naming code (AVI clip paths, photo paths). Uses `gmtime_r()` so dates account for leap years and month lengths, with no timezone dependency (all times are UTC).

| Method | Purpose |
|--------|---------|
| `format_date(unix_seconds, out, size)` | Formats a Unix timestamp as `YYYYMMDD` (UTC) |
| `format_time(unix_seconds, out, size)` | Formats a Unix timestamp as `HHMMSS` (UTC) |

Safe to call from task context; not safe from ISR context (uses `gmtime_r`, which may take a lock in newlib).

### PathUtils

**Files**: `include/path_utils.h`, `src/path_utils.cpp`

Generates non-colliding file paths by appending serial suffixes (`_1`, `_2`, ...) before the file extension until a non-existent path is found, e.g. `photo.jpg` → `photo_1.jpg`. Decoupled from any specific storage layer via an injected `ExistsFn` callback.

| Method | Purpose |
|--------|---------|
| `make_unique_path(base_path, exists, out, out_size)` | Finds a non-existent path by appending serial suffixes; capped at `MAX_SUFFIX_ATTEMPTS` (100) |
| `extract_parent_dir(path, out, out_size)` | Copies everything up to (but not including) the last `/` into `out`; returns `false` for root-level or bare paths |

`VideoController::make_unique_path()` wraps this with an `exists_sync()` callback so photo paths never overwrite an existing file. `VideoController::capture_photo()` uses `extract_parent_dir()` to create the photo's parent directory before writing.

### StreamService

**Files**: `include/stream_service.h`, `src/stream_service.cpp`

#### Responsibility

Distributes captured JPEG frames to connected viewers as a `multipart/x-mixed-replace` MJPEG stream. Platform-agnostic: each viewer occupies one slot holding a `StreamFrameChannel`. `deliver_frame()` formats the complete multipart part (boundary header with `Content-Type: image/jpeg` and `Content-Length`, JPEG bytes, footer) and pushes it into the per-viewer channel; the transport response attached at connect time pulls the bytes from the channel as the client acknowledges data. Flow control and framing integrity are the transport framework's responsibility, so frame data is never truncated by a transport send-buffer limit.

The channel is a bounded single-part mailbox: a push while the previous part is still pending is dropped (live-preview semantics — the freshest frame matters, and producer latency stays flat). Pushes never block, so the frame producer always runs at capture cadence.

Slot bookkeeping is serialized by an internal slot mutex across task contexts: `start_stream()` binding and `on_stream_ended()` reclamation (transport task) versus `deliver_frame()` pushes and `stop_all_streams()` (frame producer / stop callers). `deliver_frame()` snapshots the active channels under the mutex and pushes outside it, so a slot can never be bound, freed, or reclaimed while the frame producer is iterating the registry, and a disconnecting viewer's slot cannot be reclaimed twice.

#### Interfaces

- `IStreamService` — minimal frame-sink interface consumed by `VideoController`. Declares `deliver_frame(data, len)` and `stop_all_streams()`, mirroring the `ICaptureScheduler` abstraction pattern so `VideoController` stays decoupled and natively testable.
- `StreamFrameChannel` (`include/stream_frame_channel.h`, `src/stream_frame_channel.cpp`) — per-viewer byte channel between the frame producer (`push_part()`) and the transport response (`pull()`). Thread-safe (one producer task, one consumer task); the consumer decides how many bytes to take per call.

#### API

| Method | Purpose |
|--------|---------|
| `init(max_streams)` | Sets the maximum concurrent stream slots (clamped to `MAX_STREAMS = 8`). |
| `start_stream(channel)` | Seeds a well-formed placeholder JPEG part as the first channel bytes and binds the channel to a free slot (`-1` if full or null). The HTTP 200 response headers are written by the transport response; the placeholder prime guarantees the channel holds bytes when the response attaches (keeping the transport's first head-plus-content write within its send-buffer reservation) and is a legal multipart part, so strict parsers accept the stream opening (a standalone empty opening boundary is what they reject). The first real multipart part delivered by `deliver_frame()` replaces the placeholder on screen per the channel's freshest-frame mailbox semantics. |
| `stop_stream(slot)` | Pushes the closing boundary (best effort — dropped when a frame part is still pending), marks the channel closed, and frees the slot. The transport response drains the pending bytes and completes. |
| `stop_all_streams()` | Stops every active stream via `stop_stream()`. Invoked by `VideoController` whenever streaming mode turns off and when the capture pipeline is torn down, so viewers never outlive frame delivery. During recording, the close is executed by the capture task at the next dispatch boundary so it cannot interleave with an in-flight `deliver_frame()`. |
| `deliver_frame(data, len)` | Formats a complete multipart JPEG part and pushes it into every active slot's channel (dropped for viewers still draining). |
| `on_stream_ended(channel)` | Frees the slot whose streaming response ended. Invoked via the end callback fired when the transport destroys the response — on client disconnect or after the response completes. Idempotent. |
| `active_slot_count()` | Returns the number of active viewers. |
| `total_frames_delivered()` | Returns the cumulative number of frames distributed to the preview stream since boot (counted once per frame regardless of viewer count). The web UI samples it across status polls to render the preview framerate. |

#### Ownership & Disconnect Handling

The slot and the transport response share the channel via `std::shared_ptr`. The transport response pulls from the channel and finishes when the channel is closed and drained or the client disconnects; the request/response lifecycle stays entirely inside the transport (its disconnect handler is never overwritten, so per-viewer transport objects cannot leak). When the transport destroys the response, its end callback fires exactly once and routes to `on_stream_ended()`, which reclaims the slot. `stop_stream()` frees the slot immediately and only ends the channel; the later end callback finds no matching slot and is a no-op.

#### Streaming Model

Streaming leverages the single capture loop owned by `VideoController`, where recording and streaming are independent frame-consumer subscriptions over one producer; see the [Consumer Registry](#consumer-registry-activity-model) section for the canonical model.

- **capture loop off (IDLE)** — no frames produced.
- **streaming only** — capture loop on at `[video]` FPS; frames delivered to streams only.
- **recording** — capture loop on; frames written to SD, **and** delivered to streams when streaming mode is active (`is_streaming()`).

The `/stream` endpoint requires streaming mode to be explicitly active (an explicit `START_STREAM`) before a viewer can connect. Viewers therefore exist only while streaming mode is active, which means they are closed whenever streaming turns off (`STOP_STREAM`), not only when the capture pipeline tears down. While recording keeps the capture loop running, the close is deferred to the next frame dispatch so it never races an in-flight delivery; it completes within one frame period.

### LoggingService

**File**: `include/logging_service.h`

Syslog-style structured logging with wall-clock time, uptime, subsystem name, and severity level. Output format:

```
[2024-01-15 14:30:00] [00001234] [CAMERA] [INFO ] Photo saved successfully
```

The wall-clock time is in UTC. The `LogLevel` enum is defined in the `hal` namespace (`hal::LogLevel`) for use by both `ILogBackend` implementations and the `LoggingService`. A backward-compatible `using LogLevel = hal::LogLevel` alias is provided.

Provides convenience methods (`debug()`, `info()`, `warn()`, `error()`) with printf-style variadic formatting. Delegates output to a pluggable `ILogBackend` with level-aware filtering.

### ILogBackend Interface

**File**: `include/hal/log_backend.h`

Abstract interface for log output destinations. The interface is level-aware: `write(hal::LogLevel level, const char* line)` receives both the severity level and the formatted log line. Backends filter by their configured minimum level. A `tick()` method with a default no-op implementation allows buffered backends to flush data periodically.

### MultiLogBackend

**Files**: `include/hal/multi_log_backend.h`, `src/hal/multi_log_backend.cpp`

Composite `ILogBackend` that fans out log lines to up to 4 child backends, each with its own minimum severity level. This enables independent verbosity control per sink (e.g., serial vs SD card). The `tick()` method propagates to all registered backends, allowing buffered backends to flush. The registry is mutex-protected so a backend can be attached at runtime (the composition root opens the `after_set_time` SD-logging gate from the main loop) while other tasks log; `write()` and `tick()` fan out from a snapshot taken under the lock, so a child backend's I/O never runs while the registry lock is held.

### SdLogWriter

**Files**: `include/hal/sd_log_writer.h`, `src/hal/sd_log_writer.cpp`

Buffered log writer for SD card storage. Implements `hal::ILogBackend` to receive formatted log lines, buffers them in internal DRAM (4 KB buffer), and flushes to SD card on `tick()`. Supports daily log file rotation at UTC midnight and configurable retention of old log files.

- **Log file location**: `/logs/YYYYMMDD.log` (dedicated directory, clean separation from media)
- **Line format**: Same as serial output: `[YYYY-MM-DD HH:MM:SS] [uptime] [subsystem] [LEVEL ] message`
- **Buffering**: Log lines are buffered in a 4 KB internal buffer. The buffer is flushed to SD when full or on each `tick()` call from the main loop.
- **Day rotation**: When the day changes (detected by comparing current UTC date with stored date), the buffer is flushed and a new log file is started.
- **Retention**: Old log files are deleted based on `sd_retention_days` config setting (default: 7 days). Deletion happens at day rollover. Files dated in 1970, which derive from an unset wall clock (boot period before `set_time`), are exempt from the retention pass and are never expired; clock-dated files are deleted per `sd_retention_days` as before.
- **Thread safety**: `write()` may be called from several task contexts while `tick()` flushes from the main loop; an internal mutex serializes the buffer and rotation state and is held across the buffered flush I/O. Nothing logs from inside an SD transaction, so this lock and the shared-pin CS mutex are always acquired in the same order.

**Memory overhead**: ~4 KB DRAM for the write buffer, plus ~100 bytes for object state.

### SerialLogBackend

**Files**: `include/hal/serial_log_backend.h`, `src/hal/serial_log_backend.cpp`

Concrete `ILogBackend` that writes log lines via a `SerialHal` interface. Lines are transmitted atomically (line + CRLF in a single UART write) to prevent interleaving with ESP-IDF UART0 writes from other cores.

### OtaService

**Files**: `include/ota_service.h`, `src/ota_service.cpp`

Owns the firmware upload state machine (`idle`, `uploading`, `applying`, `error`) and registers `POST /firmware`. Depends only on `hal::OtaHal &`, `hal::RestartHal &`, `ITimeService &` and `LoggingService &`. `register_firmware_route()` snapshots `web.password` at registration time and refuses uploads with `401` when no password is configured or Basic auth fails. The first body-chunk setup checks `content_length()` within `(0, hal::OtaCapabilities::max_image_size]` (`400` when absent/zero, `413` when above the limit), invokes an injected quiesce callback once before `OtaHal::begin()`, and streams chunks into `OtaHal::write_chunk()`. Final delivery verifies the exact received byte count, calls `OtaHal::finish()`, schedules a 500 ms deferred restart via `RestartHal::schedule_restart()` and returns `200` JSON with the build identity (`version::get_version_string()`). Client disconnect, body rejection, platform failures and 30 s idle inactivity (tracked with `ITimeService::elapsed_ms()` via `tick()`) abort the update and reset to the `error` state so a later upload can proceed; `is_busy()` is true in `uploading` and `applying`. `confirm_boot()` delegates to `OtaHal::confirm_boot()` and is called at the end of `CameraRunnerImpl::init()`, after WiFi and HTTP are serving.

### MicService

**Files**: `include/mic_service.h`, `src/mic_service.cpp`

#### Responsibility

Records 16 kHz / 16-bit / mono (32 KB/s) microphone audio into a PSRAM ring buffer. Owns the mic task lifecycle (`mic_task`, pinned to CPU 1, 4096-byte stack) and the lock-free producer/consumer handoff: the mic task reads samples through the injected `MicHal` (`read_samples()`), applies the `video.mic_gain` gain (with int16 clamping), and writes them into the ring buffer; the capture task drains chunks with `get_audio_chunk()` at activation boundaries (see [VideoController](#videocontroller)). The mic task never touches the SD card — the capture task remains the sole SD writer (see the [FreeRTOS Tasks](#freertos-tasks) table).

#### Dependencies

- `MicHal &` — abstract microphone interface; the ESP32 implementation is `MicHalImpl` (I2S PDM RX), the native test double is `MockMicHal`.
- `LoggingService &` — diagnostic output.
- `ConfigService &` — live `video.mic_gain` setting.

#### Ring Buffer

The ring buffer holds `RING_BUFFER_SAMPLES` = 960,000 samples (60 seconds of 16 kHz mono, ~1.9 MB), allocated in PSRAM at `init()` (falling back to internal RAM if PSRAM is unavailable). Producer and consumer indices are `std::atomic<size_t>` updated with acquire/release ordering, so `get_audio_chunk()` never blocks or locks; if the buffer is empty it returns fewer (or zero) samples, which the capture task simply skips writing. Overflow wraps and silently overwrites the oldest samples (bounded by the 60 s capacity relative to clip duration).

#### Lifecycle and Thread Safety

`init()` — installs the I2S driver via `MicHal::init()` and allocates the ring buffer.
`start()` — starts the HAL and spawns the mic task; no-op while already capturing.
`stop()` — clears the capturing flag, deletes the mic task, and stops the HAL.
`deinit()` — stops capture if needed, frees the ring buffer, and deinits the HAL.

The capturing flag is a `volatile bool` observed by the mic loop; ring-buffer indices are the only cross-task mutable state and are lock-free.

---

## IniParser

**Files**: `include/ini_parser.h`, `src/ini_parser.cpp`

### Responsibility

A stateless, single-pass INI file parser. Parses a character buffer into a `ConfigData` struct containing all firmware configuration, overlays recognized settings from a buffer onto a base config setting-by-setting, and serializes a `ConfigData` back to INI text.

### INI Format

```ini
[wifi]
ssid=MyNetwork
password=secret123

[ap]
ssid=ESP32-Cam
password=admin

[web]
port=8080
password=changeme

[camera]
resolution=VGA
rotation=0

[video]
fps=10
resolution=VGA
clip_duration_s=60
max_file_size_mb=0
jpeg_quality=10

[logging]
sd_enabled=after_set_time
serial_enabled=true
serial_min_level=info
sd_min_level=info
sd_retention_days=7
```

- Sections are denoted by `[name]`
- Key-value pairs use `key=value` syntax
- Lines starting with `#` or `;` are comments
- Blank lines are ignored
- Section and key matching is case-insensitive
- Whitespace around keys, values, and section headers is trimmed
- Unknown sections and keys are silently ignored
- Values are truncated to `CONFIG_FIELD_MAX_LENGTH - 1` (63) characters
- Integer values (`port`, `fps`, `jpeg_quality`, `rotation`) are validated with range checking

### API

- `IniParser::defaults()` — returns a `ConfigData` populated with the compiled-in defaults (member initializers in `ConfigData`: web port 80, AP SSID `MicroCam`, camera/video defaults per the README configuration section; WiFi and web passwords blank).
- `IniParser::parse(const char* content, size_t length)` — parses the given buffer and returns a `ConfigData`. Malformed lines are skipped gracefully. Unknown fields retain their defaults.
- `IniParser::overlay(const ConfigData& base, const char* content, size_t length)` — parses the buffer and applies only the recognized settings on top of `base`; settings not mentioned in the buffer retain their base values. Used for the boot-time NVS/SD overlays.
- `IniParser::serialize(const ConfigData& data, char* buffer, size_t buffer_size)` — serializes a `ConfigData` into INI-format text written to `buffer`. Returns the number of bytes written (excluding null terminator). If the buffer is null or too small, returns the number of bytes that would have been needed. The output is round-trip compatible with `parse()` — serializing and re-parsing yields identical values. All fields are always written, including empty strings.

### ConfigData Structure

```c++
struct ConfigData
{
    struct WifiConfig   { char ssid[64]; char password[64];
                          char static_ip[64]; char gateway[64];
                          char subnet_mask[64]; };
    struct ApConfig     { char ssid[64]; char password[64]; };
    struct WebConfig    { uint16_t port; char password[64];
                          uint8_t max_streams{4}; };
    struct CameraConfig { char resolution[64]{"VGA"};
                          uint8_t jpeg_quality{10};
                          uint8_t grab_mode{0xFF};
                          uint16_t rotation{0}; };
    struct VideoConfig  { uint16_t fps; char resolution[64];
                          uint16_t clip_duration_s;
                          uint16_t max_file_size_mb;
                          uint8_t jpeg_quality;
                          bool audio_enabled{false};
                          uint8_t mic_gain{2}; };
    struct LoggingConfig { SdEnabledMode sd_enabled{SdEnabledMode::AFTER_SET_TIME};
                           bool serial_enabled{true};
                           char serial_min_level[64]{"info"};
                           char sd_min_level[64]{"info"};
                           uint8_t sd_retention_days{7}; };

    WifiConfig wifi;
    ApConfig ap;
    WebConfig web;
    CameraConfig camera;
    VideoConfig video;
    LoggingConfig logging;
};
```

### Testability

Pure logic with no hardware dependencies. Testable natively with coverage for defaults, parsing, edge cases, comments, whitespace, malformed input, video config parsing, and serialization round-trips.

---

## ConfigService

**Files**: `include/config_service.h`, `src/config_service.cpp`

### Responsibility

High-level configuration service that owns the current `ConfigData`. Provides boot-time loading (compiled-in defaults overlaid setting-by-setting from NVS, then from the SD card config file), live single-value get/set, serialization of the live config to INI text, and validated persistence of the live config to NVS or the SD card.

### Dependencies

- `LoggingService &` — for diagnostic output during config loading and persistence.
- `SdController &` — for SD card config file reads/writes (per-call, method parameter).
- `hal::NvsHal &` — for NVS-backed config persistence (per-call, method parameter).

### Boot Load Sequence and Precedence

The composition root loads the config at boot in a fixed precedence order; each source overlays only the settings it mentions, so settings absent from a source keep their value from the previous layer:

1. **Compiled-in defaults** (`IniParser::defaults()`): WiFi settings blank, AP SSID `MicroCam` with no password (open network), web port 80 with no password, and the camera/video defaults documented in the README configuration section.
2. **NVS overlay** (`load_nvs()`): applied when a saved config blob exists whose schema version matches the firmware's. A saved config with a missing or mismatched schema version is erased (WARNING log naming the discarded version) and NOT migrated; the defaults are kept.
3. **SD card config file overlay** (`load_sd()`): applied when the card is usable and `/config.ini` is readable.

**Precedence: defaults < NVS < SD file** — a setting present in the SD file wins over NVS and defaults; a setting present only in NVS wins over the default.

### Key Methods

- `load(const uint8_t* data, size_t length)` — replaces the entire config with the parsed buffer via `IniParser::parse()`.
- `overlay(const uint8_t* data, size_t length)` — applies recognized settings from the buffer on top of the current config setting-by-setting (`IniParser::overlay()`); absent settings retain their values.
- `config()` — returns a `const ConfigData&` to the current configuration (read-only).
- `mutable_config()` — returns a `ConfigData&` for in-place modification.
- `get_config_value()` / `set_config_value()` — read/write a single setting in the live config by `"section.key"` name. Changes here are RAM-only until a `save_*()` call persists them.
- `serialize(char* buffer, size_t buffer_size)` — serializes the live config to INI text (all fields, including empty ones, so a serialize/overlay round trip preserves every setting).
- `load_nvs(hal::NvsHal&)` / `save_nvs(hal::NvsHal&)` — read/overlay and validated-write against the NVS namespace. `save_nvs()` serializes first, validates the serialized size against `CONFIG_BUFFER_SIZE`, writes the blob plus a schema version key, and verifies by read-back comparison. A failed save never modifies the live RAM config.
- `load_sd(SdController&)` / `save_sd(SdController&)` — read/overlay and validated write of the SD card config file. `save_sd()` serializes first, validates the size, writes (truncating any existing file), and verifies by read-back comparison. A failed write never modifies the live RAM config.
- `load()`, `overlay()`, `get_config_value()`, `set_config_value()`, and `serialize()` are guarded by an internal mutex: web command handlers run on the AsyncTCP task while serial commands run in the main loop task, so these accessors serialize cross-task access to the live config. `config()`/`mutable_config()` return direct references and are intended for single-threaded boot-time use only.

### Constants

| Constant | Value | Description |
|----------|-------|-------------|
| `CONFIG_BUFFER_SIZE` | 1280 | Maximum buffer size for config reads and persistence validation |
| `DEFAULT_CONFIG_PATH` | `/config.ini` | Path on SD card where config file is looked up |
| `READ_TIMEOUT_MS` | 5000 | Timeout for SD card read operations |
| `NVS_NAMESPACE` | `config` | NVS namespace holding the persisted config |
| `NVS_KEY` | `config` | NVS key holding the serialized config blob |
| `NVS_SCHEMA_KEY` | `schema_version` | NVS key holding the config schema version (`uint32_t`) |
| `NVS_SCHEMA_VERSION` | 2 | Current config schema version; increment on incompatible layout changes |

### Integration

In `CameraRunner::init()`, during boot:
1. The SD card is initialized. A missing card or a failed initialization does not abort boot: the system proceeds in streaming-only mode (see [SD-Optional Boot and Degraded Mode](#sd-optional-boot-and-degraded-mode)).
2. `ConfigService::load_nvs()` overlays saved NVS settings onto the compiled-in defaults.
3. `ConfigService::load_sd()` overlays `/config.ini` settings when the card is readable.
4. `build_camera_config()` translates the user-facing `CameraImageConfig` (resolution + JPEG quality from config) into `ResolvedCameraParams`. The camera controller clamps these against HAL capabilities at init time.
5. `CameraController::init(ResolvedCameraParams)` initializes the camera with the validated config.
6. `VideoController::init(config, width, height)` stores the validated dimensions.
7. `WifiService::init()` connects to STA, or falls back to AP directly when the STA SSID is blank (the default), or after a connection timeout.
8. `SystemOrchestrator::init()` latches SD availability and registers command handlers and the `/stream` route.
9. `WebCommandTransport::register_routes()` wires `/status` and `/control`; `FileService::init()` registers the `LIST_FILES` command and the file routes; `SystemOrchestrator::init()` registers the `/stream` and `POST /update` routes; `WebServerService::init()` registers the `/` landing page route and starts the HTTP server. All routes attach to the route table before the server begins listening (see [Initialization Sequence](#initialization-sequence)).

### Write Pattern

Persistence goes through `ConfigService`; command handlers (`SET_CONFIG`) and the boot sequence are the intended callers:

```c++
// Persist the live config to NVS or SD (validates size, verifies read-back)
config_service.save_nvs(nvs);
config_service.save_sd(sd_controller);
```

Both save methods validate the serialized config against `CONFIG_BUFFER_SIZE` before committing, and verify the committed data by read-back comparison. A failed save leaves the in-RAM config intact.

### Testability

Testable natively using `MockLogBackend`, `MockSdCardHal`/`SdController`, and `MockNvsHal`. Tests cover defaults, loading, overlay, round-trip persistence, schema-version discard, and failure leaves-RAM-intact behavior.

---

## Network & Command Layer

These components add WiFi connectivity, a web-based control interface, a protocol-agnostic command dispatch framework, and a top-level system coordinator.

### HTTP Routes

Complete list of HTTP endpoints exposed by the system, showing which class registers each route and how a request flows through it:

| Method | Path | Registered By | Routing | Auth |
|--------|------|---------------|---------|------|
| GET | `/` | `WebServerService::init()` | `handle_index()` — serves the embedded single-page web UI (see [Web UI Hosting](#web-ui-hosting)) | Conditional¹ |
| GET | `/status` | `WebCommandTransport::register_routes()` | `handle_status()` → `dispatch_and_respond(GET_STATUS)` → `CommandHandler::dispatch()` | Conditional¹ |
| GET | `/control` | `WebCommandTransport::register_routes()` | `handle_control()` → `map_cmd_string(cmd)` → `dispatch_and_respond(code[, payload])` → `CommandHandler::dispatch()` | Conditional¹ |
| GET | `/stream` | `SystemOrchestrator::init()` | `handle_stream_request()` → `check_basic_auth()` → `StreamService::start_stream()` → `send_stream_response()` | Conditional¹ |
| POST | `/update` | `SystemOrchestrator::init()` | `handle_update_request()` → `ConfigService::overlay()` → `save_nvs()`/`save_sd()` | Config policy² |
| POST | `/firmware` | `SystemOrchestrator::init()` → `OtaService::register_firmware_route()` | `handle_firmware_request()` → `handle_body_chunk()` → `OtaHal::finish()` → `RestartHal::schedule_restart()` | Firmware policy⁴ |
| GET | `/files` | `FileService::init()` | `handle_files_request()` → `build_listing_json()` → SD listing | File policy³ |
| GET | `/download` | `FileService::init()` | `handle_download_request()` → path validation → `send_data_response()` with per-chunk `SdController::read_at_sync()` | File policy³ |
| GET | `/logs` | `FileService::init()` | `handle_logs_request()` → `build_listing_json("/logs", start)` | File policy³ |
| GET | `/log` | `FileService::init()` | `handle_log_request()` → tail-limited `send_data_response()` | File policy³ |

¹ Authentication is enforced only when a web password is configured; with no password configured, `check_basic_auth()` allows all requests. Unauthenticated requests receive a `401` response. **Streaming auth limitation**: HTTP Basic auth works for direct navigation to `/stream`, but browsers may not send Basic credentials for embedded subresources (`<img>`/`<video>`); after the initial per-origin credential prompt the cached credentials usually cover `<img src="/stream">` — if a browser is found not to, the fallback is a fetch→blob preview, and a token-based mechanism remains out of scope.

² Config-update policy: `POST /update` carries credentials, so it is served only when a web password is configured (401 without one, mirroring the config commands); unauthenticated requests receive a `401` response. After the auth check, a request received while an OTA is in progress is rejected with `409` `{"error":"ota in progress"}` without overlaying or persisting config. The body is an `application/x-www-form-urlencoded` form with a `config` field holding INI text and an optional `dest` field (`nvs`, the default, or `sd`). A `config` value larger than the transport's form buffer (1280 bytes) is rejected with `413` and not applied — truncated INI text would silently drop trailing sections while reporting success.

³ File-access policy: the file routes are refused outright with `401` while no web password is configured (file access is never offered unauthenticated), and they validate HTTP Basic credentials with a challenge when one is set. Paths must be absolute and traversal-free (`..`, `.`, empty segments, and backslashes rejected); listing is allowlisted to the SD root, `/logs`, and date directories (`/YYYYMMDD`); downloads are allowlisted to files directly inside date directories and daily log files under `/logs`. `/config.ini` is never downloadable (the config editor reads the live config via `GET_CONFIG` instead). The clip currently being recorded is flagged in listings and refused for download with `409` (its AVI header is unfinalized until close).

⁴ Firmware upload policy: `POST /firmware` carries a raw `application/octet-stream` body with no envelope, platform header or version gate, and is refused with `401` when no web password is configured or Basic auth fails. `Content-Length` must be within `(0, hal::OtaCapabilities::max_image_size]` (`400` when absent or zero, `413` when above the maximum); size and auth are checked before capture quiesce or flash writes. A completed upload returns `200` JSON with `"result":"ok"` and the build identity (`"version"`), then reboots after a 500 ms deferred restart. While an OTA is in progress (`uploading` or `applying`), `/control` and `POST /update` return `409` `{"error":"ota in progress"}` and concurrent uploads receive `409`; `GET /status` stays available so clients can poll `ota_status`. The shared Python transport (`camclient.py`) reads the local image in `upload_firmware()` and POSTs it with a 60 s default timeout; `camera_cli.py ota PATH` uploads directly, while the opt-in e2e workflow (`test_12_ota.py`, enabled by `CAM_OTA_IMAGE` and `CAM_OTA_EXPECT_GIT`) waits for reboot and verifies build identity, `ota_status == "idle"` and config survival.

The `cmd` query parameter on `/control` selects the command to dispatch — see the **Web transport** table in the [Command Reference](#command-reference) for the mapping. `set_time` additionally requires a `ts` timestamp parameter, which the transport packs as a little-endian `uint32_t` payload.

### WifiService

**Files**: `include/wifi_service.h`, `src/wifi_service.cpp`

#### Responsibility

Encapsulates WiFi lifecycle — attempts STA (station) connection first, falls back to AP (access point) mode on timeout. With no STA SSID configured, the STA attempt is skipped and AP mode starts directly. Reconnection strategy is encapsulated here for future evolution.

#### Dependencies

- `WifiHal &` — abstract WiFi hardware interface (injected via constructor).
- `LoggingService &` — for diagnostic output.

#### Lifecycle

```
init(sta_config, ap_config, timeout_secs)
  → if sta.ssid is blank:
       start_ap(ap)  ← no STA attempt (the default, unconfigured state)
  → else:
       mode(STA)
       if static_ip + gateway + subnet_mask all set:
            config_static(ip, gateway, subnet)  ← on failure, log warning and continue with DHCP
       begin_sta(ssid, password)
       poll status() every 1s until connected or timeout
       if timeout: start_ap(ap)
```

If all three static IP fields (`static_ip`, `gateway`, `subnet_mask`) are present and non-empty in the config, `config_static()` is called before `begin_sta()`. If `config_static()` returns `false` (e.g. malformed address), a warning is logged and the system falls back to DHCP — `begin_sta()` is always called.

If any of the three fields is missing or empty, static IP configuration is skipped and DHCP is used.

Static IP applies only to STA mode. AP mode always uses its own addressing via `softAP()`.

#### Key Methods

- `init(sta, ap, timeout_secs)` — with a blank STA SSID (the compiled-in default), starts AP mode directly. Otherwise connects to the configured STA network; if not connected within `timeout_secs`, falls back to AP mode.
- `is_connected()` — returns `true` if connected as a station.
- `local_ip()` — returns the current IP address (STA or AP).

#### Testability

Fully testable on native via `MockWifiHal`. Tests cover STA success, timeout fallback, quick-connect, connection state reflection, static IP application, static IP failure fallback to DHCP, and missing-fields skipping static config.

### WebServerService

**Files**: `include/web_server_service.h`, `src/web_server_service.cpp`, `include/web_ui_content.h`, `src/web_ui_content.cpp`

#### Responsibility

Manages HTTP route registration and HTTP Basic authentication for the landing page, and serves the embedded single-page web UI. Routes are registered during `init()`.

#### Dependencies

- `WebServerHal &` — abstract HTTP server interface (injected via constructor).
- `LoggingService &` — for diagnostic output.

#### Routes

`WebServerService` registers only the landing page. See [HTTP Routes](#http-routes) for the complete route table; the command endpoints `/status` and `/control` are registered by `WebCommandTransport::register_routes()`.

#### Authentication

If a web password is configured, `handle_index()` checks the `Authorization` header via `request.auth_header()` against the expected `Basic base64(user:pass)` value. If no password is configured, authentication is skipped. The `/status` and `/control` routes are registered by `WebCommandTransport::register_routes()`, which has its own auth checks.

### FileService

**Files**: `include/file_service.h`, `src/file_service.cpp`

#### Responsibility

SD file browsing, download, and log viewing. Owns the `LIST_FILES` (0x40) dispatch command and the direct HTTP routes `/files`, `/download`, `/logs`, and `/log`. All SD access is single-transaction and CS-arbitrated via `SdController` sync calls, following the same non-capture-task pattern as `ConfigService::save_sd()`.

#### Dependencies

- `SdController &` — for listings, size/stat, capacity, existence checks, and chunked reads.
- `CommandHandler &` — receives the `LIST_FILES` handler registration.
- `LoggingService &` — for diagnostic output.
- Active-clip provider (`std::function<const char*()>`, injected by the composition root) — returns the clip currently being recorded (or empty); used to flag entries in listings and refuse downloads of the unfinalized clip.
- `hal::WebServerHal &` — for route registration at `init()` time (before the server starts serving).

#### Routes and Command

| Endpoint | Behavior |
|----------|----------|
| `LIST_FILES` (0x40) | Payload `"<dir>[ <start>]"` (empty = SD root). Builds one listing page into the dispatch response buffer. Shared by the serial `FILES` command and the web `cmd=files` mapping. |
| `GET /files?dir=&start=` | Same listing builder over HTTP; 503 when the card is unavailable, 403 for non-allowlisted directories. |
| `GET /download?path=` | Validates the path against the allowlist, refuses the active clip (409) and missing files (404), stats the file, derives the sanitized basename of the path, and attaches a `send_data_response()` with `application/octet-stream` carrying `Content-Disposition: attachment; filename="<basename>"`; the filler re-verifies the active clip on every chunk and stops the transfer if the requested path became the clip being recorded mid-transfer, and issues one `read_at_sync()` transaction per chunk, bounded by `DOWNLOAD_CHUNK_SIZE` (4096 bytes) so a download interlaces bounded CS-arbitrated reads with recording writes (recording FPS may dip during downloads — accepted behavior). |
| `GET /logs?start=` | Listing JSON of `/logs` (log files with sizes), paginated like `/files`. |
| `GET /log?file=YYYYMMDD.log` | Tail-limited log view (`text/plain`): serves at most the last `LOG_TAIL_MAX_BYTES` (16384 bytes) so long-lived logs cannot grow the response unboundedly. 404 for missing files, 403 for names outside the `YYYYMMDD.log` pattern. |

The listing builder paginates over the directory's *emittable* entries: names too long for the per-entry JSON scratch buffer are excluded from the pagination sequence and reported via `skipped_long_names` (they cannot be serialized at all), while `total` counts only emittable entries so page math stays consistent. Pages are addressed by an absolute `start` index into the emittable sequence; when the response buffer would overflow mid-page, the page stops early and `next` carries the absolute index of the first unemitted entry, so following the `next` chain (`more:false` terminates) visits every entry exactly once.

#### Security Policy

- File routes require a configured web password: with none set they are refused with `401` outright (file access is never offered unauthenticated — parity with the config-command policy). With a password configured, HTTP Basic credentials are validated with the standard challenge.
- Paths must be absolute and traversal-free (`..`, `.`, empty segments, backslashes, and trailing slashes rejected).
- Listing allowlist: the SD root `/`, `/logs`, and date directories (`/YYYYMMDD`).
- Download allowlist: files directly inside date directories and daily log files under `/logs`. Root-level files — including `/config.ini`, which holds WiFi/AP/web credentials — are never downloadable; the config editor reads the live config via `GET_CONFIG` instead.
- The clip currently being recorded is flagged (`"r":true`) in listings and refused for download with `409`, since its AVI header is unfinalized until close. Downloads re-verify at serve time (per chunk) and stop the transfer if the path became the active clip mid-transfer.

#### Testability

Fully testable on native via `MockSdCardHal` (file store with directories), `MockWebServerHal`, and `MockLogBackend`. Tests cover path validation and allowlists, listing JSON shape and pagination, the active-clip flag, route auth policy (no password → 401, bad credentials → 401), traversal rejection, download chunk bounding, and log tail limiting.

### Web UI Hosting

**Files**: `include/web_ui_content.h`, `src/web_ui_content.cpp`

The web UI is a single dependency-free page (HTML + CSS + vanilla JS in one document) embedded in the firmware as the default (`GET /` served by `WebServerService`). It covers the status panel (SD free space, today's photo/video counts, the build version, and the core temperature), recording/photo/preview controls, the live MJPEG preview with a resolution readout and a framerate measured from the status telemetry's delivered-frame counter, the file browser with per-directory listing, pagination (absolute `start` indices with the listing's `next` continuation index), and download links, the system log viewer (paginated the same way; listing failures render explicit feedback instead of a blank list), and a config editor (load via `GET_CONFIG`, save via `POST /update` to NVS or SD). The preview issues `stream_start` before pointing an `<img src="/stream">` at the stream and `stream_stop` afterwards, honoring the 409 gate on `/stream`.

**SD `/data/` override hook (documented, not implemented)**: the planned path for serving UI assets from the card is a per-URL serving order of

1. `/data/<uri>` on the SD card, when the card is available and the file exists — serves the SD asset (update-without-reflash convenience), then
2. the embedded document — always available, including in degraded (no-card) mode, which is why embedding is the default.

The hook is intentionally not implemented yet; the embedded page is always served. No configuration key is consumed for it today; the reserved-but-unused convention is a `[web] ui_source` setting (`embedded`, the default) to be honored only when the SD override lands, alongside the `/data/` lookup above.

### CommandHandler

**Files**: `include/command_handler.h`, `src/command_handler.cpp`

#### Responsibility

Protocol-agnostic command dispatch framework. Transports (web, serial) feed requests in; handlers registered by the orchestrator process them. The handler is protocol-agnostic — changing from text to binary requires only a new transport.

#### Architecture

```
Transport (HTTP, Serial, etc.)
  → has_request() / read_request()
  → CommandHandler::tick()
    → dispatch(code, payload)
      → registered handler fn
    → send_response(result, data)
```

#### Command Codes

The full set of recognised commands, their hex codes, payloads, and transport mappings are documented in the **[Command Reference](#command-reference)** section below.

#### Key Design Points

- **Fixed-size arrays**: Handlers and transports use fixed-size arrays (`MAX_HANDLERS = 20`, `MAX_TRANSPORTS = 4`) rather than dynamic allocation.
- **Tick-driven**: `tick()` polls all registered transports, dispatches pending requests, and sends responses back through the transport.
- **Response buffer**: Each dispatch provides a `MAX_RESPONSE_SIZE` (1280) byte buffer for the handler to write response data — sized to carry a full serialized configuration (`ConfigService::CONFIG_BUFFER_SIZE`).
- **Busy gating**: an optional `BusyPredicate` injected via `set_busy_predicate()` causes `dispatch()` to return `INVALID_STATE` before invoking any handler while an OTA update is active. Callers needing read-only telemetry during an OTA (such as `GET /status`) can pass `check_busy = false`.

#### Testability

Fully testable on native via `MockCommandTransport`. Tests cover dispatch, registration, unrecognized codes, tick polling, multiple handlers, and response buffers.

### WebCommandTransport

**Files**: `include/web_command_transport.h`, `src/web_command_transport.cpp`

#### Responsibility

Bridges HTTP routes to `CommandHandler::dispatch()`. Each registered command becomes a thin HTTP endpoint.

#### Routes

Registers the command endpoints `/status` and `/control` (see [HTTP Routes](#http-routes)).

#### Gating

An optional `BusyPredicate` injected via `set_busy_predicate()` makes `handle_control()` return HTTP `409` `{"error":"ota in progress"}` while an OTA is active, after the auth check and before command dispatch. `handle_status()` bypasses the busy gate so `ota_status` remains observable during an upload.

#### Command Mapping

See the **Web transport** table in the **[Command Reference](#command-reference)** for the mapping of query values to CommandCodes.

### SerialCommandTransport

**Files**: `include/serial_command_transport.h`, `src/serial_command_transport.cpp`

#### Responsibility

Implements a text-based command protocol over UART using the `SerialHal` abstraction. Each line is parsed as a single command and dispatched through `CommandHandler::dispatch()`. Responses are returned as `OK` or `ERR` text lines. Received command lines are echoed back in the standard log-line format so they can be identified and filtered (via the `[ECHO]` tag).

#### Text Protocol

```
Request:  COMMAND [args]\n
Echo:     [timestamp] [ECHO] [INFO ] COMMAND [args]\r\n
Response: OK [data]\n   or   ERR <code>\n
```

Command parsing is case-sensitive. Arguments are separated from the command by a space. Lines are accumulated in an internal buffer until a newline character (`\n`) is received. Both `\n` and `\r` are treated as line terminators; carriage returns are consumed silently, and blank lines are ignored. Lines exceeding the internal buffer (128 bytes) are discarded.

#### Echoing

When a complete line is received, the transport echoes the entire accumulated line back to the serial port as a single atomic write, formatted like a log line: `[timestamp] [ECHO] [INFO ] <line>\r\n`. This allows a parser to filter echoed input from genuine log output via the `[ECHO]` subsystem tag. Echoing is enabled by default and can be toggled at runtime with `set_echo_enabled()`. The echo is emitted before the command response, and because it is a single write through the shared `SerialHal` (which serialises writes with a mutex), it cannot interleave with concurrent log output.

#### Command Mapping

See the **Serial transport** table in the **[Command Reference](#command-reference)** for the mapping of text commands to CommandCodes.

#### Polling Model

Unlike `WebCommandTransport` (which is callback-driven), `SerialCommandTransport` uses a **poll** model. The transport accumulates bytes in `has_request()` and signals readiness when a complete line is received. The `CommandHandler::tick()` method polls `has_request()` on all registered transports, so no separate calls are needed.

#### Integration

The transport shares a single `SerialHal` instance with `SerialLogBackend`.

### SystemOrchestrator

**Files**: `include/system_orchestrator.h`, `src/system_orchestrator.cpp`

#### Responsibility

Top-level system coordinator and command router.

#### Dependencies

- `VideoController &` — for recording control and photo capture.
- `CommandHandler &` — for command registration.
- `ITimeService &` — for time operations.
- `ConfigService &` — for configuration access.
- `LoggingService &` — for diagnostic output.
- `StreamService &` — for MJPEG stream control.
- `WebServerHal &` — for `/stream` route registration.
- `SdController &` — for latching SD availability and config persistence to the SD card.
- `hal::NvsHal &` — for config persistence to NVS.
- `hal::RestartHal &` — for scheduling the deferred device restart behind the `REBOOT` command.
- `IHardwarePeripheralManager &` — for the core temperature reported in `GET_STATUS`.
- `WifiService &` — for the local IP address reported in `GET_STATUS`.
- `OtaService &` — for `POST /firmware` registration, `ota_status` telemetry and busy gating.

#### SD-Optional Boot and Degraded Mode

The SD card is optional at boot. `init()` latches availability from `SdController::is_card_available()`; both a missing card (`NO_SD_CARD`) and a failed card initialization (`HW_INIT_FAILURE`) latch the system into **streaming-only mode**: camera, WiFi, web server, streaming, and command dispatch all come up, but `TAKE_PHOTO` and `START_RECORDING` return `SD_UNAVAILABLE` (the SD check takes precedence over `INVALID_STATE` state checks and gates before any camera capture), while `STOP_RECORDING` remains a successful no-op. The latched state is surfaced additively in `GET_STATUS` as the `"sd"` field. Late SD insertion is not detected at runtime; recovery is insert-card-then-power-cycle.

#### Registered Commands

The orchestrator registers handlers for all commands listed in the **[Command Reference](#command-reference)**. The handler implementation for each command is documented in the `SystemOrchestrator` source files.

#### Lifecycle

```
init()
  → latch SD availability (streaming-only mode when unavailable)
  → register_commands()  // registers all handlers with CommandHandler
  → register_stream_route()
  → register_update_route()
  → register_firmware_route()
  → log initialization

tick()
  → OtaService::tick()
```

`is_ota_busy()` exposes the OTA busy state for the serial and web command gating predicates wired by `CameraRunnerImpl`.

#### Testability

Fully testable on native via mock HALs and services. Tests cover command registration, status JSON, recording delegation, photo capture, time setting, and tick stability.

### Command Reference

This section documents every command recognised by the system, its payload format, and its response. Commands are dispatched via `CommandHandler::dispatch()` (binary/serial transports) or through HTTP query parameters (web transport). The same handler functions execute regardless of transport.

#### Result Codes

Every command returns a `CommandResult` enum value:

| Code | Name | Description |
|------|------|-------------|
| `0x00` | `SUCCESS` | Command completed successfully |
| `0x01` | `UNRECOGNIZED` | No handler registered for this command code |
| `0x02` | `INVALID_ARGS` | Payload was missing, too short, or malformed |
| `0x03` | `INVALID_STATE` | Command cannot be executed in the current system state (including while an OTA update is in progress) |
| `0x04` | `SD_UNAVAILABLE` | Command requires the SD card, which was absent or failed to initialize at boot |
| `0x05` | `UNAUTHORIZED` | Command refused by the transport's access policy (web config, file, and reboot commands without a configured web password) |
| `0xFF` | `INTERNAL_ERROR` | Hardware or unexpected failure |

#### Command Details

| Code | Command | Payload | Response Data | Effect |
|------|---------|---------|---------------|--------|
| `0x01` | `GET_STATUS` | None | JSON string: `{"recording":bool,"streaming":bool,"sd":bool,"frames":uint32,"file_size":uint32,"connected_streams":uint8,"sd_free_bytes":uint64,"photos":uint16,"videos":uint16,"uptime_ms":uint32,"version":string,"temperature_c":float,"width":uint16,"height":uint16,"stream_frames":uint32,"local_ip":string,"ota_status":string}` | Returns current recording and streaming subscription state, latched SD availability, frame count, accumulated file size, connected stream count, SD free space plus today's photo/video counts (the latter two are 0 in degraded mode; `sd_free_bytes` covers free space on the card as a full 64-bit value, and the photo/video counts cover today's date directory only), the device uptime in milliseconds from the millis clock, the build-identity version string from `version.h`, the core temperature in degrees Celsius (`IHardwarePeripheralManager::read_temperature()`), the applied camera frame dimensions, the cumulative delivered-frame counter the web UI samples to render the preview framerate, the device's local IPv4 address from `WifiService`, and the OTA service state (`idle`/`uploading`/`applying`/`error`). The SD storage stats are cached with a 60 s TTL: the first query after boot or TTL expiry runs one free-space query plus one date-directory scan as CS-arbitrated transactions in the dispatching task context; subsequent queries within the TTL serve the cached values with no SD I/O. No other side effects. |
| `0x10` | `START_RECORDING` | None | None | Begins MJPEG video recording to SD. Reuses the running capture loop when streaming is active. Returns `SD_UNAVAILABLE` when the SD card was unavailable at boot (this check takes precedence over state checks), `INVALID_STATE` if already recording or if a previously stopped clip has not finished closing, `INTERNAL_ERROR` if recording fails to start. |
| `0x11` | `STOP_RECORDING` | None | None | Stops the current recording session. Recording state clears immediately; when streaming mode remains active the clip is finalized by the next frame callback, otherwise the capture pipeline is torn down synchronously (bounded) and all connected viewers are closed. Idempotent no-op if not recording. |
| `0x12` | `TAKE_PHOTO` | None | None | Captures a single JPEG frame from the camera, writes it to the SD card as a standalone JPEG file, and returns the file path. Returns `SD_UNAVAILABLE` when the SD card was unavailable at boot (this check takes precedence over state checks, and no camera capture is performed). Works while recording and/or streaming are active (the photo is an executor request served at an activation boundary). Returns `INTERNAL_ERROR` if capture or write fails. |
| `0x13` | `START_STREAM` | None | None | Begins live preview: marks streaming active and starts the capture loop if not already running (reused during recording). No-op success if already active. |
| `0x14` | `STOP_STREAM` | None | None | Clears streaming mode; all connected viewers are closed (within one frame period when recording continues), and when no other consumer remains the capture pipeline is torn down as well. Idempotent no-op if not active. |
| `0x15` | `LIST_STREAMS` | None | JSON string: `{"active_streams":uint8}` | Returns the number of currently connected stream viewers. |
| `0x20` | `SET_CONFIG` | Null-terminated string: destination, `"nvs"` or `"sd"` (case-insensitive) | None | Persists the live (in-RAM) configuration to the destination storage: NVS or the SD card config file (`/config.ini`). Values set via `SET_CONFIG_VALUE` are NOT persisted until this command runs. Returns `INVALID_ARGS` if the destination is missing or unknown, `SD_UNAVAILABLE` when the `sd` destination is requested with no usable card, `INTERNAL_ERROR` if the validated write fails (the live RAM config is left intact in that case). The web transport refuses this command with `UNAUTHORIZED` while no web password is configured; the serial transport is unrestricted. |
| `0x21` | `GET_CONFIG` | None | Full configuration as serialized INI text | Returns the live (in-RAM) configuration serialized via `IniParser::serialize()`; re-parsing the response reproduces the same values. Returns `INTERNAL_ERROR` if the serialized config exceeds the response buffer. The web transport serves this response as `text/plain` and refuses the command with `UNAUTHORIZED` while no web password is configured; the serial transport is unrestricted. |
| `0x22` | `GET_CONFIG_VALUE` | Null-terminated string: `"section.key"` | Value string | Returns a single configuration value identified by section and key (e.g. `"wifi.ssid"`). String settings are returned verbatim; numeric and boolean settings are returned formatted as in serialized INI text (decimal; `camera.grab_mode` as two-digit hex; `video.audio_enabled` as `true`/`false`). Returns `INVALID_ARGS` if the key is unknown. |
| `0x23` | `SET_CONFIG_VALUE` | Null-terminated string: `"section.key=value"` | None | Sets a single configuration value in the live (in-RAM) config. The string contains both the key path and the new value separated by `=`. String settings accept any value that fits the field buffer; numeric and boolean settings must satisfy the same constraints as the INI parser (e.g. `web.port` 1–65535, `web.max_streams` 1–4, `video.fps` 1–30, `video.mic_gain` 1–8, jpeg quality ≤ 63, `camera.grab_mode` hexadecimal ≤ 0xFF). Returns `INVALID_ARGS` if the key is unknown or the value is out of range or unparseable; rejected values leave the config unchanged. The change is NOT persisted; run `SET_CONFIG` to commit it to NVS or the SD card. |
| `0x30` | `SET_TIME` | 4 bytes, raw `uint32_t` (little-endian Unix timestamp) | None | Sets the system Unix time offset. Payload must be exactly 4 bytes; returns `INVALID_ARGS` if too short. |
| `0x40` | `LIST_FILES` | Text: `"<dir>[ <start>]"` (empty payload lists the SD root; start is a decimal entry index into the directory's emittable sequence, default 0) | JSON string: `{"dir":str,"start":uint,"total":uint,"skipped_long_names":uint,"entries":[{"n":str,"s":bytes,"d":is_dir,"r":recording}...],"more":bool,"next":uint}` | Returns one page (`FileService::PAGE_SIZE` = 12 entries) of a single directory listing with entry name, byte size, directory flag, and a recording flag set on the clip currently being written. Pagination runs over emittable entries only: names too long to serialize are excluded and counted in `skipped_long_names`, `total` counts emittable entries, and `next` is the absolute continuation index (the first unemitted entry, also set when the response buffer stops a page early); `more:false` terminates the listing. Listing is allowlisted to the SD root, `/logs`, and date directories; other paths return `INVALID_ARGS`. Returns `SD_UNAVAILABLE` when the card is absent, `INTERNAL_ERROR` when the directory scan fails. **Deviation from the plan**: file *content* transfer is not a dispatch command (see the `GET /download` route); only the bounded listing rides the command layer. |
| `0x50` | `GET_VERSION` | None | JSON string: `{"version":str}` | Returns the firmware version string (`version::get_version_string()`, e.g. `"v0.0.1-12f30b"`) — the same build string logged at boot. Serves as the remote-test build identity check: a tester can confirm which build is flashed before running assertions. No side effects. |
| `0x51` | `REBOOT` | None | None | Schedules a deferred device restart via the injected `hal::RestartHal` (a one-shot timer with a 500 ms margin, `SystemOrchestrator::REBOOT_DELAY_MS`), so the dispatching transport can deliver its response (HTTP reply or serial reply) before the device goes down. Returns `SUCCESS` immediately; the restart itself happens asynchronously. The web transport refuses this command with `UNAUTHORIZED` while no web password is configured (an open access point is never restartable remotely); the serial text protocol maps no command to this code, so `REBOOT` is reachable only via the web `reboot` cmd. |

#### Transport Mappings

**Web transport** — query parameter `cmd` on `GET /control`:

| Query Value | Command | Notes |
|-------------|---------|-------|
| *(none)* or empty | — | Returns `400` — the `cmd` parameter is required |
| `start` | `START_RECORDING` | |
| `stop` | `STOP_RECORDING` | |
| `photo` | `TAKE_PHOTO` | |
| `stream_start` | `START_STREAM` | |
| `stream_stop` | `STOP_STREAM` | |
| `stream_list` | `LIST_STREAMS` | |
| `config` | `GET_CONFIG` | |
| `config_save` | `SET_CONFIG` | Requires a `dest` query parameter: `nvs` or `sd` (case-insensitive) |
| `config_get_value` | `GET_CONFIG_VALUE` | Requires a `key` query parameter: `"section.key"` string |
| `config_set_value` | `SET_CONFIG_VALUE` | Requires `key` and `value` query parameters (empty `value` blanks the setting) |
| `set_time` | `SET_TIME` | Requires a `ts` timestamp query parameter (Unix seconds) |
| `files` | `LIST_FILES` | Optional `dir` query parameter (default `/`) plus optional `start` entry index into the emittable sequence; served as listing JSON. Follows the config-command restricted-on-web policy (refused with `UNAUTHORIZED` while no web password is configured) |
| `version` | `GET_VERSION` | Served as version JSON. Not subject to the restricted-on-web policy, but still requires Basic auth when a web password is configured |
| `reboot` | `REBOOT` | Deferred restart ~0.5 s after the response is delivered. Follows the config-command restricted-on-web policy (refused with `UNAUTHORIZED` while no web password is configured) |

The web transport sends a JSON response body for all commands (the `GET_CONFIG` body is INI text served as `text/plain`):

- Success: `{"result":"ok"}`
- Error: `{"result":"error","code":<uint>}`

The `/status` endpoint always dispatches `GET_STATUS` regardless of query parameters.

**Serial transport** — line-based text protocol over UART. Each command is a single line terminated by `\n`; responses are returned as `OK` or `ERR` lines.

| Text Command | Command | Payload | Response |
|-------------|---------|---------|----------|
| `STATUS` | `GET_STATUS` | None | Status JSON |
| `PHOTO` | `TAKE_PHOTO` | None | Empty |
| `RECORD_START` | `START_RECORDING` | None | Empty |
| `RECORD_STOP` | `STOP_RECORDING` | None | Empty |
| `STREAM_START` | `START_STREAM` | None | Empty |
| `STREAM_STOP` | `STOP_STREAM` | None | Empty |
| `STREAM_LIST` | `LIST_STREAMS` | None | JSON `{"active_streams":uint8}` |
| `TIME <unix_ts>` | `SET_TIME` | Decimal ASCII string (parsed as `uint32_t` by transport) | Empty |
| `GET <section>.<key>` | `GET_CONFIG_VALUE` | `"section.key"` string | The value string |
| `SET <section>.<key>=<val>` | `SET_CONFIG_VALUE` | `"section.key=value"` string | Empty |
| `CONFIG_GET` | `GET_CONFIG` | None | Full config as serialized INI text |
| `CONFIG_SAVE <nvs\|sd>` | `SET_CONFIG` | Destination string (`nvs` or `sd`, case-insensitive) | Empty |
| `FILES [dir [start]]` | `LIST_FILES` | Directory path with optional entry index; no args lists the SD root | Listing JSON |

Response format:
- **Success**: `OK [data]\n` (data is optional)
- **Error**: `ERR <code>\n` (code is the two-digit hex `CommandResult` value)

Line accumulation happens inside the transport's `has_request()` method. The transport uses the shared `SerialHal` instance. Each received command line is echoed back in log-line format (`[timestamp] [ECHO] [INFO ] <line>\r\n`) before its response; see [SerialCommandTransport](#serialcommandtransport).

---

## CameraController

**Files**: `include/camera_controller.h`, `src/camera_controller.cpp`

### Responsibility

Manages the camera lifecycle: initialization, frame capture, and resource release.

### Dependencies

- `CameraHal &` — abstract camera hardware interface (injected via constructor).
- `CameraConfig` — configuration parameters with single-valued defaults (frame size, JPEG quality, frame buffer count, grab mode).

### Lifecycle

```
init() → capture_frame() → get_frame() → release_frame()
```

The controller tracks state via `m_initialized` and `m_frame_acquired` flags. Calling `capture_frame()` without first releasing the previous frame is handled gracefully.

### Configuration

Two `init()` overloads are available:

1. `init()` — uses the `CameraConfig` provided at construction, then clamps values against `CameraHal::get_capabilities()` before passing to the HAL.
2. `init(const ResolvedCameraParams&)` — uses pre-resolved parameters from `build_camera_config()`, which translates user-facing `CameraImageConfig` (resolution string + JPEG quality) into HAL config. The controller then clamps against capabilities before initializing the hardware.

### Resolution Mapping

The HAL owns the application-facing frame-size vocabulary `hal::FrameSize` (`include/hal/camera_hal.h`); application code works only with that enum and pixel dimensions, never with the platform's native frame-size values. The free function `build_camera_config()` (`include/camera_controller.h`) provides the authoritative config-string resolution mapping:

| Config String | `hal::FrameSize` | Resolution |
|--------------|-------------------|------------|
| `QQVGA` | `FrameSize::QQVGA` | 160×120 |
| `QVGA` | `FrameSize::QVGA` | 320×240 |
| `VGA` | `FrameSize::VGA` | 640×480 |
| `SVGA` | `FrameSize::SVGA` | 800×600 |
| `XGA` | `FrameSize::XGA` | 1024×768 |
| `HD` | `FrameSize::HD` | 1280×720 |
| `UXGA` | `FrameSize::UXGA` | 1600×1200 |

The ESP32 camera driver (`CameraHalImpl`, below the HAL) owns the mapping from `hal::FrameSize` to the esp32-camera `framesize_t` enum via named `FRAMESIZE_*` constants, keeping all platform-specific frame-size knowledge in the driver implementation. Capability presets (`PSRAM_CAPABILITIES`, `NO_PSRAM_CAPABILITIES`) are typed with `hal::FrameSize`, so capability clamping compares enum values directly.

Capabilities-based clamping: `CameraController::init()` queries `CameraHal::get_capabilities()` and clamps the requested frame size, JPEG quality, and frame buffer count against the hardware's capabilities before calling HAL init. This keeps PSRAM-aware decision-making in the HAL layer.

### Testability

Fully testable on native via `MockCameraHal`, which provides configurable return values and call tracking for every HAL method.

---

## VideoController

**Files**: `include/video_controller.h`, `src/video_controller.cpp`, `include/avi_clip_session.h`, `src/avi_clip_session.cpp`, `include/capture_scheduler.h`, `include/capture_scheduler_esp32.h`, `src/capture_scheduler_esp32.cpp`

### Responsibility

Orchestrates MJPEG video recording to SD card. Coordinates camera frame capture, AVI container formatting, and per-frame SD writing into a recording session. When a `MicService` is attached and audio is enabled, it also drains the microphone ring buffer at frame activation boundaries and writes audio chunks into the same AVI clip (see [MicService](#micservice)). Delegates all capture scheduling to an injected `ICaptureScheduler`, keeping this class free of platform-specific code. The `ICaptureScheduler` interface has two implementations: `CaptureSchedulerEsp32` (FreeRTOS task + hardware timer) and `MockCaptureScheduler` (synchronous callback for native tests).

### Dependencies

- `CameraController &` — for frame capture (capture/get/release cycle).
- `SdController &` — for SD file I/O via synchronous API (write, seek, create directory).
- `ITimeService &` — for clip duration tracking (elapsed time checks).
- `LoggingService &` — for diagnostic output.
- `ICaptureScheduler &` — for platform-agnostic capture scheduling. The scheduler invokes `capture_and_dispatch_frame()` at the configured FPS interval. On ESP32, `CaptureSchedulerEsp32` handles FreeRTOS task creation, timer ISR, and task notifications. On native, `MockCaptureScheduler` invokes the callback synchronously.
- `AviClipSession` — owned; the clip/AVI session owner (writer, clip paths, per-clip counters, close/rotation request). All clip operations except the lock-free `append_frame()` pump path run under the owning controller's executor token (locking contract in `include/avi_clip_session.h`).
- `MicService *` — optional; the audio producer drained at activation boundaries. `set_mic_service()` must be called before `start_recording()`. When null or `video.audio_enabled` is false, recording is video-only. The executor path starts the mic at `executor_start_recording()` and stops it at `executor_stop_recording()`; `drain_audio_to_clip()` pulls one chunk per activation from the ring buffer and writes it via `AviClipSession::append_audio_chunk()`.

### Consumer Registry (Activity Model)

The capture loop is the sole frame **producer**; activities interested in
frames are **subscribers**. `VideoController` hosts a fixed-size registry
of `IFrameConsumer` implementations (`include/frame_consumer.h`); the loop
runs while at least one consumer is registered and is torn down — closing
all connected stream viewers — when the last one detaches. There is no
enumerated mode: which activities are live is exactly "which consumers are
registered". Recording and streaming are independent subscribers sharing
the single loop; `is_recording()` / `is_streaming()` report each
subscription directly, and `is_capture_active()` reports whether the loop
is running for any consumer.

```mermaid
---
title: "VideoController Producer / Subscriber Model"
---
classDiagram
    class ICaptureScheduler <<interface>>
    class IFrameConsumer <<interface>>
    class VideoController {
        registry : ConsumerSlot[3]
        +register_frame_consumer(c) : int
        +unregister_frame_consumer(id)
        +is_recording() / is_streaming() / is_capture_active()
        -capture_and_dispatch_frame()
    }
    class RecordSink {
        AVI format + SD write
    }
    class StreamSink {
        IStreamService::deliver_frame()
    }
    class PUMP["frame pump"]
    ICaptureScheduler ..> VideoController : frame trigger
    VideoController ..> PUMP
    PUMP --> IFrameConsumer : on_frame(data, len)
    RecordSink ..|> IFrameConsumer
    StreamSink ..|> IFrameConsumer
    note for IFrameConsumer "future subscribers (e.g. phase-6 motion detection)"
    VideoController --> RecordSink : owns
    VideoController --> StreamSink : owns
```

Built-in consumers:

- **RecordSink** — recording's built-in sink, owned by `VideoController`. When the executor executes a start request, it binds a registry slot for the sink internally via `acquire_free_slot()` + `bind_slot()` after opening the clip — it is never registered through the public API. Forwards each frame to `AviClipSession::append_frame()` (the lock-free pump path), which formats the AVI chunk, writes it to SD, and requests clip closure at rotation limits.
- **StreamSink** — streaming's built-in sink, owned by `VideoController`. When the executor executes a start request, it binds a slot for the sink internally via `acquire_free_slot()` + `bind_slot()`; it forwards every frame to the `IStreamService` for delivery to connected viewers.
- **External consumers** — registered through the public `register_frame_consumer()` / `unregister_frame_consumer()` API. The production firmware registers none today; the API is the extension point for additional consumers such as the planned phase-6 motion-detection consumer, which may call `start_recording()` from its frame callback (no controller special-casing required). Only native tests exercise it at present.

This split matters when reading the code: the executor binds slots for the built-in sinks itself when it executes the start requests (see `acquire_free_slot()` / `bind_slot()` in `src/video_controller.cpp`), so a search for production calls to `register_frame_consumer()` finds none — that is by design, not a missing call site. The public registration API exists solely for external, out-of-tree consumers.

Lifecycle rules:

- `start_recording()` / `start_streaming()` post their start request; the executor subscribes the consumer and starts the loop if it is not already running (reused, never duplicated).
- `stop_recording()` posts `STOP_RECORDING`; the executor detaches the sink and requests clip closure at the next activation boundary, so status queries observe the stop within that bound. When other consumers keep the loop running the clip is finalized by the next frame callback (bounded by one frame period); `start_recording()` is rejected until finalization completes (`clip close pending`). When it was the last subscriber the pipeline is torn down on the command side (bounded), whose final callback closes the clip and closes all connected stream viewers.
- `stop_streaming()` posts `STOP_STREAMING`; the executor unsubscribes and closes all connected stream viewers even when recording continues (viewers exist only while streaming mode is active); during recording the close runs in the capture task at the next frame dispatch (bounded by one frame period) so it cannot race an in-flight delivery, otherwise the last-subscriber teardown runs and closes them after the join. A `START_STREAM` executed within that window cancels the pending close since streaming mode is active again.
- Clip rotation reopens a fresh clip while recording remains subscribed.
- Clip lifecycle serialization: all `AviClipSession::open()` / `close()` calls run under the owning controller's executor token — held by the capture task at each activation and by the command-side serve path while it executes requests — so clip open, finalization, and rotation reopen are mutually exclusive against command-side lifecycle changes by construction: commands can only change the registry at executor-token boundaries. A `STOP_RECORDING` immediately followed by `START_RECORDING` landing inside the rotation window can therefore not interleave with the rotation: the stop's detach is ordered against the close/reopen decision, and the start observes either an unfinalized clip (`clip close pending`) or a fully closed one — never a mid-rotation torn state. Every clip on the SD card is finalized with a patched AVI header or is the live clip of a running session; an abandoned placeholder-header clip cannot be produced by any start/stop interleaving.
- Photo capture: `capture_photo()` posts a `TAKE_PHOTO` request into the executor queue; the executor captures the frame and writes it to SD at an activation boundary (in the capture task, or on a command task via the serve path under the executor token). Photos therefore work while recording and/or streaming are active — the executor serializes the photo against lifecycle commands and frame activations by construction, and the photo's SD write runs in executor context, preserving the single-capture-task SD writer discipline. Camera and SD failures are reported synchronously to the caller (bounded command wait). The serving activation is a pure service pass (no frame is captured for consumers), so a photo during recording costs one frame-period cadence slip, absorbed by the graceful frame-drop policy. A served photo with an empty registry afterwards arms the pipeline drain, so a photo taken while idle tears the loop back down after it completes. From within `on_frame()` the request is fire-and-forget and completes at the next activation boundary.
- Executor model: start/stop commands may arrive from multiple task contexts (the web transport dispatches in the AsyncTCP task, serial commands in the main-loop task), but they never mutate pipeline state directly. Each command is posted into a small bounded request queue and executed by the capture task — the single executor — at the start of the next frame activation, so commands take effect atomically at activation boundaries: a start binds for the next activation, registrations cannot be silently lost or duplicated, and clip open/finalize/reopen (all executor-side, under the executor token) is totally ordered against command-side lifecycle changes. A command issued from within `on_frame()` is fire-and-forget: it is queued and consumed at a dispatch boundary of the same or the next activation. Commands wait (bounded) for executor completion with the command mutex released across the wait; while the capture task is between activations, a waiting task may claim the executor token (try-acquire, never blocking the capture task) and serve the queued batch itself under `m_command_mutex`, mutually exclusive with the post-join teardown section of `finish_command()`. When a command leaves the registry empty, the executor signals the drain and the command task drives the bounded scheduler join once (with the mutex released), then closes all connected stream viewers; a join recheck honors a concurrent registration — or queued-but-unexecuted work — by restarting the loop (in the registry-empty-but-queued subcase the ended session's viewers are closed first and the drain is re-armed so the queued work's own command completion re-decides the teardown).

### Capture Scheduling

`VideoController` delegates all capture scheduling to an injected `ICaptureScheduler`. This keeps platform-specific concerns (FreeRTOS tasks, timer ISRs) entirely outside the controller. `start_recording()` calls `m_scheduler.start(interval_ms, callback)` and `stop_recording()` calls `m_scheduler.stop()`.

On ESP32, `CaptureSchedulerEsp32` implements the scheduler using a hardware timer (`TimerHalImpl`) and a FreeRTOS capture task pinned to CPU0 (APP_CPU). The timer ISR sends a task notification to wake the capture task, which invokes the frame callback. This keeps the main loop (CPU1) free for WiFi, web server, and LED management.

`start()` returns `false` if the scheduler is already running (no second task is created), if the timer fails to initialize, or if the capture task cannot be created — every failure is logged and no task handle is stored, so callers fail loudly instead of reporting a producer that will never tick. `stop()` is synchronous: it sets a stop flag, stops the timer, wakes the task, and joins it with a bounded wait (`STOP_JOIN_TIMEOUT_MS`). The task runs one final callback (to process any pending clip closure) before exiting. Cross-task state (`TaskHandle_t`, stop flag) is `std::atomic` so the ISR and task never act on a dangling handle. At the capture task's first activation after a start, a one-time liveness line ("Capture loop started") is logged; its absence after a start identifies a silently dead producer.

### Recording Sequence Diagram

The following diagram shows the continuous recording flow, including normal frame capture and the clip rotation path:

```mermaid
---
title: "Continuous Video Recording Flow"
---
sequenceDiagram
    participant MAIN as CameraRunner<br/>(loop)
    participant CS as CaptureScheduler<br/>Esp32
    participant TMR as TimerHalImpl<br/>(ISR)
    participant TASK as Capture Task<br/>(CPU0)
    participant VC as VideoController
    participant MIC as MicService
    participant MICHAL as MicHal
    participant RS as RecordSink<br/>(bound slot)
    participant ST as StreamSink<br/>(bound slot)
    participant SS as StreamService
    participant CAM as CameraController
    participant ACS as AviClipSession
    participant AVI as AviWriter
    participant SDC as SdController
    participant SD@{ "type" : "database" } as SD Card

    note over MAIN,SD: Recording Start

    MAIN ->> VC : start_recording()
    activate VC
    VC ->> VC : post START_RECORDING
    note right of VC: executed by the executor (capture task<br/>or a waiting command task's serve path) at<br/>an activation boundary — the steps below<br/>run under the executor token
    VC ->> ACS : open()
    ACS ->> AVI : open(path, fps, w, h)
    note right of AVI: Generates 224-byte<br/>AVI header template
    ACS ->> SDC : write_sync(path, header, WRITE)
    activate SDC
    SDC ->> SD : open(WRITE) → write(224 B) → close()
    SD -->> SDC:
    deactivate SDC
    VC ->> MIC : start()
    activate MIC
    MIC ->> MICHAL : start()
    MIC ->> MIC : spawn mic_task
    note right of MIC: mic_task reads I2S samples into<br/>the PSRAM ring buffer continuously#59;<br/>the capture task drains audio at<br/>frame boundaries
    MIC -->> VC : return true
    deactivate MIC
    VC ->> VC : ensure_loop_running()
    note right of VC: skipped when another consumer<br/>(e.g. streaming) already keeps<br/>the loop running
    VC ->> CS : start(interval_ms, callback)
    activate CS
    CS ->> CS : init timer ISR
    CS ->> TASK : xTaskCreatePinnedToCore()
    CS ->> TMR : start()
    deactivate CS
    VC ->> VC : acquire_free_slot() +<br/>bind_slot(id, RecordSink)
    note right of VC: is_recording() is the<br/>registry subscription
    VC -->> MAIN : return true
    deactivate VC

    note over MAIN,SD: Per-Frame Capture Loop

    loop at configured FPS interval

    TMR ->> CS : on_frame_capture()
    CS ->> TASK : vTaskNotifyGiveFromISR()
    activate TASK

    TASK ->> VC : capture_and_dispatch_frame()
    activate VC

    VC ->> CAM : capture_frame()
    CAM -->> VC : SUCCESS

    VC ->> CAM : get_frame()
    CAM -->> VC : JPEG data

    VC ->> VC : iterate registered slots
    note right of VC: frame dispatch over the<br/>consumer registry

    VC ->> RS : on_frame(jpeg, len)
    activate RS
    RS ->> ACS : append_frame(jpeg_data, len)
    activate ACS
    ACS ->> AVI : write_frame(jpeg_data, len)
    note right of AVI: Wraps JPEG as 0x00dc<br/>AVI chunk with padding

    AVI -->> ACS : last_frame_chunk()

    ACS ->> SDC : write_sync(path, chunk, APPEND)
    activate SDC
    SDC ->> SD : open(APPEND) → write(chunk) → close()
    SD -->> SDC:
    deactivate SDC
    deactivate ACS
    deactivate RS

    alt streaming also subscribed
        VC ->> ST : on_frame(jpeg, len)
        activate ST
        ST ->> SS : deliver_frame(jpeg, len)
        deactivate ST
    end

    VC ->> CAM : release_frame()

    note over MAIN,SD: Mic task reads I2S (concurrent, CPU1)

    note over MIC, MICHAL: mic_task loop (runs continuously while recording)<br/>reads I2S samples into the PSRAM ring buffer<br/>via MicHal::read_samples(), applies gain,<br/>and writes to ring buffer

    note over MAIN,SD: Audio drain at frame boundary

    VC ->> MIC : get_audio_chunk(buffer, max_samples)
    activate MIC
    MIC -->> VC : audio samples
    activate VC
    VC ->> ACS : append_audio_chunk(audio, len)
    activate ACS
    ACS ->> AVI : write_audio_chunk(audio, len)
    note right of AVI: Wraps PCM as 0x01wb<br/>AVI audio chunk with padding
    AVI -->> ACS : last_audio_chunk()
    ACS ->> SDC : write_sync(path, chunk, APPEND)
    activate SDC
    SDC ->> SD : open(APPEND) → write(chunk) → close()
    SD -->> SDC:
    deactivate SDC
    deactivate ACS
    deactivate VC
    deactivate MIC

    ACS ->> ACS : frames_recorded++<br/>file_size += chunk.len (written bytes only)

    ACS ->> ACS : check clip limits<br/>(duration, file size)

    alt clip limit reached (auto-rotate)
        VC ->> ACS : close()
        note right of ACS: Appends index,<br/>then seeks to offset 0<br/>to overwrite header
        ACS ->> SDC : write_sync(path, index, APPEND)
        activate SDC
        SDC ->> SD : open(APPEND) → write(idx1) → close()
        SD -->> SDC:
        deactivate SDC
        ACS ->> SDC : write_at_sync(path, 0, patched_hdr)
        activate SDC
        SDC ->> SD : open → seek(0) → write(hdr) → close()
        SD -->> SDC:
        deactivate SDC
        VC ->> ACS : open()
        note right of ACS: New file, new<br/>placeholder header
        ACS ->> SDC : write_sync(path, header, WRITE)
        activate SDC
        SDC ->> SD : open(WRITE) → write(224 B) → close()
        SD -->> SDC:
        deactivate SDC
    end

    deactivate VC
    deactivate TASK

    end

    note over MAIN,SD: Explicit Stop

    MAIN ->> VC : stop_recording()
    activate VC
    VC ->> VC : post STOP_RECORDING
    VC ->> VC : executor: request_close() +<br/>detach_consumer(RecordSink)
    note right of VC: is_recording() false once the<br/>request executes (bounded by<br/>one frame period)#59; start_recording()<br/>rejected until then (clip close pending)
    VC ->> MIC : stop()
    activate MIC
    MIC ->> MIC : clear m_capturing flag
    MIC ->> MIC : join mic_task
    MIC ->> MICHAL : stop()
    MIC -->> VC : return
    deactivate MIC
    alt other consumers keep the loop running
        VC ->> VC : loop keeps running#59;
        note right of VC: clip is finalized by the<br/>next frame callback<br/>(one frame period bound)#59;<br/>start_recording() rejected<br/>until then (clip close pending)
    else last subscriber: teardown
        VC ->> CS : stop()
        activate CS
        CS ->> TMR : stop()
        CS ->> TASK : xTaskNotifyGive()
        CS ->> TASK : join (bounded wait on exit semaphore)
        note right of TASK: stop() blocks until the<br/>task has run its final<br/>callback and exited
        CS -->> VC : return
        deactivate CS
        VC ->> SS : stop_all_streams()
        note right of SS: viewers closed after the join
    end
    deactivate VC

    activate TASK
    TASK ->> VC : capture_and_dispatch_frame()
    activate VC
    VC ->> ACS : close()
    note right of ACS: Appends index,<br/>then seeks to offset 0<br/>to overwrite header
    ACS ->> SDC : write_sync(path, index, APPEND)
    activate SDC
    SDC ->> SD : open(APPEND) → write(idx1) → close()
    SD -->> SDC:
    deactivate SDC
    ACS ->> SDC : write_at_sync(path, 0, patched_hdr)
    activate SDC
    SDC ->> SD : open(READ_WRITE) → seek(0) → write(hdr) → close()
    note right of SD: READ_WRITE preserves<br/>existing content#59; only<br/>the header bytes are<br/>replaced
    SD -->> SDC:
    deactivate SDC
    VC ->> VC : clip finalized
    note right of VC: clip-close-pending cleared
    deactivate VC
    TASK ->> TASK : vTaskDelete()
    deactivate TASK
```

**Clip close blocks frame capture.** While the clip close runs (`AviClipSession::close()`) — appending the index and overwriting the placeholder header — no new frames are captured. The next frame is processed after the clip is fully written and (for auto-rotation) the new clip is opened.

### Executor Command Pipeline Sequence Diagram

All pipeline-state mutation is serialized behind the executor token (`m_executor_active`): command tasks (web transport or serial main-loop) never mutate state directly — they post requests into a bounded request ring and wait (bounded) with `m_command_mutex` released, while the capture task, as the single executor, consumes the queue at activation boundaries. The diagram below traces a command through post, execution, and the drain-driven teardown join, plus the two alternative paths: the serve path (a waiting command task claims the token while the capture task is between activations) and fire-and-forget (a command issued from within `on_frame()`).

```mermaid
---
title: "Executor Command Pipeline — Posting, Execution, and Teardown"
---
sequenceDiagram
    participant CMD as Command Task<br/>(transport /<br/>main-loop task)
    participant RING as Request Queue<br/>(fixed ring of 8)
    participant EXE as Capture Task<br/>(single executor)
    participant CS as ICaptureScheduler
    participant SS as StreamService

    note over CMD,SS: Post (command side, serialized by m_command_mutex)

    CMD ->> CMD : lock m_command_mutex
    CMD ->> RING : write slot + publish<br/>(m_queue_mutex, handoff only)
    CMD ->> RING : m_queued.fetch_add(1)
    CMD ->> CMD : unlock m_command_mutex
    CMD ->> CMD : wait_for_completion()<br/>(m_command_mutex RELEASED across the wait)
    note over CMD: polls the shared completion box<br/>(completion->done, atomic) up to<br/>REQUEST_COMPLETION_TIMEOUT_MS

    note over EXE, RING: Two tasks race for the executor token (m_executor_active):<br/>the capture task at its next activation boundary, or —<br/>only while the capture task is between activations —<br/>the waiting command task's serve path (try-acquire).

    note over CMD,SS: Execute (executor activation boundary)

    EXE ->> EXE : CAS m_executor_active false → true<br/>(token held for the whole activation)
    EXE ->> RING : claim batch: m_queued.exchange(0)<br/>+ snapshot (m_queue_mutex, handoff only)
    EXE ->> EXE : execute each request against<br/>executor-owned state (slot bind/detach,<br/>clip open/close, sink wiring)
    EXE ->> EXE : completion->done = true<br/>(after the whole batch has run)
    alt batch detached the last consumer
        EXE ->> EXE : m_close_viewers_pending = true<br/>m_pipeline_drained = true<br/>(batch-level drain arming)
    end
    EXE ->> EXE : release token<br/>(m_executor_active = false)

    note over CMD,SS: Drain → bounded teardown join (command side)

    CMD ->> CMD : finish_command():<br/>lock m_command_mutex
    CMD ->> CMD : m_pipeline_drained.exchange(false) == true<br/>→ this task owns the join
    CMD ->> CMD : unlock m_command_mutex<br/>(never join under the mutex)
    CMD ->> CS : stop() — bounded task join<br/>(m_command_mutex still released)
    CMD ->> CMD : re-lock m_command_mutex#59;<br/>m_loop_active = false
    alt registry refilled / work re-queued during join
        CMD ->> CMD : restart loop#59; queued subcase closes<br/>ended-session viewers and re-arms<br/>m_pipeline_drained
    else registry still empty
        CMD ->> SS : stop_all_streams()<br/>(m_close_viewers_pending consumed once)
    end

    note over CMD,SS: Serve path (rare: capture task between activations)

    CMD ->> CMD : lock m_command_mutex
    CMD ->> EXE : try-acquire m_executor_active<br/>(never blocks the capture task)
    CMD ->> RING : process_requests() — serve the<br/>queued batch on the command thread
    CMD ->> EXE : release token
    CMD ->> CMD : unlock m_command_mutex

    note over CMD,SS: Fire-and-forget (command issued from on_frame())

    EXE ->> RING : post_request() (t_executor_context)<br/>→ queued, no waiter
    EXE ->> SS : no command task to consume the drain:<br/>executor closes viewers itself at the next<br/>activation boundary (process_pending_viewer_close)#59;<br/>m_pipeline_drained stays armed for the<br/>next command task
```

The concurrent primitives the diagram references:

| Primitive | Kind | Access | Role |
|-----------|------|--------|------|
| `m_executor_active` | `std::atomic<bool>` | Capture task holds it for its whole activation; a waiting command task try-acquires it for the serve path (never blocking the capture task) | Executor token — mutual exclusion for all pipeline-state mutation |
| `m_command_mutex` | `std::mutex` | Command tasks only; the capture task's activation core never takes it | Serializes posting, scheduler start/stop, and the serve path; released across command waits and the teardown join |
| `m_queue_mutex` | `std::mutex` | Posters and the executor's batch claim | Ring handoff only (publish a slot / claim-and-snapshot the batch); never held across waits, joins, or request execution |
| `m_queued` | `std::atomic<int>` | Posters increment; the executor exchanges it to 0 to claim the batch | Publish count of the request ring |
| `m_loop_active` | `std::atomic<bool>` | Command side, under `m_command_mutex` | Capture scheduler running |
| `m_pipeline_drained` | `std::atomic<bool>` | Armed by the executor (batch-level drain arming); consumed exactly once by a command task | Signals a drained registry; the consumer drives the bounded teardown join |
| `m_close_viewers_pending` | `std::atomic<bool>` | Armed by executor paths; read/cleared under `m_command_mutex` or at activation boundaries | Deferred viewer close, consumed exactly once so viewers never hang or get closed twice |
| `ConsumerSlot::used` / `ConsumerSlot::consumer` | atomics per slot | Mutated only by the executor; read lock-free by command tasks | Registry activity queries without locks |
| `completion->done` | `std::atomic<bool>` per request | Executor signals after the batch runs; waiter polls | Bounded command completion |

### Streaming Sequence Diagram

The following diagram shows the live MJPEG streaming flow: an explicit `START_STREAM` starts the capture loop, a browser connects to `/stream`, and each captured frame is delivered to the connected viewer.

```mermaid
---
title: "Live MJPEG Streaming Flow"
---
sequenceDiagram
    participant CLIENT as Client<br/>(browser)
    participant ORCH as SystemOrchestrator
    participant VC as VideoController
    participant ST as StreamSink<br/>(bound slot)
    participant CS as CaptureScheduler<br/>Esp32
    participant TASK as Capture Task<br/>(CPU0)
    participant CAM as CameraController
    participant SS as StreamService
    participant CH as StreamFrameChannel<br/>(per viewer)
    participant RESP as AsyncJpegStream<br/>Response
    participant TCP as AsyncTCP<br/>(client)

    note over CLIENT,TCP: Start preview

    CLIENT ->> ORCH : START_STREAM (cmd=stream_start)
    ORCH ->> VC : start_streaming()
    activate VC
    VC ->> VC : post START_STREAMING
    note right of VC: executed by the executor (capture task<br/>or a waiting command task's serve path) at<br/>an activation boundary — the steps below<br/>run under the executor token
    VC ->> VC : ensure_loop_running()
    note right of VC: starts the loop only when<br/>no consumer is served yet<br/>(reused when recording is active)
    VC ->> CS : start(interval_ms, callback)
    note right of CS: capture loop on,<br/>no clip opened
    VC ->> VC : acquire_free_slot() +<br/>bind_slot(id, StreamSink)
    note right of VC: is_streaming() is the<br/>registry subscription
    VC -->> ORCH : true
    deactivate VC
    ORCH -->> CLIENT : {"result":"ok"}

    note over CLIENT,TCP: Viewer connects

    CLIENT ->> ORCH : GET /stream
    ORCH ->> ORCH : check_basic_auth()
    ORCH ->> ORCH : is_streaming()? (yes)
    ORCH ->> CH : new StreamFrameChannel()
    ORCH ->> SS : start_stream(channel)
    activate SS
    SS ->> CH : push_part(placeholder JPEG part
    note right of CH: well-formed first part#59; the channel<br/>holds bytes at response attach (primed)
    SS -->> ORCH : slot index
    deactivate SS
    ORCH ->> RESP : send_stream_response(channel, boundary, on_end)
    activate RESP
    RESP ->> TCP : framework writes HTTP 200 +<br/>multipart/x-mixed-replace headers
    note right of TCP: the response is attached with send()#59;<br/>the framework drives it entirely

    note over CLIENT,TCP: Frame delivery loop

    loop at configured FPS interval

    TASK ->> VC : capture_and_dispatch_frame()
    activate VC
    VC ->> CAM : capture_frame()
    CAM -->> VC : JPEG frame
    VC ->> VC : iterate registered slots
    note right of VC: frame dispatch over the<br/>consumer registry
    VC ->> ST : on_frame(jpeg, len)
    activate ST
    ST ->> SS : deliver_frame(jpeg, len)
    activate SS
    SS ->> CH : push_part(boundary + headers +<br/>JPEG bytes + footer)
    note right of CH: complete part pushed into the<br/>bounded per-viewer mailbox#59;<br/>dropped when the viewer is slow
    deactivate SS
    deactivate ST
    VC ->> CAM : release_frame()
    VC ->> RESP : (framework poll/ack)
    RESP ->> CH : pull(pending part bytes)
    note right of CH: framework flow control — bytes are<br/>pulled as the client acknowledges,<br/>so no send-buffer truncation
    RESP ->> TCP : chunked transfer-encoding write
    deactivate VC

    end

    note over CLIENT,TCP: Stop preview

    CLIENT ->> ORCH : STOP_STREAM (cmd=stream_stop)
    ORCH ->> VC : stop_streaming()
    VC ->> VC : post STOP_STREAMING
    note right of VC: executor detaches the sink at the next<br/>activation boundary (or via the serve path)<br/>— steps below run under the executor token
    VC ->> VC : detach_consumer(StreamSink)
    alt recording keeps the loop running
        VC ->> VC : queue deferred viewer close
        note over VC,SS: the capture task closes the viewers at the<br/>next frame dispatch (one frame period bound):<br/>process_pending_viewer_close() -> stop_all_streams()#59;<br/>a START_STREAM within the window cancels the close
    else last subscriber: teardown
        VC ->> CS : stop() (only when no consumer remains)
        VC ->> SS : stop_all_streams()
        note right of SS: channels ended and slots freed<br/>after the join
    end
    ORCH -->> CLIENT : {"result":"ok"}
```

The `/stream` handler attaches a real streaming response via `request.send_stream_response()` (an `AsyncAbstractResponse` subclass with chunked transfer-encoding). The transport framework writes the HTTP headers itself, pulls pre-formatted multipart parts from the per-viewer `StreamFrameChannel` as the client acknowledges data, and completes the response when the channel is closed and drained or the client disconnects. Returning from the handler without attaching a response would make the transport emit a `501 Not Implemented` (with `Connection: close`) and kill the stream at birth — the defect this design replaces.

### Per-Frame SD Write Strategy

Frames are written to SD incrementally during recording:

1. Each frame's JPEG data is written immediately via `SdController::write_sync()`.
2. `AviWriter::last_frame_chunk()` provides the formatted AVI chunk for each frame.
3. When audio is enabled, the capture task drains one chunk from the `MicService` ring buffer at the same activation boundary (after the frame is dispatched and released) and writes it via `AviClipSession::append_audio_chunk()` — an additional `write_sync()` transaction per frame.
4. At clip close, the AVI header is patched via `SdController::write_at_sync()` (seek to offset 0, overwrite with patched header). `write_at_sync()` opens the file in `READ_WRITE` mode so existing content is preserved and only the header bytes are replaced — the clip is never truncated.
5. The frame index is appended via `SdController::write_sync()`.

This approach avoids large RAM buffers and enables reasonable clip-close times (~1 SD transaction per frame; ~2 when audio is enabled).

### File Naming

Files are written to the SD card with the pattern:
```
/YYYYMMDD/YYYYMMDD_HHMMSS_<WxH>_<FPS>fps.avi
```

Date and time are derived from the Unix timestamp via `TimeFormatter` (`gmtime_r`-based UTC formatting). If a generated path already exists on the SD card, a serial suffix (`_1`, `_2`, ...) is inserted before the extension via `PathUtils` (through `VideoController::make_unique_path()`), so clips and photos never overwrite an existing file.

### Clip Rotation

When a clip reaches `clip_duration_s` or `max_file_size_mb`, the clip is closed and a new one is opened automatically (unless recording was explicitly stopped). This enables unattended recording without creating unbounded files. When `clip_duration_s` is 0, duration-based rotation is disabled. When `max_file_size_mb` is 0, file-size-based rotation is disabled. If all limits are 0, clips rotate only on explicit stop.

### Photo Capture

`capture_photo()` posts a `TAKE_PHOTO` request into the capture executor; the photo is captured and written to the SD card as a standalone JPEG file at an activation boundary, with the path pattern:
```
/YYYYMMDD/YYYYMMDD_HHMMSS.jpg
```
Returns the file path on success. Photos work while the capture loop is running (recording and/or streaming): the executor serializes the photo against lifecycle commands and frame activations, and the SD write runs in executor context alongside the recording/streaming I/O. The serving activation is a pure service pass, so a photo during active capture skips that activation's frame for consumers. While the loop is idle, the photo request starts the loop for the photo and the drain tears it back down after completion. The caller (e.g. `SystemOrchestrator::handle_take_photo()`) builds the base path from the Unix timestamp via `TimeFormatter` and resolves collisions via `VideoController::make_unique_path()` before calling `capture_photo()`.

Before writing, `capture_photo()` extracts the parent directory from the path via `PathUtils::extract_parent_dir()` and creates it on the SD card (mirroring `AviClipSession::open()`). This ensures the first photo of a new day succeeds even when its `/YYYYMMDD` directory does not yet exist.

### Init Signature

The `init()` method accepts validated pixel dimensions directly:

```c++
bool init(const ConfigData::VideoConfig& config,
          uint16_t width, uint16_t height);
```

Width and height come from `build_camera_config()` (called in `CameraRunner::init()` before `VideoController::init()`). This decouples `VideoController` from resolution string parsing and makes it compatible with future mode switching.

### Testability

Fully testable on native via `MockCameraHal`, `MockSdCardHal`, `MockCaptureScheduler`, and `MockLogBackend`. Tests cover state transitions, frame capture, clip rotation, error handling, streaming preview (frame delivery to a mock `IStreamService` without SD writes), and `build_camera_config()` resolution mapping. In native tests, `MockCaptureScheduler::on_frame_capture()` invokes the frame callback synchronously, replacing the FreeRTOS task + timer ISR used on ESP32.

---

## AviWriter

**Files**: `include/avi_writer.h`, `src/avi_writer.cpp`

### Responsibility

A format-only utility class that builds AVI file structures in memory. Does not perform any I/O — callers extract the formatted bytes through accessor methods and handle file writing through their own I/O layer.

### AVI File Layout

Video-only (single-stream) layout:
```
RIFF header
└─ LIST hdrl
   ├─ avih (main AVI header)
   └─ LIST strl
      ├─ strh (video stream header: MJPEG, FPS)
      └─ strf (BITMAPINFOHEADER)
└─ LIST movi
   └─ Frame chunks (0x00dc + size + JPEG data + DWORD padding)
└─ idx1 (frame index: chunk ID, flags, offset, size per frame)
```

Dual-stream layout (after `open_audio()`): the header grows to two `LIST strl`
blocks (video + PCM audio stream with a `strh` and a WAVEFORMATEX `strf`),
`movi` carries interleaved audio chunks (`0x01wb` + size + PCM data + padding)
alongside the frame chunks, and `idx1` contains entries for both chunk types.

### Lifecycle

```
open() → [open_audio()] → write_frame() / write_audio_chunk() × N → close()
```

- `open(path, fps, width, height)` — generates a 224-byte AVI header template (video-only) or, when `open_audio()` follows before the first `write_frame()`, a 336-byte dual-stream header.
- `open_audio(sample_rate, bits_per_sample, channels)` — enables the audio stream; must be called after `open()` and before the first frame or audio chunk is written. On failure the writer continues in video-only mode.
- `write_frame(jpeg_data, jpeg_len)` — formats a JPEG frame as an AVI chunk with DWORD-aligned padding.
- `write_audio_chunk(audio_data, audio_len)` — formats PCM data as an AVI audio chunk (`0x01wb`) with DWORD-aligned padding.
- `close()` — patches the header with final frame count and file size, builds the combined frame + audio index.

### Key Design Points

- The AVI header is generated once at `open()` (plus `open_audio()`) and patched at `close()` with final statistics (RIFF size, frame count, movi list size).
- Each frame chunk includes an 8-byte header (0x00dc marker + data size), the JPEG data, and 0-3 bytes of zero-padding for DWORD alignment; audio chunks use the same 8-byte chunk header scheme with the 0x01wb marker.
- The index (`idx1`) accumulates 16-byte entries in RAM (one per frame and per audio chunk).

### Testability

Pure format logic with no hardware or I/O dependencies. Tests verify every byte of the AVI header, chunk format, DWORD alignment, index structure, and edge cases.

---

## Application Layer

**Files**: `include/camera_runner.h`, `src/camera_runner.cpp`, `src/main.cpp`

The application layer is organized around `CameraRunner`, a singleton class that owns all application objects and drives the setup/loop lifecycle. `main.cpp` is trivial — it just delegates to `CameraRunner::init()` and `CameraRunner::loop()`.

`CameraRunner` encapsulates:
1. **Core services** — `RealTimeService`, `SerialHalImpl`, `LoggingService`, `ConfigService`, `CameraController`, `VideoController`, `SdController`, `PlatformInitializer`.
2. **Audio services** — `MicHalImpl`, `MicService` (created when `video.audio_enabled` is set; the mic task is spawned only while recording runs).
3. **Network & command services** — `WifiService`, `WebServerService`, `CommandHandler`, `WebCommandTransport`, `SerialCommandTransport`, `StreamService`, `SystemOrchestrator`.
4. **Hardware peripheral manager** — `HardwarePeripheralManagerImpl` (created internally, no injection).

All objects are private members of the `CameraRunnerImpl` singleton. The `SdController` callback is a lambda that captures `this` and delegates to `hw_periph.cs_signal()`.

### Shared Pin Protocol

On the ESP32S3 Sense platform, GPIO 21 is shared between the LED (active LOW) and the SD card chip-select (active LOW). `IHardwarePeripheralManager` provides the abstract interface for this arbitration, and `HardwarePeripheralManagerImpl` implements it using a FreeRTOS mutex. The `SdController` callback delegates to `IHardwarePeripheralManager::cs_signal()`, and the LED update is driven by `IHardwarePeripheralManager::update_led()`.

### Initialization Sequence

1. **Platform init** — `PlatformInitializer::init()` configures ESP-IDF and basic hardware.
2. **LED init** — GPIO 21 configured as output via `IHardwarePeripheralManager::setup_shared_pin()`, LED set to OFF via `LedStateMachine`.
3. **SD card init (optional)** — `SdController::init_card()` mounts the SD card. A missing card (`NO_SD_CARD`) or a failed initialization (`HW_INIT_FAILURE`) does not abort boot: the failure is logged and the system proceeds in streaming-only degraded mode (see [SD-Optional Boot and Degraded Mode](#sd-optional-boot-and-degraded-mode)).
4. **Config load** — Compiled-in defaults are overlaid from NVS (`ConfigService::load_nvs()`, using a saved config blob when its schema version matches), then from `/config.ini` on the SD card when readable (`ConfigService::load_sd()`). Precedence: defaults < NVS < SD file.
5. **Camera init** — Builds a `ResolvedCameraParams` from `CameraImageConfig` (resolution + JPEG quality from config) via `build_camera_config()`, which maps the resolution string to framesize/dimensions. The camera controller then clamps the config against `CameraHal::get_capabilities()` at init time.
6. **Video init** — When `video.audio_enabled` is set, `MicService::init()` runs first (I2S PDM driver install via `MicHalImpl`); a failure is logged and boot continues with audio disabled. `VideoController::init()` then receives the `[video]` config section plus the validated width/height from the camera config step, computes the per-frame audio chunk size, and (on ESP32) the capture task is created and pinned to CPU0.
7. **Stream init** — `StreamService::init(max_streams)` configures the concurrent stream slot count; `VideoController::set_stream_service(&stream_service)` wires frame delivery.
8. **WiFi init** — `WifiService::init()` connects to STA when an SSID is configured (with a timeout); with the blank default SSID it starts AP mode directly.
9. **Web route registration** — `SystemOrchestrator::init()` registers all command handlers and the `/stream` route, `SerialCommandTransport` is added to the `CommandHandler`, and `WebCommandTransport::register_routes()` wires the `/status` and `/control` endpoints. `WebServerService::init()` then registers the `/` landing page route and starts the HTTP server. All routes attach to the route table before the server begins listening: `WebServerHalImpl` buffers registrations made before the server exists and attaches them before `begin()`.
10. **Serial transport init** — `SerialCommandTransport::init(115200)` initialises the UART command interface. The transport is registered with `CommandHandler` via `add_transport()`.
11. **SD logging init** — The `SerialLogBackend` attaches to the `MultiLogBackend` first (at the top of `init()`), so boot messages reach the console. When `[logging] sd_enabled` is not `false` and the card is usable, the `SdLogWriter` is constructed after the config load: mode `true` attaches it to the `MultiLogBackend` immediately; mode `after_set_time` attaches it from `loop()` the first time `ITimeService::is_time_set()` reports the wall clock set (then logs and flushes one line so `/logs` serves data immediately); mode `false` never constructs it. With no card the sink is never constructed, leaving serial-only logging.

### Main Loop

The `loop()` function runs on regular intervals to tick the major services to handle commands, LED state, and web requests. `VideoController` frame capture is driven by a hardware timer ISR and a dedicated FreeRTOS task.

```
loop():
  1. Tick CommandHandler (polls command transports, dispatches commands)
  2. Tick SystemOrchestrator (schedule evaluation, mode transitions)
  3. Tick LedStateMachine → apply LED state via IHardwarePeripheralManager
  4. Periodic heartbeat log (core temperature reading)
  5. Open the after_set_time SD-logging gate once the wall clock is set;
     every second, tick MultiLogBackend → flush/rotate the SD log sink
```

---

## Behavioral Workflows

This section captures end-to-end interaction sequences between major system components. Each diagram focuses on a specific runtime scenario and shows how the layered architecture (HAL → Service → Orchestration) collaborates to fulfill the request.

### Command Handling via Web Transport

This workflow covers two phases: **registration** (one-time wiring at startup) and **runtime dispatch** (an HTTP request arrives and triggers a command).

**Registration phase** — `SystemOrchestrator` registers command handler callbacks with `CommandHandler`, then `WebCommandTransport` wires the HTTP routes for `/status` and `/control` on `WebServerHal`. The async server calls these route callbacks when matching requests arrive — no polling needed.

**Runtime dispatch** — A client sends `GET /control?cmd=start` to the ESP32. The `AsyncWebServer` (inside `WebServerHalImpl`) receives the request and invokes the registered lambda, which forwards to `WebCommandTransport` for auth checking and command mapping, then calls `CommandHandler::dispatch()`. The dispatcher finds the `START_RECORDING` handler (registered by `SystemOrchestrator`), executes it, and the response flows back through the same chain as a JSON HTTP response.

**File-listing dispatch** — A second dispatch example shows the `cmd=files` request mapping to `LIST_FILES` (0x40), the handler registered by `FileService` rather than `SystemOrchestrator`. `LIST_FILES` is also subject to the config-command restricted-on-web policy: with no web password configured it is refused with `401` before dispatch.

**Reboot dispatch** — A third dispatch example covers the maintenance commands: `cmd=version` maps to `GET_VERSION` (0x50) and returns the build identity as JSON, while `cmd=reboot` maps to `REBOOT` (0x51). Like `LIST_FILES`, `REBOOT` is subject to the restricted-on-web policy: with no web password configured it is refused with `UNAUTHORIZED` before dispatch. When authorized, the handler schedules the restart on the injected `hal::RestartHal` (a one-shot timer with a 500 ms margin) and returns `SUCCESS`, or `INTERNAL_ERROR` if the restart could not be scheduled, so the HTTP response is delivered before the device restarts — the restart itself never runs inside the request handler.

```mermaid
---
title: "Command Registration & Web Dispatch Flow"
---
sequenceDiagram
    %% ==================================================================
    %% Participant declarations
    %% ==================================================================
    participant MAIN as CameraRunner<br/>init
    participant ORCH as SystemOrchestrator
    participant CMDH as CommandHandler
    participant WCT as WebCommandTransport
    participant FS as FileService
    participant WSH as WebServerHalImpl
    participant HTTP_CLIENT as HTTP Client<br/>(Browser)

    %% ==================================================================
    %% Registration phase (one-time, during setup())
    %% ==================================================================
    note over MAIN,HTTP_CLIENT: Registration Phase (setup)

    MAIN ->> ORCH : init()
    activate ORCH

    ORCH ->> CMDH : register_handler(GET_STATUS, fn)
    activate CMDH
    CMDH -->> ORCH : ok
    deactivate CMDH

    ORCH ->> CMDH : register_handler(START_RECORDING, fn)
    activate CMDH
    CMDH -->> ORCH : ok
    deactivate CMDH

    ORCH ->> CMDH : register_handler(STOP_RECORDING, fn)
    ORCH ->> CMDH : register_handler(TAKE_PHOTO, fn)
    ORCH ->> CMDH : register_handler(SET_TIME, fn)
    ORCH ->> CMDH : register_handler(GET_CONFIG, fn)
    ORCH ->> CMDH : register_handler(SET_CONFIG, fn)
    ORCH ->> CMDH : register_handler(GET_CONFIG_VALUE, fn)
    ORCH ->> CMDH : register_handler(SET_CONFIG_VALUE, fn)
    ORCH ->> CMDH : register_handler(GET_VERSION, fn)
    ORCH ->> CMDH : register_handler(REBOOT, fn)

    ORCH -->> MAIN : return
    deactivate ORCH

    MAIN ->> WCT : register_routes(password)
    activate WCT

    WCT ->> WSH : on("/status", GET, [this](IRequestRef& req) { handle_status(req)#59; })
    activate WSH
    note right of WSH: Lambda captures this —<br/>no static trampoline
    WSH -->> WCT : ok
    deactivate WSH

    WCT ->> WSH : on("/control", GET, [this](IRequestRef& req) { handle_control(req)#59; })
    activate WSH
    note right of WSH: Same pattern for<br/>/control route
    WSH -->> WCT : ok
    deactivate WSH

    MAIN ->> FS : init(web_server_hal, password)
    activate FS

    FS ->> CMDH : register_handler(LIST_FILES, fn)
    activate CMDH
    CMDH -->> FS : ok
    deactivate CMDH

    FS ->> WSH : on("/files", GET, ...) + on("/download", GET, ...)
    FS ->> WSH : on("/logs", GET, ...) + on("/log", GET, ...)
    activate WSH
    note right of WSH: All four routes attach<br/>before the server starts
    WSH -->> FS : ok
    deactivate WSH

    FS -->> MAIN : return
    deactivate FS

    WCT -->> MAIN : return
    deactivate WCT

    %% ==================================================================
    %% Runtime dispatch phase
    %% ==================================================================
    note over MAIN,HTTP_CLIENT: Runtime Dispatch (async callback)

    HTTP_CLIENT ->> WSH : HTTP GET /control?cmd=start
    note right of WSH: AsyncWebServer receives<br/>request and invokes the<br/>registered lambda callback

    %% AsyncWebServer calls the lambda directly — no handle_client() polling
    WSH ->> WCT : handle_control(request_ref)
    activate WCT
    note right of WCT: Lambda creates AsyncRequestRef<br/>and forwards to WCT

    %% Auth check
    WCT ->> WCT : check_auth(request)
    note right of WCT: request.auth_header()<br/>vs configured password

    %% Dispatch command
    WCT ->> CMDH : dispatch(START_RECORDING, payload, len, response, &responseLen)
    activate CMDH

    %% CommandHandler finds the matching registered handler
    CMDH ->> CMDH : Look up START_RECORDING<br/>in handler table

    %% Execute the handler (lambda capturing SystemOrchestrator)
    CMDH ->> ORCH : handle_start_recording()
    activate ORCH

    %% Delegate to VideoController
    ORCH ->> ORCH : m_video.start_recording()
    note right of ORCH: Posts START_RECORDING#59; the<br/>executor opens the clip, starts<br/>the capture loop if needed, and<br/>binds a RecordSink slot

    ORCH -->> CMDH : return SUCCESS
    deactivate ORCH

    CMDH -->> WCT : return SUCCESS
    deactivate CMDH

    %% Build and send JSON response
    WCT ->> WCT : Build JSON response<br/>{"result":"ok"}
    WCT ->> WSH : send(200, "application/json", json)
    activate WSH
    WSH -->> HTTP_CLIENT : HTTP 200 {"result":"ok"}
    deactivate WSH

    WCT -->> WSH : return
    deactivate WCT

    WSH -->> MAIN : return

    %% ==================================================================
    %% Runtime dispatch phase — file listing
    %% ==================================================================
    note over MAIN,HTTP_CLIENT: Runtime Dispatch (file listing)

    HTTP_CLIENT ->> WSH : HTTP GET /control?cmd=files&dir=/logs&start=0
    note right of WSH: Same route callback as<br/>the first dispatch example

    WSH ->> WCT : handle_control(request_ref)
    activate WCT

    %% Auth check + restricted-on-web policy
    WCT ->> WCT : check_auth(request)
    note right of WCT: LIST_FILES is restricted on web:<br/>refused 401 when no password set

    %% Dispatch command
    WCT ->> CMDH : dispatch(LIST_FILES, payload, len, response, &responseLen)
    activate CMDH

    %% CommandHandler finds the matching registered handler
    CMDH ->> CMDH : Look up LIST_FILES<br/>in handler table

    %% Execute the handler (registered by FileService)
    CMDH ->> FS : handle_list_files(payload)
    activate FS

    FS ->> FS : Validate path & allowlist<br/>(dir, start) → build one<br/>listing page, flag active clip
    note right of FS: SD access is single-transaction,<br/>CS-arbitrated via SdController

    FS -->> CMDH : return listing JSON<br/>(response buffer)
    deactivate FS

    CMDH -->> WCT : return SUCCESS
    deactivate CMDH

    %% Build and send JSON response
    WCT ->> WSH : send(200, "application/json", json)
    activate WSH
    WSH -->> HTTP_CLIENT : HTTP 200 {listing JSON}
    deactivate WSH

    WCT -->> WSH : return
    deactivate WCT

    WSH -->> MAIN : return
```

The diagram illustrates the complete round-trip:

1. **Registration** — `SystemOrchestrator` registers handler lambdas with `CommandHandler` for each `CommandCode`. Only then does `WebCommandTransport::register_routes()` wire the HTTP endpoints, and `FileService::init()` register the `LIST_FILES` (0x40) handler plus the file routes (`/files`, `/download`, `/logs`, `/log`) before the server starts serving. This ordering ensures that by the time a request arrives, every handler is in the dispatch table.
2. **Request arrival** — The `AsyncWebServer` (inside `WebServerHalImpl`) receives the HTTP request and invokes the registered lambda for `/control`, which forwards to `WebCommandTransport::handle_control(request)`.
3. **Lambda dispatch** — The lambda creates an `AsyncRequestRef` wrapping the `AsyncWebServerRequest` and passes it to `WebCommandTransport::handle_control()`.
4. **Authentication** — If a web password is configured, `check_auth()` validates the `Authorization` header against it. Unauthenticated requests receive a `401` response immediately.
5. **Command mapping & dispatch** — `map_cmd_string()` translates the `cmd` query parameter (e.g., `"start"` → `START_RECORDING`, `"files"` → `LIST_FILES`) into the corresponding `CommandCode`. `LIST_FILES` is additionally restricted on web: with no web password configured it is refused with `401` before dispatch (parity with the config-command policy). `dispatch_and_respond()` calls `CommandHandler::dispatch()`, which scans its handler table and invokes the matching `CommandHandlerFn` lambda.
6. **Handler execution** — The lambda (capturing the `SystemOrchestrator`) calls the appropriate domain method (e.g., `handle_start_recording()` → `m_video.start_recording()`).
7. **Response** — The `CommandResult` is serialised into a JSON response and sent back through the HTTP chain.

**Note on transport models:** `WebCommandTransport` uses a **push** model — the dispatch happens inline within the HTTP route callback, not through the `CommandHandler::tick()` polling loop. `SerialCommandTransport` uses a **poll** model — line accumulation happens inside `has_request()`, and `CommandHandler::tick()` drives the poll-response-dispatch cycle for all registered poll-based transports.

### OTA Capture Quiesce and Clip Finalization

`CameraRunnerImpl::init()` injects `OtaService::set_quiesce_callback()` with a callback bound to `VideoController`: it calls `stop_recording()` and `stop_streaming()` in order, then returns `!is_capture_active()`. No new capture-pipeline mode is introduced, and SD arbitration is unchanged: `SdController` and `IHardwarePeripheralManager` serialize SD access (including the shared CS/LED pin), `SdLogWriter` writes only to SD, and the capture task remains the sole producer of clip frames.

On the first accepted body chunk of `POST /firmware`, `OtaService` checks Basic auth and `content_length()` against `hal::OtaCapabilities::max_image_size` before invoking the quiesce callback exactly once, synchronously and strictly before `OtaHal::begin()`. Unauthorized or oversized requests are rejected without quiescing capture. Both `stop_recording()` and `stop_streaming()` are executor-queued synchronous commands: the capture task finalizes the active AVI clip (appending `idx1` and overwriting the placeholder header at offset 0 with patched RIFF/hdrl/movi sizes and frame counts) and `StreamService::stop_all_streams()` closes connected viewers as the pipeline drains. The callback returns only after clip finalization and with no frame consumer left, so capture SD writes never overlap OTA flash writes; TCP flow control back-pressures the upload sender during this bounded stop.

If quiesce fails, `OtaService` sends `503` and aborts without calling `OtaHal::begin()`; if `OtaHal::begin()` or a later stage fails, `OtaHal::abort()` is called and OTA state resets to `error`. An aborted or failed upload never resumes capture automatically — the user restarts recording or streaming explicitly. A successful upload sends `200` JSON with the build identity and schedules a deferred reboot; `OtaService::confirm_boot()` cancels rollback after the next healthy boot.

```mermaid
---
title: "OTA Capture Quiesce Sequence"
---
sequenceDiagram
    participant CLIENT as HTTP Client
    participant OTA as OtaService
    participant RUNNER as CameraRunnerImpl<br/>quiesce callback
    participant VIDEO as VideoController
    participant CAP as Capture Task<br/>+ AviClipSession
    participant STREAM as StreamService
    participant HAL as OtaHal

    CLIENT ->> OTA : POST /firmware (first body chunk)
    OTA ->> OTA : auth + content_length() checks
    alt auth or size rejected
        OTA -->> CLIENT : 401 / 413 (capture untouched)
    else accepted
        OTA ->> RUNNER : m_quiesce()
        RUNNER ->> VIDEO : stop_recording()
        VIDEO ->> CAP : STOP_RECORDING
        CAP ->> CAP : request_close() and detach record sink
        CAP -->> VIDEO : completion
        VIDEO ->> VIDEO : finish_command() joins scheduler
        CAP ->> CAP : final callback: append idx1, patch header
        RUNNER ->> VIDEO : stop_streaming()
        VIDEO ->> STREAM : stop_all_streams() closes viewers
        RUNNER -->> OTA : !is_capture_active()
        alt quiesce failed
            OTA -->> CLIENT : 503 (no begin, no auto-resume)
        else capture inactive
            OTA ->> HAL : begin(declared_size)
            OTA ->> HAL : write_chunk() x N
            OTA ->> HAL : finish()
            OTA -->> CLIENT : 200 JSON with version
        end
    end
```

---

## Testing Strategy

### Environments

| Environment | Platform | Purpose | Test Filter |
|------------|----------|---------|-------------|
| `native` | Host (macOS/Linux) | Unit tests for all pure logic | `native/*` |
| `seeed_xiao_esp32s3_test` | ESP32 | Hardware integration tests | `hardware/*` |

### Test Structure

Tests live under `test/` in environment-specific subfolders:

```
test/
  native/                           ← Native unit tests (Unity framework)
    test_avi_clip_session/          ← AVI clip session tests
    test_avi_writer/                ← AVI container format tests
    test_camera_controller/         ← Camera lifecycle tests
    test_command_handler/           ← Command dispatch framework
    test_config_service/            ← ConfigService loading & defaults
    test_file_service/              ← FileService path validation & routes
    test_ini_parser/                ← INI parser including video config
    test_led_state_machine/         ← LED state machine tests
    test_log_level_parser/          ← LogLevel name mapping (aliases, default)
    test_logging_service/           ← Logging output tests
    test_mic_service/               ← MicService lifecycle, ring buffer, gain tests
    test_multi_log_backend/         ← MultiLogBackend registration & fan-out tests
    test_request_arg_store/         ← Per-request query-parameter stable storage
    test_sd_controller/             ← SD write controller tests
    test_sd_log_writer/             ← SD log sink filtering & retention tests
    test_serial_command_transport/  ← Serial line parsing & command dispatch
    test_stream_frame_channel/      ← Stream frame part buffering tests
    test_stream_service/            ← StreamService slot/delivery tests
    test_system_orchestrator/       ← System orchestrator commands
    test_time_service/              ← Time service tests
    test_video_controller/          ← Video recording orchestration
    test_web_command_transport/     ← Web command route registration & dispatch
    test_web_server_service/        ← WebServerService auth & index route tests
    test_wifi_service/              ← WiFi lifecycle tests
    test_time_formatter/            ← TimeFormatter UTC formatting
    test_path_utils/                ← PathUtils collision avoidance
  hardware/                         ← ESP32 integration tests
    test_timer_hal_impl/            ← TimerHalImpl periodic ISR behavior
    test_capture_scheduler_esp32/   ← CaptureSchedulerEsp32 task/timer lifecycle
    test_hardware_peripheral_manager/ ← HardwarePeripheralManagerImpl GPIO/LED/temperature
    test_nvs_hal_impl/              ← NvsHalImpl persistence on real NVS flash
    test_sd_card_hal_impl/          ← Real SD card open-mode semantics
    test_video_controller_esp32/    ← End-to-end AVI clip recording
  mocks/
    native_mocks/                   ← Mock HAL classes + mock Arduino
    embedded_mocks/                 ← Mocks for ESP32 test env
    test_utils/                     ← Shared test utilities
  e2e/                              ← pytest end-to-end suite against a live device (owner: README.md)
```

Each suite under `native/` and `hardware/` is a subfolder with a `test_` prefix containing one or more implementation files, but always a single `main()` function that gathers and runs all tests. Tests use the Unity framework.

### Running Tests

```bash
source ~/.platformio/penv/bin/activate

# Run all native unit tests
pio test -e native

# Run a specific test suite
pio test -e native -f native/test_camera_controller

# Run hardware integration tests (requires board connected)
pio test -e seeed_xiao_esp32s3_test
```

### Testing Guidelines

- **Logical/control-level components** (state machines, arbitrators, time calculations) → test in the `native` environment with mock HALs.
- **Components that interface directly with hardware** → test in the `seeed_xiao_esp32s3_test` environment.
- **Mocks and shared test utilities** → place in the appropriate subfolder under `test/mocks/`.

---

## PlatformIO Environments

| Environment | Platform | Purpose | Key Flags |
|------------|----------|---------|-----------|
| `seeed_xiao_esp32s3` | espressif32 | Production firmware build & flash | `-DCAMERA_MODEL_XIAO_ESP32S3` |
| `seeed_xiao_esp32s3_debug` | espressif32 | Debug build with USB-JTAG | Adds `-DARDUINO_USB_MODE=1 -DARDUINO_USB_CDC_ON_BOOT=1 -DDEBUG_MODE` |
| `seeed_xiao_esp32s3_test` | espressif32 | Hardware integration tests | Extends target env; `lib_extra_dirs = test/mocks`; `test_build_src = yes`; `build_src_filter = +<*> -<main.cpp>` |
| `native` | native | Host unit tests | `-DUNIT_TESTING -I include -I test` |
