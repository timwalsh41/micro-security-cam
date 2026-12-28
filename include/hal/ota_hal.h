#ifndef OTA_HAL_H
#define OTA_HAL_H

#include <cstddef>
#include <cstdint>

/**
 * @file ota_hal.h
 * @brief Abstract interface for streaming a firmware image into an
 *        inactive update slot and confirming a boot.
 *
 * All platform-specific image-format validation, boot-slot selection
 * and rollback confirmation live behind this interface. Consumers see
 * only opaque byte chunks and a size limit.
 */

namespace hal
{

/**
 * @struct OtaCapabilities
 * @brief Platform limits and rollback support reported by OtaHal.
 */
struct OtaCapabilities
{
    /** Maximum accepted firmware image size in bytes. */
    size_t max_image_size{0};

    /** True when the platform can confirm a pending-verify boot. */
    bool supports_rollback{false};
};

/**
 * @class OtaHal
 * @brief Abstract interface for applying firmware images.
 *
 * A typical update calls capabilities() to check the size limit,
 * begin() with the declared image size, write_chunk() repeatedly
 * until the full image is delivered, and finish() to validate and
 * activate it. Any failed or abandoned update must be followed by
 * abort() to release platform resources. On a healthy boot after an
 * update, confirm_boot() clears any pending rollback state.
 */
class OtaHal
{
    public:
        virtual ~OtaHal() = default;

        /**
         * @brief Queries the platform's update capabilities.
         *
         * @param capabilities_out Populated on success; zeroed on failure.
         * @return True if an inactive update slot is available.
         */
        virtual bool capabilities(OtaCapabilities& capabilities_out) const = 0;

        /**
         * @brief Starts an update for an image of the given size.
         *
         * The declared size must not exceed
         * `OtaCapabilities::max_image_size`. Rejects calls while an
         * update is already in progress.
         *
         * @param image_size Total number of bytes to be written.
         * @return True if the update was started.
         */
        virtual bool begin(size_t image_size) = 0;

        /**
         * @brief Appends the next chunk of the firmware image.
         *
         * Must be called only after a successful begin(). The total
         * number of bytes written must not exceed the declared size.
         *
         * @param data Pointer to the chunk bytes.
         * @param len  Number of bytes in the chunk.
         * @return True if the chunk was accepted.
         */
        virtual bool write_chunk(const uint8_t* data, size_t len) = 0;

        /**
         * @brief Validates the completed image and activates it.
         *
         * Must be called only after all declared bytes have been
         * written. A successful call selects the updated image for
         * the next boot; the caller is responsible for scheduling a
         * restart. On failure, the image is not activated.
         *
         * @return True if the image was validated and activated.
         */
        virtual bool finish() = 0;

        /**
         * @brief Discards an in-progress update and releases resources.
         *
         * @return True if an in-progress update was discarded; false
         *         when no update was in progress.
         */
        virtual bool abort() = 0;

        /**
         * @brief Confirms that the running image booted successfully.
         *
         * Only meaningful when a rollback is pending; returns false
         * when no rollback confirmation is pending.
         *
         * @return True if a pending rollback was cancelled.
         */
        virtual bool confirm_boot() = 0;
};

} // namespace hal

#endif // OTA_HAL_H
