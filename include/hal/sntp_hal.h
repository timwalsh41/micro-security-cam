#ifndef SNTP_HAL_H
#define SNTP_HAL_H

#include <stdint.h>

namespace hal
{

/**
 * @brief Interface for the platform SNTP (network time) client.
 *
 * The implementation owns the protocol: start() begins polling the
 * given NTP server, and each completed synchronization delivers one
 * sync event carrying the server-provided Unix epoch seconds. Events
 * are consumed one at a time via take_sync_event(), so a consumer can
 * apply every re-synchronization as it happens.
 */
class SntpHal
{
    public:
        virtual ~SntpHal() = default;

        /**
         * @brief Starts polling the given NTP server.
         *
         * Starting an already-running client is a no-op on the
         * underlying protocol; callers should treat start() as
         * idempotent and pair it with stop() when auto-syncing ends.
         *
         * @param server NTP server host name.
         * @return true if the client was started.
         */
        virtual bool start(const char* server) = 0;

        /**
         * @brief Stops the SNTP client. Stopping a stopped client is a no-op.
         */
        virtual void stop() = 0;

        /**
         * @brief Consumes one completed sync event, if any is pending.
         *
         * @param epoch_out Receives the Unix epoch seconds reported by
         *                  the most recent completed synchronization.
         * @return true if an event was consumed, false if none is pending.
         */
        virtual bool take_sync_event(uint32_t& epoch_out) = 0;
};

} // namespace hal

#endif // SNTP_HAL_H
