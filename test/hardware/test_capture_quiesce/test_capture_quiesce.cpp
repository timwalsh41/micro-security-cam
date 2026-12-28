#include <Arduino.h>
#include <unity.h>
#include "hal/camera_hal_impl.h"
#include "hal/sd_card_hal_impl.h"
#include "hal/timer_hal_impl.h"
#include "hal/serial_hal_impl.h"
#include "hal/serial_log_backend.h"
#include "hal/gpio_hal.h"
#include "camera_controller.h"
#include "video_controller.h"
#include "capture_scheduler_esp32.h"
#include "time_service.h"
#include "logging_service.h"
#include "sd_controller.h"
#include "stream_service.h"
#include "stream_frame_channel.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include <cstdint>
#include <cstring>
#include <memory>

/**
 * @file test_capture_quiesce.cpp
 * @brief Embedded integration test for OTA capture quiesce and clip finalization.
 *
 * Runs the full recording/streaming stack with real HALs and a real
 * capture scheduler, invokes the quiesce logic wired by CameraRunnerImpl,
 * and checks that the AVI clip on SD has a patched header and complete idx1
 * index with no SD writes afterwards. Ignored on a board without an SD card,
 * camera or PSRAM.
 */

/** Recording interval at 5 fps. */
static constexpr uint16_t RECORD_FPS = 5;

/** Recording duration before quiesce, in milliseconds. */
static constexpr uint32_t RECORD_DURATION_MS = 2000;

/** Observation window after quiesce (several frame intervals). */
static constexpr uint32_t NO_SD_WRITES_WAIT_MS = 1000;

/** Upper bound on clip size read back (PSRAM-backed). */
static constexpr size_t MAX_CLIP_BYTES = 1024u * 1024u;

/** Video-only AVI header size (no audio stream). */
static constexpr size_t VIDEO_ONLY_HEADER_SIZE = 224;

/** Patched LIST hdrl size for a video-only AVI. */
static constexpr uint32_t HDRL_LIST_SIZE_VIDEO_ONLY = 192;

/** Size of one idx1 entry. */
static constexpr size_t INDEX_ENTRY_SIZE = 16;

/** AVIIF_KEYFRAME flag used by AviWriter for each index entry. */
static constexpr uint32_t AVIIF_KEYFRAME = 0x10;

/**
 * @brief Fixture wiring recording and streaming with real HALs.
 */
struct QuiesceFixture
{
    hal::SerialHalImpl serial_hal;
    hal::SerialLogBackend log_backend;
    RealTimeService time;
    LoggingService logger;
    hal::SdCardHalImpl sd_hal;
    SdController sd_ctrl;
    hal::CameraHalImpl camera_hal;
    CameraController camera_ctrl;
    hal::TimerHalImpl timer_hal;
    CaptureSchedulerEsp32 scheduler;
    StreamService stream_service;
    VideoController video;

    QuiesceFixture()
        : serial_hal(115200)
        , log_backend(serial_hal)
        , logger(log_backend, time)
        , sd_hal(hal::SD_CS_PIN)
        , sd_ctrl(time, sd_hal)
        , camera_ctrl(camera_hal)
        , scheduler(timer_hal)
        , stream_service(logger)
        , video(camera_ctrl, sd_ctrl, time, logger, scheduler)
    {
        stream_service.init(2);
        video.set_stream_service(&stream_service);
    }
};

/**
 * @brief Reads a little-endian uint32 from a clip buffer.
 *
 * @param ptr Pointer to four bytes.
 * @return Decoded value.
 */
static uint32_t read_u32_le(const uint8_t* ptr)
{
    return static_cast<uint32_t>(ptr[0])
           | (static_cast<uint32_t>(ptr[1]) << 8)
           | (static_cast<uint32_t>(ptr[2]) << 16)
           | (static_cast<uint32_t>(ptr[3]) << 24);
}

/**
 * @brief Mirrors the quiesce callback wired in CameraRunnerImpl::init().
 *
 * @param video Video controller whose capture pipeline is quiesced.
 * @return true when no frame consumers remain active.
 */
static bool quiesce_capture(VideoController& video)
{
    video.stop_recording();
    video.stop_streaming();
    return !video.is_capture_active();
}

/**
 * @brief Asserts that a clip has a finalized AVI header and index.
 *
 * Checks the patched RIFF/hdrl/movi sizes, frame counts and a complete
 * idx1 table with one keyframe entry per recorded frame; an unfinalized
 * placeholder header (zero sizes/counts and no idx1) fails these checks.
 *
 * @param buf  Buffer holding the whole clip.
 * @param size Clip length in bytes.
 */
static void assert_finalized_avi(const uint8_t* buf, size_t size)
{
    TEST_ASSERT_GREATER_OR_EQUAL(
        VIDEO_ONLY_HEADER_SIZE + 8 + INDEX_ENTRY_SIZE, size);
    TEST_ASSERT_TRUE(size < MAX_CLIP_BYTES);
    TEST_ASSERT_EQUAL_MEMORY("RIFF", buf, 4);
    TEST_ASSERT_EQUAL_MEMORY("AVI ", buf + 8, 4);
    TEST_ASSERT_EQUAL_MEMORY("LIST", buf + 12, 4);
    TEST_ASSERT_EQUAL_MEMORY("hdrl", buf + 20, 4);
    TEST_ASSERT_EQUAL_MEMORY("LIST", buf + 212, 4);
    TEST_ASSERT_EQUAL_MEMORY("movi", buf + 220, 4);

    // Patched header: RIFF size covers the entire file minus 8 bytes.
    TEST_ASSERT_EQUAL_UINT32(size - 8, read_u32_le(buf + 4));
    TEST_ASSERT_EQUAL_UINT32(HDRL_LIST_SIZE_VIDEO_ONLY, read_u32_le(buf + 16));

    const uint32_t avih_frames = read_u32_le(buf + 48);
    const uint32_t strh_frames = read_u32_le(buf + 140);
    TEST_ASSERT_GREATER_OR_EQUAL(3u, avih_frames);
    TEST_ASSERT_EQUAL_UINT32(avih_frames, strh_frames);

    const size_t index_bytes =
        static_cast<size_t>(avih_frames) * INDEX_ENTRY_SIZE;
    const size_t idx_offset = size - (8 + index_bytes);
    TEST_ASSERT_GREATER_THAN(VIDEO_ONLY_HEADER_SIZE, idx_offset);
    TEST_ASSERT_EQUAL_MEMORY("idx1", buf + idx_offset, 4);
    TEST_ASSERT_EQUAL_UINT32(index_bytes, read_u32_le(buf + idx_offset + 4));

    // LIST movi size = 4 ("movi") + aligned frame chunks.
    TEST_ASSERT_EQUAL_UINT32(
        size - VIDEO_ONLY_HEADER_SIZE - 4 - 8 - index_bytes,
        read_u32_le(buf + 216));

    uint32_t previous_offset = 0;
    for (uint32_t i = 0; i < avih_frames; i++)
    {
        const uint8_t* entry =
            buf + idx_offset + 8 + i * INDEX_ENTRY_SIZE;
        TEST_ASSERT_EQUAL_MEMORY("00dc", entry, 4);
        TEST_ASSERT_EQUAL_UINT32(AVIIF_KEYFRAME, read_u32_le(entry + 4));
        const uint32_t offset = read_u32_le(entry + 8);
        TEST_ASSERT_GREATER_THAN(previous_offset, offset);
        TEST_ASSERT_GREATER_THAN(0u, read_u32_le(entry + 12));
        previous_offset = offset;
    }
}

/**
 * @brief Quiescing recording and streaming finalizes the AVI clip and
 *        leaves capture inactive with no further SD writes.
 */
void test_quiesce_finalizes_clip_and_stops_sd_writes()
{
    QuiesceFixture f;

    if (f.sd_ctrl.init_card() != hal::SdInitResult::SUCCESS)
    {
        TEST_IGNORE_MESSAGE("No SD card present");
    }

    CameraImageConfig img_cfg;
    img_cfg.resolution = "VGA";
    img_cfg.jpeg_quality = 10;
    ResolvedCameraParams params = build_camera_config(img_cfg, f.logger);
    if (f.camera_ctrl.init(params) != hal::CameraInitResult::SUCCESS)
    {
        TEST_IGNORE_MESSAGE("Camera not available");
    }

    const ResolvedCameraParams& applied = f.camera_ctrl.get_params();
    ConfigData::VideoConfig video_cfg;
    video_cfg.fps = RECORD_FPS;
    video_cfg.clip_duration_s = 60;
    video_cfg.max_file_size_mb = 0;
    video_cfg.jpeg_quality = 10;
    video_cfg.audio_enabled = false;
    TEST_ASSERT_TRUE(f.video.init(video_cfg, applied.width, applied.height));

    auto viewer = std::make_shared<StreamFrameChannel>();
    TEST_ASSERT_GREATER_OR_EQUAL(0, f.stream_service.start_stream(viewer));
    TEST_ASSERT_TRUE(f.video.start_recording());
    TEST_ASSERT_TRUE(f.video.start_streaming());
    TEST_ASSERT_TRUE(f.video.is_recording());
    TEST_ASSERT_TRUE(f.video.is_streaming());
    TEST_ASSERT_TRUE(f.video.is_capture_active());

    vTaskDelay(pdMS_TO_TICKS(RECORD_DURATION_MS));
    TEST_ASSERT_GREATER_OR_EQUAL(3u, f.video.frames_recorded());

    TEST_ASSERT_TRUE(quiesce_capture(f.video));
    TEST_ASSERT_FALSE(f.video.is_recording());
    TEST_ASSERT_FALSE(f.video.is_streaming());
    TEST_ASSERT_FALSE(f.video.is_capture_active());
    TEST_ASSERT_TRUE(viewer->is_closed());

    const char* clip_path = f.video.current_clip_path();
    TEST_ASSERT_TRUE(clip_path[0] == '/');
    TEST_ASSERT_TRUE(f.sd_ctrl.exists_sync(clip_path));

    uint8_t* first = static_cast<uint8_t*>(
        heap_caps_malloc(MAX_CLIP_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    uint8_t* second = static_cast<uint8_t*>(
        heap_caps_malloc(MAX_CLIP_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (first == nullptr || second == nullptr)
    {
        heap_caps_free(first);
        heap_caps_free(second);
        TEST_IGNORE_MESSAGE("PSRAM allocation failed");
    }

    const size_t size = f.sd_ctrl.read_sync(clip_path, first, MAX_CLIP_BYTES);
    TEST_ASSERT_EQUAL_UINT32(f.sd_ctrl.size_sync(clip_path), size);
    assert_finalized_avi(first, size);

    // Wait several frame intervals; the finalized clip must stay
    // byte-for-byte unchanged and capture must not resume on its own.
    vTaskDelay(pdMS_TO_TICKS(NO_SD_WRITES_WAIT_MS));
    TEST_ASSERT_FALSE(f.video.is_capture_active());
    TEST_ASSERT_EQUAL_UINT32(size, f.sd_ctrl.size_sync(clip_path));
    const size_t size_after =
        f.sd_ctrl.read_sync(clip_path, second, MAX_CLIP_BYTES);
    TEST_ASSERT_EQUAL_UINT32(size, size_after);
    TEST_ASSERT_EQUAL_MEMORY(first, second, size);

    heap_caps_free(first);
    heap_caps_free(second);
}

// ============================================================
// Test runner (Arduino entry point)
// ============================================================

/**
 * @brief Runs all capture quiesce tests once.
 *
 * @return Unity result code.
 */
int runUnityTests()
{
    UNITY_BEGIN();
    RUN_TEST(test_quiesce_finalizes_clip_and_stops_sd_writes);
    return UNITY_END();
}

/**
 * @brief Arduino entry point; runs the Unity suite.
 */
void setup()
{
    delay(2000);
    runUnityTests();
}

/**
 * @brief Arduino idle loop; unused.
 */
void loop() {}
