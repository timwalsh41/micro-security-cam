#ifndef OTA_HAL_IMPL_H
#define OTA_HAL_IMPL_H

#include "hal/ota_hal.h"
#include "esp_app_format.h"
#include "esp_ota_ops.h"
#include <cstddef>
#include <cstdint>

/**
 * @file ota_hal_impl.h
 * @brief ESP-IDF implementation of the OTA HAL interface.
 */

namespace hal
{

/**
 * @class OtaHalImpl
 * @brief Streams a firmware image into the inactive ESP32 OTA slot.
 *
 * Validates the declared size against the inactive slot, checks the
 * ESP32 image magic and chip ID on the incoming header, and lets
 * esp_ota_end() verify the full header, segments, checksum and
 * SHA-256 digest before selecting the new boot partition.
 */
class OtaHalImpl : public OtaHal
{
    public:
        bool capabilities(OtaCapabilities& capabilities_out) const override;
        bool begin(size_t image_size) override;
        bool write_chunk(const uint8_t* data, size_t len) override;
        bool finish() override;
        bool abort() override;
        bool confirm_boot() override;

    private:
        /**
         * @brief Clears all in-progress update state.
         */
        void reset();

        /**
         * @brief Checks the accumulated header prefix against the
         *        platform magic and expected chip ID.
         *
         * @return True if the bytes accumulated so far are valid.
         */
        bool validate_header_prefix();

        esp_ota_handle_t m_handle{0};
        bool m_in_progress{false};
        size_t m_declared_size{0};
        size_t m_written{0};
        const esp_partition_t* m_target_partition{nullptr};
        esp_chip_id_t m_expected_chip_id{ESP_CHIP_ID_INVALID};
        esp_image_header_t m_header{};
        size_t m_header_bytes{0};
};

} // namespace hal

#endif // OTA_HAL_IMPL_H
