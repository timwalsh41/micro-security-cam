#include <unity.h>
#include "ota_service.h"
#include "system_orchestrator.h"
#include "version.h"
#include "mock_log_backend.h"
#include "mock_ota_hal.h"
#include "mock_restart_hal.h"
#include "mock_web_server_hal.h"
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

/**
 * @file test_ota_service.cpp
 * @brief Native unit tests for OtaService and POST /firmware.
 *
 * Exercises auth gating, declared-size bounds, body streaming, exact
 * byte-count validation, deferred restart, build-identity response,
 * disconnect/timeout abort, quiesce ordering and error recovery.
 */

// ============================================================
// Mock ITimeService
// ============================================================

/**
 * @brief Deterministic ITimeService for idle-timeout tests.
 */
class MockTimeService : public ITimeService
{
    public:
        hal::millis_t now_value{0};

        hal::millis_t now() const override
        {
            return now_value;
        }
        void delay_ms(hal::millis_t) override {}
        void delay_us(hal::millis_t) override {}
        void set_unix_offset(uint32_t, uint32_t) override {}
        bool is_time_set() const override
        {
            return false;
        }
        uint32_t unix_now() const override
        {
            return 0;
        }
        std::tm localtime() const override
        {
            return std::tm{};
        }
};

// ============================================================
// Test fixture
// ============================================================

/** @brief MockOtaHal that optionally traces begin()/abort() for ordering checks. */
class TracingOtaHal : public MockOtaHal
{
    public:
        std::vector<std::string>* trace_events{nullptr};

        bool begin(size_t image_size) override
        {
            if (trace_events != nullptr)
            {
                trace_events->push_back("begin");
            }
            return MockOtaHal::begin(image_size);
        }

        bool abort() override
        {
            if (trace_events != nullptr)
            {
                trace_events->push_back("abort");
            }
            return MockOtaHal::abort();
        }
};

/** @brief MockRequestRef that traces auth and declared-size checks. */
class TracingRequestRef : public MockRequestRef
{
    public:
        std::vector<std::string>* events{nullptr};

        const char* auth_header() const override
        {
            if (events != nullptr)
            {
                events->push_back("auth");
            }
            return MockRequestRef::auth_header();
        }

        size_t content_length() const override
        {
            if (events != nullptr)
            {
                events->push_back("size");
            }
            return MockRequestRef::content_length();
        }

        void send_unauthorized() override
        {
            if (events != nullptr)
            {
                events->push_back("401");
            }
            MockRequestRef::send_unauthorized();
        }
};

struct TestFixture
{
    static constexpr const char* PASSWORD = "ota-pass";

    MockLogBackend log_backend;
    MockTimeService time;
    LoggingService logger;
    TracingOtaHal ota_hal;
    MockRestartHal restart_hal;
    MockWebServerHal web_hal;
    OtaService service;
    std::vector<std::string> events;

    explicit TestFixture(const char* initial_password = PASSWORD)
        : logger(log_backend, time)
        , service(ota_hal, restart_hal, time, logger)
    {
        service.register_firmware_route(web_hal, initial_password);
    }

    /** @brief Configures valid Basic auth and a declared Content-Length. */
    void setup_request(size_t declared_size, const char* password = PASSWORD)
    {
        web_hal.mock_request.set_auth("admin", password);
        web_hal.mock_request.set_content_length(declared_size);
    }

    /** @brief Runs a complete body-streamed request with the given chunks. */
    bool upload(const std::vector<std::string>& chunks,
                const char* password = PASSWORD)
    {
        size_t total = 0;
        for (const std::string& chunk : chunks)
        {
            total += chunk.size();
        }
        setup_request(total, password);
        return web_hal.simulate_body_request("/firmware",
                                             hal::HttpMethod::POST, chunks);
    }

    /** @brief Builds the expected 200 JSON with the compiled build identity. */
    static std::string expected_ok_json()
    {
        char version_buf[32] = "unknown";
        version::get_version_string(version_buf, sizeof(version_buf));
        return std::string("{\"result\":\"ok\",\"version\":\"") +
               version_buf + "\"}";
    }

    /** @brief Installs a quiesce callback that records its ordering. */
    void trace_quiesce(bool result)
    {
        service.set_quiesce_callback([this, result]()
                                     {
                                         events.push_back("quiesce");
                                         return result;
                                     });
    }

    /**
     * @brief Drives setup, body chunks and final delivery through a
     *        request that traces auth and size checks.
     */
    bool upload_traced(TracingRequestRef& request,
                       const std::vector<std::string>& chunks)
    {
        size_t total = 0;
        for (const std::string& chunk : chunks)
        {
            total += chunk.size();
        }
        request.set_auth("admin", PASSWORD);
        request.set_content_length(total);
        request.events = &events;

        web_hal.registered_routes[0].handler(request);
        if (request.error_responses_sent > 0 || !request.body_handler)
        {
            return false;
        }
        size_t index = 0;
        for (const std::string& chunk : chunks)
        {
            const uint8_t* data =
                reinterpret_cast<const uint8_t*>(chunk.data());
            if (!request.body_handler(data, chunk.size(), index, total))
            {
                return false;
            }
            index += chunk.size();
        }
        web_hal.registered_routes[0].handler(request);
        return request.responses.size() == 1 &&
               request.responses[0].code == 200;
    }
};

// ============================================================
// Tests
// ============================================================

/**
 * @brief A fresh OtaService reports idle, is not busy and registers
 *        POST /firmware.
 */
void test_initial_state_is_idle()
{
    TestFixture f;

    TEST_ASSERT_EQUAL_STRING("idle", f.service.ota_status());
    TEST_ASSERT_FALSE(f.service.is_busy());
    TEST_ASSERT_EQUAL_INT(1, f.web_hal.registered_routes.size());
    TEST_ASSERT_EQUAL_STRING("/firmware",
                             f.web_hal.registered_routes[0].uri.c_str());
    TEST_ASSERT_EQUAL(hal::HttpMethod::POST,
                      f.web_hal.registered_routes[0].method);
}

/**
 * @brief With no configured web password, POST /firmware returns 401
 *        before quiesce, capability query or flash begin.
 */
void test_no_password_refuses_401()
{
    TestFixture f(nullptr);
    f.trace_quiesce(true);
    f.setup_request(8, "");

    TEST_ASSERT_TRUE(f.web_hal.simulate_body_request(
        "/firmware", hal::HttpMethod::POST, {std::string(8, '\xE9')}));

    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.responses.size());
    TEST_ASSERT_EQUAL_INT(401, f.web_hal.mock_request.responses[0].code);
    TEST_ASSERT_EQUAL_STRING("{\"error\":\"authentication required\"}",
                             f.web_hal.mock_request.responses[0].body.c_str());
    TEST_ASSERT_EQUAL_INT(0, f.events.size());
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.capabilities_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.begin_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.abort_call_count);
    TEST_ASSERT_EQUAL_STRING("error", f.service.ota_status());
}

/**
 * @brief Invalid Basic auth sends exactly one 401 challenge response and
 *        never quiesces capture or opens an OTA handle.
 */
void test_invalid_auth_returns_single_401_challenge()
{
    TestFixture f;
    f.trace_quiesce(true);
    f.setup_request(8, "wrong");

    TEST_ASSERT_TRUE(f.web_hal.simulate_body_request(
        "/firmware", hal::HttpMethod::POST, {std::string(8, '\xE9')}));

    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.responses.size());
    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.error_responses_sent);
    TEST_ASSERT_EQUAL_INT(401, f.web_hal.mock_request.responses[0].code);
    TEST_ASSERT_EQUAL_STRING("{\"error\":\"authentication required\"}",
                             f.web_hal.mock_request.responses[0].body.c_str());
    TEST_ASSERT_EQUAL_INT(0, f.events.size());
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.begin_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.abort_call_count);
    TEST_ASSERT_FALSE(f.service.is_busy());
}

/**
 * @brief A missing or zero Content-Length returns 400 before quiesce or
 *        flash begin.
 */
void test_missing_content_length_returns_400()
{
    TestFixture f;
    f.trace_quiesce(true);
    f.web_hal.mock_request.set_auth("admin", TestFixture::PASSWORD);

    TEST_ASSERT_TRUE(f.web_hal.simulate_body_request(
        "/firmware", hal::HttpMethod::POST, {std::string(8, '\xE9')}));

    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.responses.size());
    TEST_ASSERT_EQUAL_INT(400, f.web_hal.mock_request.responses[0].code);
    TEST_ASSERT_EQUAL_INT(0, f.events.size());
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.begin_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.abort_call_count);
}

/**
 * @brief A declared size above OtaCapabilities::max_image_size returns 413
 *        before quiesce or flash begin.
 */
void test_declared_size_above_max_returns_413()
{
    TestFixture f;
    f.trace_quiesce(true);
    f.setup_request(f.ota_hal.capabilities_result.max_image_size + 1);

    TEST_ASSERT_TRUE(f.web_hal.simulate_body_request(
        "/firmware", hal::HttpMethod::POST, {std::string(4, '\xE9')}));

    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.responses.size());
    TEST_ASSERT_EQUAL_INT(413, f.web_hal.mock_request.responses[0].code);
    TEST_ASSERT_EQUAL_STRING("{\"error\":\"firmware too large\"}",
                             f.web_hal.mock_request.responses[0].body.c_str());
    TEST_ASSERT_EQUAL_INT(0, f.events.size());
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.begin_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.abort_call_count);
    TEST_ASSERT_EQUAL_STRING("error", f.service.ota_status());
}

/**
 * @brief A declared size equal to the reported maximum is accepted.
 */
void test_declared_size_equal_to_max_is_accepted()
{
    TestFixture f;
    const size_t max_size = f.ota_hal.capabilities_result.max_image_size;
    f.setup_request(max_size);

    f.web_hal.registered_routes[0].handler(f.web_hal.mock_request);

    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.begin_call_count);
    TEST_ASSERT_EQUAL(max_size, f.ota_hal.last_image_size);
    TEST_ASSERT_EQUAL_STRING("uploading", f.service.ota_status());
    TEST_ASSERT_TRUE(f.service.is_busy());
}

/**
 * @brief When capabilities report no usable OTA slot, setup returns 503
 *        without quiescing or opening an update.
 */
void test_capabilities_failure_returns_503()
{
    TestFixture f;
    f.trace_quiesce(true);
    f.ota_hal.capabilities_available = false;
    f.setup_request(8);

    TEST_ASSERT_TRUE(f.web_hal.simulate_body_request(
        "/firmware", hal::HttpMethod::POST, {std::string(8, '\xE9')}));

    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.responses.size());
    TEST_ASSERT_EQUAL_INT(503, f.web_hal.mock_request.responses[0].code);
    TEST_ASSERT_EQUAL_INT(0, f.events.size());
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.begin_call_count);
}

/**
 * @brief A complete upload matching Content-Length calls finish(),
 *        schedules a deferred restart, returns 200 JSON with the build
 *        identity and enters the applying state.
 */
void test_complete_upload_finishes_and_schedules_restart()
{
    TestFixture f;
    f.trace_quiesce(true);
    std::vector<std::string> chunks = {"\xE9\x01\x02", "\x03\x04\x05\x06",
                                       "\x07\x08"};

    TEST_ASSERT_TRUE(f.upload(chunks));

    TEST_ASSERT_EQUAL_INT(1, f.events.size());
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.capabilities_call_count);
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.begin_call_count);
    TEST_ASSERT_EQUAL(9, f.ota_hal.last_image_size);
    TEST_ASSERT_EQUAL_INT(3, f.ota_hal.write_chunk_call_count);
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.finish_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.abort_call_count);
    TEST_ASSERT_EQUAL(9, f.ota_hal.written_image.size());
    TEST_ASSERT_EQUAL_MEMORY("\xE9\x01\x02\x03\x04\x05\x06\x07\x08",
                             f.ota_hal.written_image.data(), 9);

    TEST_ASSERT_EQUAL_INT(1, f.restart_hal.schedule_count);
    TEST_ASSERT_EQUAL(SystemOrchestrator::REBOOT_DELAY_MS,
                      f.restart_hal.last_delay_ms);

    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.responses.size());
    TEST_ASSERT_EQUAL_INT(200, f.web_hal.mock_request.responses[0].code);
    TEST_ASSERT_EQUAL_STRING("application/json",
                             f.web_hal.mock_request.responses[0].content_type.c_str());
    TEST_ASSERT_EQUAL_STRING(TestFixture::expected_ok_json().c_str(),
                             f.web_hal.mock_request.responses[0].body.c_str());

    TEST_ASSERT_EQUAL_STRING("applying", f.service.ota_status());
    TEST_ASSERT_TRUE(f.service.is_busy());
    TEST_ASSERT_TRUE(f.web_hal.mock_request.final_handler_invoked);
    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.on_body_call_count);
    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.on_disconnect_call_count);
}

/**
 * @brief Quiesce runs exactly once and strictly before OtaHal::begin().
 */
void test_quiesce_ordering_before_begin()
{
    TestFixture f;
    f.ota_hal.trace_events = &f.events;
    f.trace_quiesce(true);

    TEST_ASSERT_TRUE(f.upload({"\xE9\x01", "\x02\x03"}));

    TEST_ASSERT_EQUAL_INT(2, f.events.size());
    TEST_ASSERT_EQUAL_STRING("quiesce", f.events[0].c_str());
    TEST_ASSERT_EQUAL_STRING("begin", f.events[1].c_str());
}

/**
 * @brief A failing quiesce callback aborts cleanly without beginning an
 *        update, sends one error response and allows a later upload.
 */
void test_quiesce_failure_aborts_without_begin()
{
    TestFixture f;
    f.trace_quiesce(false);
    f.setup_request(8);

    TEST_ASSERT_TRUE(f.web_hal.simulate_body_request(
        "/firmware", hal::HttpMethod::POST, {std::string(8, '\xE9')}));

    TEST_ASSERT_EQUAL_INT(1, f.events.size());
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.begin_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.abort_call_count);
    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.responses.size());
    TEST_ASSERT_EQUAL_INT(503, f.web_hal.mock_request.responses[0].code);
    TEST_ASSERT_EQUAL_STRING("error", f.service.ota_status());

    f.service.set_quiesce_callback([]() { return true; });
    TEST_ASSERT_TRUE(f.upload({"\xE9\x01", "\x02\x03"}));
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.finish_call_count);
}

/**
 * @brief A failing OtaHal::begin() aborts and sends one 500 error,
 *        leaving the service ready for a subsequent upload.
 */
void test_begin_failure_aborts_and_allows_retry()
{
    TestFixture f;
    f.ota_hal.begin_result = false;
    f.setup_request(4);

    TEST_ASSERT_TRUE(f.web_hal.simulate_body_request(
        "/firmware", hal::HttpMethod::POST, {std::string(4, '\xE9')}));

    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.begin_call_count);
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.abort_call_count);
    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.responses.size());
    TEST_ASSERT_EQUAL_INT(500, f.web_hal.mock_request.responses[0].code);
    TEST_ASSERT_EQUAL_STRING("error", f.service.ota_status());

    f.ota_hal.begin_result = true;
    TEST_ASSERT_TRUE(f.upload({"\xE9\x01\x02\x03"}));
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.finish_call_count);
}

/**
 * @brief A rejected chunk write aborts the update, emits exactly one
 *        error response and allows a subsequent upload.
 */
void test_write_failure_aborts_and_rejects_body_once()
{
    TestFixture f;
    f.ota_hal.write_chunk_result = false;
    f.setup_request(8);

    TEST_ASSERT_TRUE(f.web_hal.simulate_body_request(
        "/firmware", hal::HttpMethod::POST,
        {std::string(4, '\xE9'), std::string(4, '\x01')}));

    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.write_chunk_call_count);
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.abort_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.finish_call_count);
    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.rejection_count);
    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.error_responses_sent);
    TEST_ASSERT_FALSE(f.web_hal.mock_request.final_handler_invoked);
    TEST_ASSERT_EQUAL_STRING("error", f.service.ota_status());

    f.ota_hal.write_chunk_result = true;
    TEST_ASSERT_TRUE(f.upload({"\xE9\x01\x02\x03\x04\x05\x06\x07\x08"}));
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.finish_call_count);
}

/**
 * @brief A failing OtaHal::finish() aborts, avoids scheduling a restart
 *        and allows a subsequent upload.
 */
void test_finish_failure_aborts_without_restart()
{
    TestFixture f;
    f.ota_hal.finish_result = false;
    f.setup_request(4);

    TEST_ASSERT_TRUE(f.web_hal.simulate_body_request(
        "/firmware", hal::HttpMethod::POST, {std::string(4, '\xE9')}));

    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.finish_call_count);
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.abort_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.restart_hal.schedule_count);
    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.responses.size());
    TEST_ASSERT_EQUAL_INT(500, f.web_hal.mock_request.responses[0].code);
    TEST_ASSERT_EQUAL_STRING("error", f.service.ota_status());

    f.ota_hal.finish_result = true;
    TEST_ASSERT_TRUE(f.upload({"\xE9\x01\x02\x03"}));
    TEST_ASSERT_EQUAL_INT(1, f.restart_hal.schedule_count);
}

/**
 * @brief A body shorter than the declared Content-Length is rejected with
 *        400 on final delivery and aborts the update.
 */
void test_short_delivered_bytes_rejected()
{
    TestFixture f;
    f.setup_request(10);

    TEST_ASSERT_TRUE(f.web_hal.simulate_body_request(
        "/firmware", hal::HttpMethod::POST,
        {std::string(4, '\xE9'), std::string(2, '\x01')}));

    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.finish_call_count);
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.abort_call_count);
    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.responses.size());
    TEST_ASSERT_EQUAL_INT(400, f.web_hal.mock_request.responses[0].code);
    TEST_ASSERT_EQUAL_STRING("error", f.service.ota_status());
}

/**
 * @brief A client disconnect mid-upload aborts the OTA handle and resets
 *        state so a later upload succeeds.
 */
void test_disconnect_aborts_and_allows_subsequent_upload()
{
    TestFixture f;
    f.setup_request(8);

    f.web_hal.registered_routes[0].handler(f.web_hal.mock_request);
    TEST_ASSERT_EQUAL_STRING("uploading", f.service.ota_status());

    const std::string first_chunk(4, '\xE9');
    const uint8_t* data = reinterpret_cast<const uint8_t*>(first_chunk.data());
    TEST_ASSERT_TRUE(f.web_hal.mock_request.body_handler(data, 4, 0, 8));

    f.web_hal.mock_request.simulate_disconnect();

    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.abort_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.finish_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.restart_hal.schedule_count);
    TEST_ASSERT_EQUAL_STRING("error", f.service.ota_status());
    TEST_ASSERT_FALSE(f.service.is_busy());

    TEST_ASSERT_TRUE(f.upload({"\xE9\x01\x02\x03\x04\x05\x06\x07\x08"}));
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.finish_call_count);
    TEST_ASSERT_EQUAL_INT(1, f.restart_hal.schedule_count);
}

/**
 * @brief No idle timeout fires before 30 s of inactivity while ticking.
 */
void test_no_timeout_before_30s()
{
    TestFixture f;
    f.setup_request(8);
    f.web_hal.registered_routes[0].handler(f.web_hal.mock_request);

    const std::string chunk(4, '\xE9');
    const uint8_t* data = reinterpret_cast<const uint8_t*>(chunk.data());
    TEST_ASSERT_TRUE(f.web_hal.mock_request.body_handler(data, 4, 0, 8));

    f.time.now_value = OtaService::IDLE_TIMEOUT_MS - 1;
    f.service.tick();

    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.abort_call_count);
    TEST_ASSERT_EQUAL_STRING("uploading", f.service.ota_status());
    TEST_ASSERT_TRUE(f.service.is_busy());
}

/**
 * @brief 30 s of body inactivity aborts the upload via tick() and allows
 *        a subsequent upload.
 */
void test_idle_timeout_aborts_after_30s()
{
    TestFixture f;
    f.setup_request(8);
    f.web_hal.registered_routes[0].handler(f.web_hal.mock_request);

    const std::string chunk(4, '\xE9');
    const uint8_t* data = reinterpret_cast<const uint8_t*>(chunk.data());
    TEST_ASSERT_TRUE(f.web_hal.mock_request.body_handler(data, 4, 0, 8));

    f.time.now_value = OtaService::IDLE_TIMEOUT_MS;
    f.service.tick();

    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.abort_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.finish_call_count);
    TEST_ASSERT_EQUAL_STRING("error", f.service.ota_status());
    TEST_ASSERT_FALSE(f.service.is_busy());

    TEST_ASSERT_TRUE(f.upload({"\xE9\x01\x02\x03\x04\x05\x06\x07\x08"}));
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.finish_call_count);
}

/**
 * @brief confirm_boot() delegates directly to OtaHal::confirm_boot().
 */
void test_confirm_boot_delegates()
{
    TestFixture f;

    TEST_ASSERT_FALSE(f.service.confirm_boot());
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.confirm_boot_call_count);

    f.ota_hal.confirm_boot_result = true;
    TEST_ASSERT_TRUE(f.service.confirm_boot());
    TEST_ASSERT_EQUAL_INT(2, f.ota_hal.confirm_boot_call_count);
}

/**
 * @brief A new upload arriving while one is active is refused with 409
 *        and does not disturb the active OTA handle.
 */
void test_concurrent_upload_refused_409()
{
    TestFixture f;
    f.setup_request(8);
    f.web_hal.registered_routes[0].handler(f.web_hal.mock_request);
    TEST_ASSERT_EQUAL_STRING("uploading", f.service.ota_status());

    MockRequestRef second;
    second.set_auth("admin", TestFixture::PASSWORD);
    second.set_content_length(4);
    f.service.handle_firmware_request(second);

    TEST_ASSERT_EQUAL_INT(1, second.responses.size());
    TEST_ASSERT_EQUAL_INT(409, second.responses[0].code);
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.begin_call_count);
    TEST_ASSERT_EQUAL_STRING("uploading", f.service.ota_status());
}

/**
 * @brief An auth failure leaves the service recoverable for a valid
 *        upload without aborting any previous boot slot.
 */
void test_error_recovery_after_auth_failure()
{
    TestFixture f;
    f.setup_request(8, "bad-password");
    f.web_hal.simulate_body_request("/firmware", hal::HttpMethod::POST,
                                    {std::string(8, '\xE9')});
    TEST_ASSERT_EQUAL_STRING("error", f.service.ota_status());
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.abort_call_count);

    TEST_ASSERT_TRUE(f.upload({"\xE9\x01\x02\x03\x04\x05\x06\x07\x08"}));
    TEST_ASSERT_EQUAL_INT(200, f.web_hal.mock_request.responses[0].code);
    TEST_ASSERT_EQUAL_STRING("applying", f.service.ota_status());
}

/**
 * @brief Out-of-order or oversized body chunks abort the upload and
 *        reject the body once.
 */
void test_out_of_order_chunk_rejected()
{
    TestFixture f;
    f.setup_request(8);
    f.web_hal.registered_routes[0].handler(f.web_hal.mock_request);

    const std::string chunk(4, '\xE9');
    const uint8_t* data = reinterpret_cast<const uint8_t*>(chunk.data());
    TEST_ASSERT_TRUE(f.web_hal.mock_request.body_handler(data, 4, 0, 8));
    TEST_ASSERT_FALSE(f.web_hal.mock_request.body_handler(data, 4, 0, 8));

    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.write_chunk_call_count);
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.abort_call_count);
    TEST_ASSERT_EQUAL_STRING("error", f.service.ota_status());
}

/**
 * @brief Quiesce runs after auth and declared-size checks and strictly
 *        before OtaHal::begin() on the first accepted body chunk.
 */
void test_quiesce_ordering_after_auth_and_size_before_begin()
{
    TestFixture f;
    f.ota_hal.trace_events = &f.events;
    f.trace_quiesce(true);

    TracingRequestRef request;
    TEST_ASSERT_TRUE(f.upload_traced(request, {"\xE9\x01", "\x02\x03"}));

    TEST_ASSERT_EQUAL_INT(4, f.events.size());
    TEST_ASSERT_EQUAL_STRING("auth", f.events[0].c_str());
    TEST_ASSERT_EQUAL_STRING("size", f.events[1].c_str());
    TEST_ASSERT_EQUAL_STRING("quiesce", f.events[2].c_str());
    TEST_ASSERT_EQUAL_STRING("begin", f.events[3].c_str());
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.begin_call_count);
    TEST_ASSERT_EQUAL_INT(2, f.ota_hal.write_chunk_call_count);
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.finish_call_count);
}

/**
 * @brief The quiesce seam is invoked exactly once across setup, multiple
 *        body chunks and final delivery of a single upload.
 */
void test_quiesce_invoked_exactly_once_for_multi_chunk_upload()
{
    TestFixture f;
    int quiesce_calls = 0;
    f.service.set_quiesce_callback([&quiesce_calls]()
                                   {
                                       quiesce_calls++;
                                       return true;
                                   });

    TEST_ASSERT_TRUE(f.upload({"\xE9\x01", "\x02", "\x03\x04", "\x05"}));

    TEST_ASSERT_EQUAL_INT(1, quiesce_calls);
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.begin_call_count);
    TEST_ASSERT_EQUAL_INT(4, f.ota_hal.write_chunk_call_count);
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.finish_call_count);
}

/**
 * @brief Unauthorized and oversized uploads are rejected before the
 *        quiesce seam, leaving capture and the flash slot untouched.
 */
void test_unauthorized_and_oversized_requests_never_quiesce()
{
    TestFixture f;
    int quiesce_calls = 0;
    f.service.set_quiesce_callback([&quiesce_calls]()
                                   {
                                       quiesce_calls++;
                                       return true;
                                   });

    f.setup_request(8, "wrong-password");
    TEST_ASSERT_TRUE(f.web_hal.simulate_body_request(
        "/firmware", hal::HttpMethod::POST, {std::string(8, '\xE9')}));
    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.responses.size());
    TEST_ASSERT_EQUAL_INT(401, f.web_hal.mock_request.responses[0].code);
    TEST_ASSERT_EQUAL_INT(0, quiesce_calls);
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.begin_call_count);

    TestFixture g;
    int g_quiesce_calls = 0;
    g.service.set_quiesce_callback([&g_quiesce_calls]()
                                   {
                                       g_quiesce_calls++;
                                       return true;
                                   });
    g.setup_request(g.ota_hal.capabilities_result.max_image_size + 1);
    TEST_ASSERT_TRUE(g.web_hal.simulate_body_request(
        "/firmware", hal::HttpMethod::POST, {std::string(4, '\xE9')}));
    TEST_ASSERT_EQUAL_INT(1, g.web_hal.mock_request.responses.size());
    TEST_ASSERT_EQUAL_INT(413, g.web_hal.mock_request.responses[0].code);
    TEST_ASSERT_EQUAL_INT(0, g_quiesce_calls);
    TEST_ASSERT_EQUAL_INT(0, g.ota_hal.begin_call_count);
}

/**
 * @brief A failed quiesce aborts cleanly without calling OtaHal::abort()
 *        (no update was begun), resets OTA state and allows a later upload.
 */
void test_quiesce_failure_aborts_cleanly_and_resets_state()
{
    TestFixture f;
    f.ota_hal.trace_events = &f.events;
    f.trace_quiesce(false);
    f.setup_request(8);

    TEST_ASSERT_TRUE(f.web_hal.simulate_body_request(
        "/firmware", hal::HttpMethod::POST, {std::string(8, '\xE9')}));

    TEST_ASSERT_EQUAL_INT(1, f.events.size());
    TEST_ASSERT_EQUAL_STRING("quiesce", f.events[0].c_str());
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.begin_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.abort_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.write_chunk_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.finish_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.restart_hal.schedule_count);
    TEST_ASSERT_EQUAL_INT(0, f.web_hal.mock_request.body_chunks.size());
    TEST_ASSERT_FALSE(f.web_hal.mock_request.final_handler_invoked);
    TEST_ASSERT_EQUAL_INT(1, f.web_hal.mock_request.responses.size());
    TEST_ASSERT_EQUAL_INT(503, f.web_hal.mock_request.responses[0].code);
    TEST_ASSERT_FALSE(f.service.is_busy());
    TEST_ASSERT_EQUAL_STRING("error", f.service.ota_status());

    f.service.set_quiesce_callback([]() { return true; });
    TEST_ASSERT_TRUE(f.upload({"\xE9\x01\x02\x03"}));
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.begin_call_count);
    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.finish_call_count);
    TEST_ASSERT_EQUAL_STRING("applying", f.service.ota_status());
}

/**
 * @brief A disconnect abort leaves capture quiesced with no auto-resume
 *        on subsequent ticks or disconnect events.
 */
void test_disconnect_abort_leaves_capture_quiesced_without_auto_resume()
{
    TestFixture f;
    bool capture_quiesced = false;
    int quiesce_calls = 0;
    f.service.set_quiesce_callback([&capture_quiesced, &quiesce_calls]()
                                   {
                                       quiesce_calls++;
                                       capture_quiesced = true;
                                       return true;
                                   });
    f.setup_request(8);
    f.web_hal.registered_routes[0].handler(f.web_hal.mock_request);

    const std::string chunk(4, '\xE9');
    const uint8_t* data = reinterpret_cast<const uint8_t*>(chunk.data());
    TEST_ASSERT_TRUE(f.web_hal.mock_request.body_handler(data, 4, 0, 8));
    f.web_hal.mock_request.simulate_disconnect();

    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.abort_call_count);
    TEST_ASSERT_EQUAL_INT(1, quiesce_calls);
    TEST_ASSERT_TRUE(capture_quiesced);

    f.time.now_value = OtaService::IDLE_TIMEOUT_MS * 2;
    f.service.tick();
    f.service.on_disconnect();

    TEST_ASSERT_EQUAL_INT(1, quiesce_calls);
    TEST_ASSERT_TRUE(capture_quiesced);
    TEST_ASSERT_FALSE(f.service.is_busy());
}

/**
 * @brief A body-write failure abort leaves capture quiesced with no
 *        auto-resume on subsequent ticks.
 */
void test_write_failure_abort_leaves_capture_quiesced_without_auto_resume()
{
    TestFixture f;
    bool capture_quiesced = false;
    int quiesce_calls = 0;
    f.service.set_quiesce_callback([&capture_quiesced, &quiesce_calls]()
                                   {
                                       quiesce_calls++;
                                       capture_quiesced = true;
                                       return true;
                                   });
    f.ota_hal.write_chunk_result = false;
    TEST_ASSERT_TRUE(f.upload({"\xE9\x01", "\x02\x03"}));

    TEST_ASSERT_EQUAL_INT(1, f.ota_hal.abort_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.ota_hal.finish_call_count);
    TEST_ASSERT_EQUAL_INT(0, f.restart_hal.schedule_count);

    f.service.tick();
    TEST_ASSERT_EQUAL_INT(1, quiesce_calls);
    TEST_ASSERT_TRUE(capture_quiesced);
    TEST_ASSERT_FALSE(f.service.is_busy());
}

// ============================================================
// Test runner
// ============================================================

void setUp() {}
void tearDown() {}

int main()
{
    UNITY_BEGIN();

    RUN_TEST(test_initial_state_is_idle);
    RUN_TEST(test_no_password_refuses_401);
    RUN_TEST(test_invalid_auth_returns_single_401_challenge);
    RUN_TEST(test_missing_content_length_returns_400);
    RUN_TEST(test_declared_size_above_max_returns_413);
    RUN_TEST(test_declared_size_equal_to_max_is_accepted);
    RUN_TEST(test_capabilities_failure_returns_503);
    RUN_TEST(test_complete_upload_finishes_and_schedules_restart);
    RUN_TEST(test_quiesce_ordering_before_begin);
    RUN_TEST(test_quiesce_failure_aborts_without_begin);
    RUN_TEST(test_begin_failure_aborts_and_allows_retry);
    RUN_TEST(test_write_failure_aborts_and_rejects_body_once);
    RUN_TEST(test_finish_failure_aborts_without_restart);
    RUN_TEST(test_short_delivered_bytes_rejected);
    RUN_TEST(test_disconnect_aborts_and_allows_subsequent_upload);
    RUN_TEST(test_no_timeout_before_30s);
    RUN_TEST(test_idle_timeout_aborts_after_30s);
    RUN_TEST(test_confirm_boot_delegates);
    RUN_TEST(test_concurrent_upload_refused_409);
    RUN_TEST(test_error_recovery_after_auth_failure);
    RUN_TEST(test_out_of_order_chunk_rejected);
    RUN_TEST(test_quiesce_ordering_after_auth_and_size_before_begin);
    RUN_TEST(test_quiesce_invoked_exactly_once_for_multi_chunk_upload);
    RUN_TEST(test_unauthorized_and_oversized_requests_never_quiesce);
    RUN_TEST(test_quiesce_failure_aborts_cleanly_and_resets_state);
    RUN_TEST(test_disconnect_abort_leaves_capture_quiesced_without_auto_resume);
    RUN_TEST(test_write_failure_abort_leaves_capture_quiesced_without_auto_resume);

    return UNITY_END();
}
