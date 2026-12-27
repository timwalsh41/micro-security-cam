#ifndef TIME_SYNC_SERVICE_H
#define TIME_SYNC_SERVICE_H

#include "hal/sntp_hal.h"
#include "time_service.h"
#include "logging_service.h"
#include "ini_parser.h"

/**
 * @file time_sync_service.h
 * @brief Automatic and on-demand network time synchronization.
 *
 * Wraps the platform SNTP client behind three config-driven modes:
 * off (never auto-syncs), startup (auto-syncs once after boot, then
 * stops), and continuous (auto-syncs and re-syncs on the SNTP cadence).
 *
 * A manual override suppresses auto syncs until an explicit on-demand
 * sync clears it.
 */
class TimeSyncService
{
    public:
        /** Poll interval while waiting for an on-demand sync (ms). */
        static constexpr hal::millis_t SYNC_POLL_INTERVAL_MS = 100;

        /** Timeout for an on-demand sync (ms). */
        static constexpr hal::millis_t SYNC_TIMEOUT_MS = 5000;

        /**
         * @brief Constructs the service with injected dependencies.
         *
         * @param sntp Platform SNTP client.
         * @param time Time service the syncs are applied through.
         * @param log  Logging service for status messages.
         */
        TimeSyncService(hal::SntpHal& sntp, ITimeService& time,
                        LoggingService& log);

        /**
         * @brief Starts the configured auto-sync mode; call once after
         *        the network is up.
         *
         * In off mode this is a no-op. A pending manual override also
         * suppresses the start.
         *
         * @param mode   Configured NTP mode.
         * @param server Configured NTP server host name.
         */
        void start_auto_sync(NtpMode mode, const char* server);

        /**
         * @brief Periodic tick; applies completed sync events.
         *
         * In startup mode the first applied event also stops the SNTP
         * client. In continuous mode the client keeps running so the
         * SNTP cadence delivers re-syncs. In off mode there is nothing
         * to apply.
         */
        void tick();

        /**
         * @brief Runs an on-demand sync.
         *
         * Restarts the SNTP client if it is already running so the
         * sync happens immediately instead of on the next SNTP
         * cadence, waits up to SYNC_TIMEOUT_MS for a completed sync,
         * and applies it. Clears a pending manual override,
         * re-enabling auto syncs. In continuous mode the client keeps
         * running afterwards; in every other mode it is stopped so the
         * configured mode keeps full control.
         *
         * @return true if a sync completed and was applied.
         */
        bool sync_now();

        /**
         * @brief Records a manual time override.
         *
         * Suppresses subsequent auto syncs until an explicit
         * sync_now() call, and stops a running SNTP client so a
         * background re-sync cannot revert the user-set time.
         */
        void note_manual_time_set();

        /**
         * @brief Returns whether auto syncs are currently suppressed
         *        by a manual override.
         */
        bool is_auto_sync_suppressed() const;

    private:
        static constexpr const char* SUBSYSTEM = "TIMESYNC";

        hal::SntpHal& m_sntp;
        ITimeService& m_time;
        LoggingService& m_log;

        NtpMode m_mode{NtpMode::OFF};
        char m_server[CONFIG_FIELD_MAX_LENGTH]{};
        bool m_running{false};
        bool m_manual_override{false};

        /**
         * @brief Copies a non-empty server name into the configured
         *        server buffer; nullptr/empty leaves it unchanged.
         */
        void set_server(const char* server);

        /**
         * @brief Applies a completed sync event to the time service.
         */
        void apply_sync(uint32_t epoch);

        /**
         * @brief Starts the SNTP client against the configured server.
         * @return true if the client is running afterwards.
         */
        bool start_sntp();

        /**
         * @brief Stops the SNTP client if it is running.
         */
        void stop_sntp();
};

#endif // TIME_SYNC_SERVICE_H
