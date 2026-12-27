#include "hal/sntp_hal_impl.h"

#include <esp_sntp.h>
#include <sys/time.h>

namespace hal
{

namespace
{

/** Sync event captured by the SNTP notification callback. */
volatile bool s_sync_pending = false;
volatile uint32_t s_sync_epoch = 0;

/**
 * @brief SNTP notification callback: records the completed sync.
 *
 * Runs on the lwIP task; consumers read the event via take_sync_event().
 */
void on_time_sync(struct timeval* tv)
{
    s_sync_epoch = static_cast<uint32_t>(tv->tv_sec);
    s_sync_pending = true;
}

} // namespace

bool SntpHalImpl::start(const char* server)
{
    if (server == nullptr || server[0] == '\0')
    {
        return false;
    }

    if (sntp_enabled())
    {
        return true;
    }

    sntp_setoperatingmode(SNTP_OPMODE_POLL);
    sntp_setservername(0, const_cast<char*>(server));
    sntp_set_time_sync_notification_cb(on_time_sync);
    sntp_init();

    return sntp_enabled();
}

void SntpHalImpl::stop()
{
    if (sntp_enabled())
    {
        sntp_stop();
    }
}

bool SntpHalImpl::take_sync_event(uint32_t& epoch_out)
{
    if (!s_sync_pending)
    {
        return false;
    }
    s_sync_pending = false;
    epoch_out = s_sync_epoch;
    return true;
}

} // namespace hal
