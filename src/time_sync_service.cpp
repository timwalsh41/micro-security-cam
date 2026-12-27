#include "time_sync_service.h"
#include "time_formatter.h"
#include <cstring>

// ============================================================
// Construction
// ============================================================

TimeSyncService::TimeSyncService(hal::SntpHal& sntp, ITimeService& time,
                                 LoggingService& log)
    : m_sntp(sntp)
    , m_time(time)
    , m_log(log)
{
}

// ============================================================
// Auto sync
// ============================================================

void TimeSyncService::start_auto_sync(NtpMode mode, const char* server)
{
    m_mode = mode;
    set_server(server);

    if (m_mode == NtpMode::OFF)
    {
        m_log.info(SUBSYSTEM, "NTP auto sync disabled");
        return;
    }

    if (m_manual_override)
    {
        m_log.info(SUBSYSTEM, "NTP auto sync suppressed - "
                   "manual set_time override active");
        return;
    }

    start_sntp();
}

void TimeSyncService::tick()
{
    if (!m_running)
    {
        return;
    }

    uint32_t epoch = 0;
    if (!m_sntp.take_sync_event(epoch))
    {
        return;
    }

    apply_sync(epoch);

    // Startup mode stops after the first successful sync; continuous
    // mode keeps the client running for the SNTP re-sync cadence.
    if (m_mode != NtpMode::CONTINUOUS)
    {
        stop_sntp();
    }
}

// ============================================================
// On-demand sync
// ============================================================

bool TimeSyncService::sync_now()
{
    // An explicit on-demand sync re-enables auto syncs.
    m_manual_override = false;

    // A running client would otherwise wait for the next SNTP-cadence
    // event (which can be hours away); restart it so the sync happens
    // immediately.
    if (m_running)
    {
        stop_sntp();
    }
    if (!start_sntp())
    {
        m_log.error(SUBSYSTEM, "On-demand NTP sync failed to start");
        return false;
    }

    hal::millis_t deadline = m_time.now() + SYNC_TIMEOUT_MS;
    uint32_t epoch = 0;
    bool synced = false;
    while (ITimeService::elapsed_ms(m_time.now(), deadline) > 0)
    {
        if (m_sntp.take_sync_event(epoch))
        {
            apply_sync(epoch);
            synced = true;
            break;
        }
        m_time.delay_ms(SYNC_POLL_INTERVAL_MS);
    }

    // Continuous mode keeps the client for the ongoing cadence; every
    // other mode hands control back to the configured mode.
    if (m_mode != NtpMode::CONTINUOUS)
    {
        stop_sntp();
    }

    if (synced)
    {
        m_log.info(SUBSYSTEM, "On-demand NTP sync completed");
    }
    else
    {
        m_log.warn(SUBSYSTEM, "On-demand NTP sync timed out");
    }
    return synced;
}

// ============================================================
// Manual override
// ============================================================

void TimeSyncService::note_manual_time_set()
{
    m_manual_override = true;

    // A running background client would re-sync over the user-set time.
    stop_sntp();

    m_log.info(SUBSYSTEM, "Manual time override - "
               "NTP auto syncs suppressed until an on-demand sync");
}

bool TimeSyncService::is_auto_sync_suppressed() const
{
    return m_manual_override;
}

// ============================================================
// Internals
// ============================================================

void TimeSyncService::set_server(const char* server)
{
    if (server == nullptr || server[0] == '\0')
    {
        return;
    }
    strncpy(m_server, server, sizeof(m_server) - 1);
    m_server[sizeof(m_server) - 1] = '\0';
}

void TimeSyncService::apply_sync(uint32_t epoch)
{
    m_time.set_unix_offset(epoch, m_time.now());

    std::tm now = m_time.localtime();
    m_log.info(SUBSYSTEM, "NTP sync applied: %u-%u-%u %u:%u:%u UTC",
               1900 + now.tm_year,
               1 + now.tm_mon,
               now.tm_mday,
               now.tm_hour,
               now.tm_min,
               now.tm_sec);
}

bool TimeSyncService::start_sntp()
{
    if (m_server[0] == '\0')
    {
        m_log.warn(SUBSYSTEM, "NTP start skipped - no server configured");
        return false;
    }

    if (m_sntp.start(m_server))
    {
        m_running = true;
        m_log.info(SUBSYSTEM, "NTP client started (server=%s, mode=%s)",
                   m_server,
                   m_mode == NtpMode::STARTUP ? "startup" : "continuous");
        return true;
    }

    m_running = false;
    m_log.error(SUBSYSTEM, "NTP client failed to start");
    return false;
}

void TimeSyncService::stop_sntp()
{
    if (!m_running)
    {
        return;
    }
    m_sntp.stop();
    m_running = false;
}
