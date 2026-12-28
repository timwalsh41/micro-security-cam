#ifndef SNTP_HAL_IMPL_H
#define SNTP_HAL_IMPL_H

#include "hal/sntp_hal.h"

namespace hal
{

/**
 * @brief ESP32 SNTP implementation of the SntpHal interface.
 *
 * Wraps the lwIP/ESP-IDF SNTP client. Completed synchronizations are
 * captured by the SNTP notification callback and queued for
 * take_sync_event(); the implementation supports a single client
 * instance per process (the platform callback registration is global).
 */
class SntpHalImpl : public SntpHal
{
    public:
        bool start(const char* server) override;
        void stop() override;
        bool take_sync_event(uint32_t& epoch_out) override;
};

} // namespace hal

#endif // SNTP_HAL_IMPL_H
