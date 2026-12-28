#include <Arduino.h>
#include <unity.h>
#include "hal/sntp_hal_impl.h"

/**
 * @file test_sntp_hal_impl.cpp
 * @brief Hardware smoke tests for hal::SntpHalImpl (lwIP SNTP client).
 *
 * Exercises the client lifecycle against the real lwIP stack without
 * requiring a reachable time server: start/stop toggles the running
 * state, start is idempotent while running, and no sync event is
 * reported without a completed synchronization. End-to-end sync
 * behavior is covered by the e2e suite (cmd=ntp_sync against a
 * reachable server on the real LAN).
 */

/**
 * @brief start() starts the SNTP client against the given server, and
 *        a second start while running is accepted (idempotent).
 */
void test_start_runs_and_is_idempotent()
{
    hal::SntpHalImpl sntp;

    TEST_ASSERT_TRUE(sntp.start("pool.ntp.org"));
    TEST_ASSERT_TRUE(sntp.start("pool.ntp.org"));

    sntp.stop();
}

/**
 * @brief stop() stops the client, and stopping again is a no-op.
 */
void test_stop_is_idempotent()
{
    hal::SntpHalImpl sntp;

    TEST_ASSERT_TRUE(sntp.start("pool.ntp.org"));
    sntp.stop();
    sntp.stop();

    TEST_PASS();
}

/**
 * @brief start() rejects an empty or null server name.
 */
void test_start_rejects_empty_server()
{
    hal::SntpHalImpl sntp;

    TEST_ASSERT_FALSE(sntp.start(nullptr));
    TEST_ASSERT_FALSE(sntp.start(""));

    TEST_PASS();
}

/**
 * @brief take_sync_event() reports no event when no sync completed.
 */
void test_no_sync_event_without_completed_sync()
{
    hal::SntpHalImpl sntp;

    uint32_t epoch = 0;
    TEST_ASSERT_FALSE(sntp.take_sync_event(epoch));
}

void setup()
{
    delay(2000);
    UNITY_BEGIN();

    RUN_TEST(test_start_runs_and_is_idempotent);
    RUN_TEST(test_stop_is_idempotent);
    RUN_TEST(test_start_rejects_empty_server);
    RUN_TEST(test_no_sync_event_without_completed_sync);

    UNITY_END();
}

void loop()
{
}
