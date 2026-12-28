#include <unity.h>
#include "time_sync_service.h"
#include "hal/sntp_hal.h"
#include "mock_sntp_hal.h"
#include "mock_log_backend.h"
#include "time_service.h"
#include <Arduino.h>

// ============================================================
// Per-test fixture: fresh services so state never leaks between tests
// ============================================================

struct Fixture
{
    MockLogBackend backend;
    RealTimeService time;
    MockSntpHal sntp;
    LoggingService log{backend, time};
    TimeSyncService svc{sntp, time, log};
};

// ============================================================
// Mode: off
// ============================================================

/**
 * @brief start_auto_sync() with mode off never starts the SNTP client.
 */
void test_auto_sync_off_never_starts_sntp()
{
    Fixture f;

    f.svc.start_auto_sync(NtpMode::OFF, "pool.ntp.org");
    f.svc.tick();

    TEST_ASSERT_EQUAL_INT(0, f.sntp.start_call_count);
    TEST_ASSERT_FALSE(f.time.is_time_set());
}

/**
 * @brief In off mode a queued sync event is not applied by tick().
 */
void test_auto_sync_off_ignores_sync_event()
{
    Fixture f;

    f.svc.start_auto_sync(NtpMode::OFF, "pool.ntp.org");
    f.sntp.push_sync_event(1700000000);
    f.svc.tick();

    TEST_ASSERT_FALSE(f.time.is_time_set());
}

// ============================================================
// Mode: startup
// ============================================================

/**
 * @brief start_auto_sync() with mode startup starts the SNTP client
 *        against the configured server.
 */
void test_auto_sync_startup_starts_sntp()
{
    Fixture f;

    f.svc.start_auto_sync(NtpMode::STARTUP, "time.google.com");

    TEST_ASSERT_EQUAL_INT(1, f.sntp.start_call_count);
    TEST_ASSERT_EQUAL_STRING("time.google.com", f.sntp.last_server);
}

/**
 * @brief A completed sync routes through the same time-set path as
 *        set_time: is_time_set() opens and unix_now() reflects the epoch.
 */
void test_auto_sync_startup_applies_first_sync()
{
    Fixture f;
    set_mock_millis(5000);

    f.svc.start_auto_sync(NtpMode::STARTUP, "pool.ntp.org");
    f.sntp.push_sync_event(1700000000);
    f.svc.tick();

    TEST_ASSERT_TRUE(f.time.is_time_set());
    TEST_ASSERT_EQUAL_UINT32(1700000000, f.time.unix_now());
}

/**
 * @brief In startup mode the service stops the SNTP client after the
 *        first successful sync.
 */
void test_auto_sync_startup_stops_after_first_sync()
{
    Fixture f;

    f.svc.start_auto_sync(NtpMode::STARTUP, "pool.ntp.org");
    f.sntp.push_sync_event(1700000000);
    f.svc.tick();

    TEST_ASSERT_TRUE(f.sntp.stop_call_count >= 1);
    TEST_ASSERT_FALSE(f.sntp.started);
}

/**
 * @brief With no sync event the startup sync stays pending: the client
 *        keeps running and the clock stays unset (NTP unreachable).
 */
void test_auto_sync_startup_pending_without_event()
{
    Fixture f;

    f.svc.start_auto_sync(NtpMode::STARTUP, "pool.ntp.org");
    f.svc.tick();
    f.svc.tick();

    TEST_ASSERT_EQUAL_INT(1, f.sntp.start_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.sntp.stop_call_count);
    TEST_ASSERT_FALSE(f.time.is_time_set());
}

// ============================================================
// Mode: continuous
// ============================================================

/**
 * @brief In continuous mode the SNTP client keeps running after a sync
 *        so the SNTP cadence can deliver further re-syncs.
 */
void test_auto_sync_continuous_keeps_running_after_sync()
{
    Fixture f;

    f.svc.start_auto_sync(NtpMode::CONTINUOUS, "pool.ntp.org");
    f.sntp.push_sync_event(1700000000);
    f.svc.tick();

    TEST_ASSERT_TRUE(f.sntp.started);
    TEST_ASSERT_TRUE(f.time.is_time_set());
}

/**
 * @brief Each subsequent sync event in continuous mode re-applies the
 *        new time through the same path.
 */
void test_auto_sync_continuous_resyncs_on_new_events()
{
    Fixture f;
    set_mock_millis(1000);

    f.svc.start_auto_sync(NtpMode::CONTINUOUS, "pool.ntp.org");
    f.sntp.push_sync_event(1700000000);
    f.svc.tick();
    TEST_ASSERT_EQUAL_UINT32(1700000000, f.time.unix_now());

    set_mock_millis(3601000);
    f.sntp.push_sync_event(1700003600);
    f.svc.tick();
    TEST_ASSERT_EQUAL_UINT32(1700003600, f.time.unix_now());
}

// ============================================================
// set_time suppression
// ============================================================

/**
 * @brief A set_time command suppresses auto sync: start_auto_sync()
 *        no longer starts the SNTP client.
 */
void test_manual_set_time_suppresses_auto_sync()
{
    Fixture f;

    f.svc.note_manual_time_set();
    f.svc.start_auto_sync(NtpMode::CONTINUOUS, "pool.ntp.org");

    TEST_ASSERT_EQUAL_INT(0, f.sntp.start_call_count);
    TEST_ASSERT_TRUE(f.svc.is_auto_sync_suppressed());
}

/**
 * @brief Suppression applies to every auto mode, including startup.
 */
void test_manual_set_time_suppresses_startup_mode()
{
    Fixture f;

    f.svc.note_manual_time_set();
    f.svc.start_auto_sync(NtpMode::STARTUP, "pool.ntp.org");
    f.sntp.push_sync_event(1700000000);
    f.svc.tick();

    TEST_ASSERT_EQUAL_INT(0, f.sntp.start_call_count);
    TEST_ASSERT_FALSE(f.time.is_time_set());
}

/**
 * @brief A manual set_time stops a running continuous sync so a
 *        background re-sync cannot revert the user-set time.
 */
void test_manual_set_time_stops_running_continuous_sync()
{
    Fixture f;

    f.svc.start_auto_sync(NtpMode::CONTINUOUS, "pool.ntp.org");
    f.svc.note_manual_time_set();

    TEST_ASSERT_FALSE(f.sntp.started);

    // Events arriving after suppression are not applied by tick().
    f.svc.tick();
    TEST_ASSERT_FALSE(f.time.is_time_set());
}

/**
 * @brief An explicit on-demand sync clears the suppression so auto
 *        syncs resume afterwards.
 */
void test_sync_now_clears_suppression()
{
    Fixture f;

    f.svc.note_manual_time_set();
    f.svc.start_auto_sync(NtpMode::STARTUP, "pool.ntp.org");
    f.sntp.push_sync_event(1700000000);
    TEST_ASSERT_TRUE(f.svc.sync_now());
    TEST_ASSERT_FALSE(f.svc.is_auto_sync_suppressed());
}

// ============================================================
// On-demand sync (ntp_sync command)
// ============================================================

/**
 * @brief sync_now() applies a completed sync even when auto mode is off.
 */
void test_sync_now_applies_time_in_off_mode()
{
    Fixture f;
    set_mock_millis(2000);

    f.svc.start_auto_sync(NtpMode::OFF, "pool.ntp.org");
    f.sntp.push_sync_event(1700000000);
    TEST_ASSERT_TRUE(f.svc.sync_now());

    TEST_ASSERT_TRUE(f.time.is_time_set());
    TEST_ASSERT_EQUAL_UINT32(1700000000, f.time.unix_now());
}

/**
 * @brief sync_now() starts the SNTP client itself when it is not running.
 */
void test_sync_now_starts_sntp_when_not_running()
{
    Fixture f;

    f.svc.start_auto_sync(NtpMode::OFF, "pool.ntp.org");
    f.sntp.push_sync_event(1700000000);
    f.svc.sync_now();

    TEST_ASSERT_EQUAL_INT(1, f.sntp.start_call_count);
}

/**
 * @brief sync_now() syncs against the server configured via
 *        start_auto_sync() (no per-call server override).
 */
void test_sync_now_uses_configured_server()
{
    Fixture f;

    f.svc.start_auto_sync(NtpMode::OFF, "time.google.com");
    f.sntp.push_sync_event(1700000000);
    f.svc.sync_now();

    TEST_ASSERT_EQUAL_STRING("time.google.com", f.sntp.last_server);
}

/**
 * @brief sync_now() returns false when no sync completes within the
 *        timeout (unreachable server), leaving the clock unset.
 */
void test_sync_now_times_out_without_event()
{
    Fixture f;

    f.svc.start_auto_sync(NtpMode::OFF, "pool.ntp.org");
    TEST_ASSERT_FALSE(f.svc.sync_now());
    TEST_ASSERT_FALSE(f.time.is_time_set());
}

/**
 * @brief sync_now() restarts an already-running SNTP client (stop
 *        followed by start against the configured server) so the sync
 *        happens immediately instead of on the next SNTP cadence.
 */
void test_sync_now_restarts_running_client()
{
    Fixture f;

    f.svc.start_auto_sync(NtpMode::CONTINUOUS, "pool.ntp.org");
    TEST_ASSERT_TRUE(f.sntp.started);

    f.sntp.push_sync_event(1700000000);
    TEST_ASSERT_TRUE(f.svc.sync_now());

    TEST_ASSERT_EQUAL_INT(1, f.sntp.stop_call_count);
    TEST_ASSERT_EQUAL_INT(2, f.sntp.start_call_count);
    TEST_ASSERT_EQUAL_STRING("pool.ntp.org", f.sntp.last_server);
    TEST_ASSERT_TRUE(f.sntp.started);
    TEST_ASSERT_TRUE(f.time.is_time_set());
    TEST_ASSERT_EQUAL_UINT32(1700000000, f.time.unix_now());
}

/**
 * @brief If restarting the running client fails, sync_now() reports
 *        failure and leaves the clock unset.
 */
void test_sync_now_restart_failure_returns_false()
{
    Fixture f;

    f.svc.start_auto_sync(NtpMode::CONTINUOUS, "pool.ntp.org");
    f.sntp.start_result = false;
    f.sntp.push_sync_event(1700000000);

    TEST_ASSERT_FALSE(f.svc.sync_now());
    TEST_ASSERT_FALSE(f.time.is_time_set());
}

/**
 * @brief After a successful on-demand sync in a non-continuous mode the
 *        SNTP client is stopped again (off mode stays off).
 */
void test_sync_now_stops_sntp_in_off_mode()
{
    Fixture f;

    f.svc.start_auto_sync(NtpMode::OFF, "pool.ntp.org");
    f.sntp.push_sync_event(1700000000);
    f.svc.sync_now();

    TEST_ASSERT_FALSE(f.sntp.started);
}

/**
 * @brief After a successful on-demand sync in continuous mode the SNTP
 *        client keeps running for the ongoing auto cadence.
 */
void test_sync_now_keeps_sntp_running_in_continuous_mode()
{
    Fixture f;

    f.svc.start_auto_sync(NtpMode::CONTINUOUS, "pool.ntp.org");
    f.sntp.push_sync_event(1700000000);
    TEST_ASSERT_TRUE(f.svc.sync_now());

    TEST_ASSERT_TRUE(f.sntp.started);
}

// ============================================================
// Test runner
// ============================================================

void setUp()
{
    set_mock_millis(0);
}

void tearDown()
{
}

int main()
{
    UNITY_BEGIN();

    // Mode: off
    RUN_TEST(test_auto_sync_off_never_starts_sntp);
    RUN_TEST(test_auto_sync_off_ignores_sync_event);

    // Mode: startup
    RUN_TEST(test_auto_sync_startup_starts_sntp);
    RUN_TEST(test_auto_sync_startup_applies_first_sync);
    RUN_TEST(test_auto_sync_startup_stops_after_first_sync);
    RUN_TEST(test_auto_sync_startup_pending_without_event);

    // Mode: continuous
    RUN_TEST(test_auto_sync_continuous_keeps_running_after_sync);
    RUN_TEST(test_auto_sync_continuous_resyncs_on_new_events);

    // set_time suppression
    RUN_TEST(test_manual_set_time_suppresses_auto_sync);
    RUN_TEST(test_manual_set_time_suppresses_startup_mode);
    RUN_TEST(test_manual_set_time_stops_running_continuous_sync);
    RUN_TEST(test_sync_now_clears_suppression);

    // On-demand sync
    RUN_TEST(test_sync_now_applies_time_in_off_mode);
    RUN_TEST(test_sync_now_starts_sntp_when_not_running);
    RUN_TEST(test_sync_now_uses_configured_server);
    RUN_TEST(test_sync_now_times_out_without_event);
    RUN_TEST(test_sync_now_restarts_running_client);
    RUN_TEST(test_sync_now_restart_failure_returns_false);
    RUN_TEST(test_sync_now_stops_sntp_in_off_mode);
    RUN_TEST(test_sync_now_keeps_sntp_running_in_continuous_mode);

    return UNITY_END();
}
