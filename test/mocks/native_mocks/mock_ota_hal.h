#ifndef MOCK_OTA_HAL_H
#define MOCK_OTA_HAL_H

#include "hal/ota_hal.h"
#include <cstddef>
#include <cstdint>
#include <vector>

/**
 * @file mock_ota_hal.h
 * @brief Configurable mock OtaHal for native unit tests.
 *
 * Records declared sizes, call counts and written chunks instead of
 * touching flash, so OTA service logic can be tested deterministically.
 */
class MockOtaHal : public hal::OtaHal
{
    public:
        // ============================================================
        // Configurable return values (set before calling the method)
        // ============================================================

        /** Value copied into capabilities_out by capabilities(). */
        hal::OtaCapabilities capabilities_result{0x330000, true};

        /** Controls whether capabilities() succeeds. */
        bool capabilities_available{true};

        /** Value returned by begin(). */
        bool begin_result{true};

        /** Value returned by write_chunk(). */
        bool write_chunk_result{true};

        /** Value returned by finish(). */
        bool finish_result{true};

        /** Value returned by abort(). */
        bool abort_result{true};

        /** Value returned by confirm_boot(). */
        bool confirm_boot_result{false};

        // ============================================================
        // Call tracking (inspect after calling the method)
        // ============================================================

        /** Number of times capabilities() has been called. */
        mutable int capabilities_call_count{0};

        /** Number of times begin() has been called. */
        int begin_call_count{0};

        /** Number of times write_chunk() has been called. */
        int write_chunk_call_count{0};

        /** Number of times finish() has been called. */
        int finish_call_count{0};

        /** Number of times abort() has been called. */
        int abort_call_count{0};

        /** Number of times confirm_boot() has been called. */
        int confirm_boot_call_count{0};

        /** Declared image size passed to the most recent begin(). */
        size_t last_image_size{0};

        /** Length of the most recent write_chunk() call. */
        size_t last_chunk_len{0};

        /** Every chunk delivered to write_chunk(), in order. */
        std::vector<std::vector<uint8_t>> written_chunks;

        /** All bytes delivered to write_chunk(), flattened. */
        std::vector<uint8_t> written_image;

        /**
         * @brief Clears recorded calls and chunks; keeps configured results.
         */
        void reset()
        {
            capabilities_call_count = 0;
            begin_call_count = 0;
            write_chunk_call_count = 0;
            finish_call_count = 0;
            abort_call_count = 0;
            confirm_boot_call_count = 0;
            last_image_size = 0;
            last_chunk_len = 0;
            written_chunks.clear();
            written_image.clear();
        }

        bool capabilities(hal::OtaCapabilities& capabilities_out) const override
        {
            capabilities_call_count++;
            if (capabilities_available)
            {
                capabilities_out = capabilities_result;
            }
            else
            {
                capabilities_out = hal::OtaCapabilities{};
            }
            return capabilities_available;
        }

        bool begin(size_t image_size) override
        {
            begin_call_count++;
            last_image_size = image_size;
            return begin_result;
        }

        bool write_chunk(const uint8_t* data, size_t len) override
        {
            write_chunk_call_count++;
            last_chunk_len = len;
            if (data != nullptr && len > 0)
            {
                written_chunks.emplace_back(data, data + len);
                written_image.insert(written_image.end(), data, data + len);
            }
            return write_chunk_result;
        }

        bool finish() override
        {
            finish_call_count++;
            return finish_result;
        }

        bool abort() override
        {
            abort_call_count++;
            return abort_result;
        }

        bool confirm_boot() override
        {
            confirm_boot_call_count++;
            return confirm_boot_result;
        }
};

#endif // MOCK_OTA_HAL_H
