#include "hal/ota_hal_impl.h"
#include "esp_partition.h"
#include <sdkconfig.h>
#include <cstddef>
#include <cstring>

namespace hal
{

namespace
{

constexpr size_t CHIP_ID_END = offsetof(esp_image_header_t, chip_id) +
                              sizeof(esp_chip_id_t);

/**
 * @brief Reads the chip ID from the running application's image header.
 *
 * Using the running image avoids a platform-specific chip-model table
 * and guarantees the expected ID matches the target the firmware was
 * built for.
 *
 * @param chip_id_out Expected ESP32 image chip ID.
 * @return True if the running image header describes a valid chip ID.
 */
bool read_expected_chip_id(esp_chip_id_t& chip_id_out)
{
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (running == nullptr)
    {
        return false;
    }

    esp_image_header_t header{};
    if (esp_partition_read(running, 0, &header, sizeof(header)) != ESP_OK ||
        header.magic != ESP_IMAGE_HEADER_MAGIC ||
        header.chip_id == ESP_CHIP_ID_INVALID)
    {
        return false;
    }

    chip_id_out = header.chip_id;
    return true;
}

} // namespace

bool OtaHalImpl::capabilities(OtaCapabilities& capabilities_out) const
{
    capabilities_out = OtaCapabilities{};

    const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
    if (next == nullptr)
    {
        return false;
    }

    capabilities_out.max_image_size = next->size;
#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
    capabilities_out.supports_rollback = true;
#endif
    return true;
}

bool OtaHalImpl::begin(size_t image_size)
{
    if (m_in_progress || image_size == 0)
    {
        return false;
    }

    OtaCapabilities caps{};
    if (!capabilities(caps) || image_size > caps.max_image_size)
    {
        return false;
    }

    const esp_partition_t* target = esp_ota_get_next_update_partition(nullptr);
    if (target == nullptr)
    {
        return false;
    }

    esp_chip_id_t expected_chip_id = ESP_CHIP_ID_INVALID;
    if (!read_expected_chip_id(expected_chip_id))
    {
        return false;
    }

    esp_ota_handle_t handle = 0;
    if (esp_ota_begin(target, image_size, &handle) != ESP_OK)
    {
        return false;
    }

    m_handle = handle;
    m_in_progress = true;
    m_declared_size = image_size;
    m_written = 0;
    m_target_partition = target;
    m_expected_chip_id = expected_chip_id;
    m_header = esp_image_header_t{};
    m_header_bytes = 0;
    return true;
}

bool OtaHalImpl::write_chunk(const uint8_t* data, size_t len)
{
    if (!m_in_progress || data == nullptr)
    {
        return false;
    }
    if (len == 0)
    {
        return true;
    }
    if (len > m_declared_size - m_written)
    {
        return false;
    }

    // Accumulate the image header so magic and chip ID are rejected
    // before any bytes reach flash, even when chunks are small.
    if (m_header_bytes < sizeof(m_header))
    {
        const size_t remaining = sizeof(m_header) - m_header_bytes;
        const size_t copy_len = (len < remaining) ? len : remaining;
        std::memcpy(reinterpret_cast<uint8_t*>(&m_header) + m_header_bytes,
                    data, copy_len);
        m_header_bytes += copy_len;
        if (!validate_header_prefix())
        {
            return false;
        }
    }

    if (esp_ota_write(m_handle, data, len) != ESP_OK)
    {
        return false;
    }
    m_written += len;
    return true;
}

bool OtaHalImpl::finish()
{
    if (!m_in_progress || m_written != m_declared_size)
    {
        return false;
    }

    const esp_partition_t* target = m_target_partition;
    // esp_ota_end() frees the handle and its memory regardless of result.
    const esp_err_t end_err = esp_ota_end(m_handle);
    reset();
    if (end_err != ESP_OK)
    {
        return false;
    }

    // Only a fully validated image may become the next boot partition.
    return esp_ota_set_boot_partition(target) == ESP_OK;
}

bool OtaHalImpl::abort()
{
    if (!m_in_progress)
    {
        return false;
    }

    const esp_err_t err = esp_ota_abort(m_handle);
    reset();
    return err == ESP_OK;
}

bool OtaHalImpl::confirm_boot()
{
    // ESP_ERR_OTA_VALIDATE_FAILED, ESP_ERR_NOT_FOUND and ESP_FAIL
    // indicate no pending-verify app to confirm.
    return esp_ota_mark_app_valid_cancel_rollback() == ESP_OK;
}

bool OtaHalImpl::validate_header_prefix()
{
    if (m_header_bytes >= 1 && m_header.magic != ESP_IMAGE_HEADER_MAGIC)
    {
        return false;
    }
    if (m_header_bytes >= CHIP_ID_END &&
        m_header.chip_id != m_expected_chip_id)
    {
        return false;
    }
    return true;
}

void OtaHalImpl::reset()
{
    m_handle = 0;
    m_in_progress = false;
    m_declared_size = 0;
    m_written = 0;
    m_target_partition = nullptr;
    m_expected_chip_id = ESP_CHIP_ID_INVALID;
    m_header = esp_image_header_t{};
    m_header_bytes = 0;
}

} // namespace hal
