#include <Arduino.h>
#include <unity.h>
#include "hal/ota_hal_impl.h"
#include "esp_app_format.h"
#include "esp_image_format.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include <cstddef>
#include <cstdint>
#include <cstring>

/**
 * @file test_ota_hal_impl.cpp
 * @brief Hardware tests for hal::OtaHalImpl on the real ESP32 OTA
 *        partition table.
 *
 * Exercises capabilities, declared-size enforcement, image-format
 * validation and abort against the inactive OTA slot. All tests rely
 * on esp_ota_end() rejecting invalid images; none calls
 * esp_ota_set_boot_partition() or reboots, so otadata and the running
 * firmware remain untouched.
 */

namespace
{

constexpr size_t STREAM_CHUNK_SIZE = 4096;

/**
 * @brief Reads the running application's 24-byte image header.
 *
 * @param header_out Destination for the header.
 * @return true if the header was read.
 */
bool read_running_header(esp_image_header_t& header_out)
{
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (running == nullptr)
    {
        return false;
    }
    return esp_partition_read(running, 0, &header_out,
                              sizeof(header_out)) == ESP_OK;
}

/**
 * @brief Reads the running application's image length from its metadata.
 *
 * @param image_len_out Total image length in bytes, including checksum
 *                      and appended SHA-256 digest.
 * @return true if the metadata was read.
 */
bool read_running_image_len(size_t& image_len_out)
{
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (running == nullptr)
    {
        return false;
    }

    esp_partition_pos_t pos{running->address, running->size};
    esp_image_metadata_t metadata{};
    metadata.start_addr = running->address;
    if (esp_image_get_metadata(&pos, &metadata) != ESP_OK)
    {
        return false;
    }

    image_len_out = metadata.image_len;
    return image_len_out > sizeof(esp_image_header_t) &&
           image_len_out <= running->size;
}

/**
 * @brief Streams the running image into an OTA update, leaving the
 *        handle open for the caller to finish() or abort().
 *
 * @param ota              OTA HAL instance with no update in progress.
 * @param image_len        Full length of the running image.
 * @param corrupt_checksum Flip the final byte of the final chunk.
 * @param truncate_by      Number of trailing bytes to omit from the
 *                         declared size and the streamed data.
 * @return true if all declared bytes were written to the HAL.
 */
bool stream_running_image(hal::OtaHalImpl& ota,
                          size_t image_len,
                          bool corrupt_checksum,
                          size_t truncate_by)
{
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (running == nullptr || truncate_by >= image_len)
    {
        return false;
    }

    const size_t target_len = image_len - truncate_by;
    if (!ota.begin(target_len))
    {
        return false;
    }

    uint8_t buffer[STREAM_CHUNK_SIZE]{};
    size_t offset = 0;
    while (offset < target_len)
    {
        size_t chunk_len = target_len - offset;
        if (chunk_len > sizeof(buffer))
        {
            chunk_len = sizeof(buffer);
        }
        if (esp_partition_read(running, offset, buffer, chunk_len) != ESP_OK)
        {
            ota.abort();
            return false;
        }
        if (corrupt_checksum && offset + chunk_len == target_len)
        {
            buffer[chunk_len - 1] ^= 0xFF;
        }
        if (!ota.write_chunk(buffer, chunk_len))
        {
            ota.abort();
            return false;
        }
        offset += chunk_len;
    }

    return true;
}

} // namespace

/**
 * @brief capabilities() reports a positive slot size within the
 *        inactive OTA partition and rollback support enabled.
 */
void test_capabilities_report_inactive_slot_and_rollback()
{
    hal::OtaHalImpl ota;
    hal::OtaCapabilities caps{};

    const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
    TEST_ASSERT_NOT_NULL(next);
    TEST_ASSERT_TRUE(ota.capabilities(caps));
    TEST_ASSERT_TRUE(caps.max_image_size > 0);
    TEST_ASSERT_TRUE(caps.max_image_size <= next->size);
    TEST_ASSERT_TRUE(caps.supports_rollback);
}

/**
 * @brief begin() rejects an image larger than the inactive OTA slot or
 *        of zero length.
 */
void test_begin_rejects_invalid_declared_size()
{
    hal::OtaHalImpl ota;
    hal::OtaCapabilities caps{};
    TEST_ASSERT_TRUE(ota.capabilities(caps));

    TEST_ASSERT_FALSE(ota.begin(0));
    TEST_ASSERT_FALSE(ota.begin(caps.max_image_size + 1));
}

/**
 * @brief write_chunk() rejects an image whose first magic byte is wrong.
 */
void test_bad_magic_is_rejected()
{
    hal::OtaHalImpl ota;
    esp_image_header_t header{};
    TEST_ASSERT_TRUE(read_running_header(header));
    TEST_ASSERT_EQUAL_UINT8(ESP_IMAGE_HEADER_MAGIC, header.magic);

    TEST_ASSERT_TRUE(ota.begin(sizeof(header)));
    header.magic ^= 0xFF;
    TEST_ASSERT_FALSE(ota.write_chunk(reinterpret_cast<uint8_t*>(&header),
                                      sizeof(header)));
    TEST_ASSERT_TRUE(ota.abort());
}

/**
 * @brief write_chunk() rejects an image built for a different chip.
 */
void test_mismatched_chip_id_is_rejected()
{
    hal::OtaHalImpl ota;
    esp_image_header_t header{};
    TEST_ASSERT_TRUE(read_running_header(header));

    TEST_ASSERT_TRUE(ota.begin(sizeof(header)));
    header.chip_id = static_cast<esp_chip_id_t>(
        static_cast<uint16_t>(header.chip_id) ^ 0x0001);
    TEST_ASSERT_FALSE(ota.write_chunk(reinterpret_cast<uint8_t*>(&header),
                                      sizeof(header)));
    TEST_ASSERT_TRUE(ota.abort());
}

/**
 * @brief write_chunk() rejects chunks that exceed the declared size.
 */
void test_chunk_beyond_declared_size_is_rejected()
{
    hal::OtaHalImpl ota;
    esp_image_header_t header{};
    TEST_ASSERT_TRUE(read_running_header(header));

    TEST_ASSERT_TRUE(ota.begin(sizeof(header)));
    TEST_ASSERT_TRUE(ota.write_chunk(reinterpret_cast<uint8_t*>(&header),
                                     sizeof(header)));
    const uint8_t extra = 0x00;
    TEST_ASSERT_FALSE(ota.write_chunk(&extra, sizeof(extra)));
    TEST_ASSERT_TRUE(ota.abort());
}

/**
 * @brief finish() rejects an otherwise complete image with a corrupted
 *        trailing checksum/SHA-256 digest, without selecting a boot slot.
 */
void test_corrupt_checksum_is_rejected_by_finish()
{
    size_t image_len = 0;
    TEST_ASSERT_TRUE(read_running_image_len(image_len));

    hal::OtaHalImpl ota;
    TEST_ASSERT_TRUE(stream_running_image(ota, image_len, true, 0));
    TEST_ASSERT_FALSE(ota.finish());
}

/**
 * @brief finish() rejects a truncated image, without selecting a boot
 *        slot.
 */
void test_truncated_image_is_rejected_by_finish()
{
    size_t image_len = 0;
    TEST_ASSERT_TRUE(read_running_image_len(image_len));

    hal::OtaHalImpl ota;
    TEST_ASSERT_TRUE(stream_running_image(ota, image_len, false, 1));
    TEST_ASSERT_FALSE(ota.finish());
}

/**
 * @brief abort() discards an in-progress update and frees the handle so
 *        a subsequent begin() succeeds.
 */
void test_abort_discards_in_progress_update()
{
    hal::OtaHalImpl ota;
    esp_image_header_t header{};
    TEST_ASSERT_TRUE(read_running_header(header));

    TEST_ASSERT_TRUE(ota.begin(sizeof(header)));
    TEST_ASSERT_TRUE(ota.write_chunk(reinterpret_cast<uint8_t*>(&header),
                                     sizeof(header)));
    TEST_ASSERT_TRUE(ota.abort());
    TEST_ASSERT_FALSE(ota.abort());

    TEST_ASSERT_TRUE(ota.begin(sizeof(header)));
    TEST_ASSERT_TRUE(ota.abort());
}

/**
 * @brief confirm_boot() reports false on a normal boot with no pending
 *        rollback.
 */
void test_confirm_boot_reports_no_pending_rollback()
{
    hal::OtaHalImpl ota;
    TEST_ASSERT_FALSE(ota.confirm_boot());
}

/**
 * @brief Runs all OTA HAL hardware tests once.
 */
int runUnityTests()
{
    UNITY_BEGIN();

    RUN_TEST(test_capabilities_report_inactive_slot_and_rollback);
    RUN_TEST(test_begin_rejects_invalid_declared_size);
    RUN_TEST(test_bad_magic_is_rejected);
    RUN_TEST(test_mismatched_chip_id_is_rejected);
    RUN_TEST(test_chunk_beyond_declared_size_is_rejected);
    RUN_TEST(test_corrupt_checksum_is_rejected_by_finish);
    RUN_TEST(test_truncated_image_is_rejected_by_finish);
    RUN_TEST(test_abort_discards_in_progress_update);
    RUN_TEST(test_confirm_boot_reports_no_pending_rollback);

    return UNITY_END();
}

void setup()
{
    delay(2000);
    runUnityTests();
}

void loop()
{
}
