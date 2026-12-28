#include <unity.h>
#include "mock_web_server_hal.h"
#include "web_auth_util.h"

/**
 * @file test_web_server_body.cpp
 * @brief Native unit tests for the IRequestRef body-streaming contract.
 *
 * Tests cover content_length(), on_body() chunk delivery, on_disconnect(),
 * and BodyHandler rejection semantics through MockRequestRef.
 */

/**
 * @brief content_length() returns 0 when no Content-Length header is present.
 */
void test_content_length_zero_when_header_absent()
{
    MockRequestRef request;
    TEST_ASSERT_EQUAL_UINT(0, request.content_length());
}

/**
 * @brief content_length() reports the declared value when the header is present.
 */
void test_content_length_reports_configured_value()
{
    MockRequestRef request;
    request.set_content_length(123456);
    TEST_ASSERT_EQUAL_UINT(123456, request.content_length());
}

/**
 * @brief simulate_body_request() delivers ordered chunks with index/total and auth access.
 */
void test_body_chunks_delivered_in_order_with_index_total_and_auth()
{
    MockWebServerHal hal;
    std::string observed_auth;
    size_t observed_length{0};
    int body_call_count{0};

    hal.on("/firmware", hal::HttpMethod::POST,
           [&](hal::IRequestRef& request)
           {
               request.on_body([&](const uint8_t* data, size_t len,
                                   size_t index, size_t total)
               {
                   observed_auth = request.auth_header();
                   observed_length = request.content_length();
                   body_call_count++;
                   TEST_ASSERT_EQUAL_UINT(9, total);
                   TEST_ASSERT_EQUAL_UINT(index == 0 ? 0 : 4, index);
                   TEST_ASSERT_EQUAL_UINT(index == 0 ? 4 : 5, len);
                   if (index == 0)
                   {
                       TEST_ASSERT_EQUAL_MEMORY("ABCD", data, 4);
                   }
                   else
                   {
                       TEST_ASSERT_EQUAL_MEMORY("EFGHI", data, 5);
                   }
                   return true;
               });
           });

    hal.mock_request.set_auth("admin", "secret");
    hal.mock_request.set_content_length(9);
    TEST_ASSERT_TRUE(hal.simulate_body_request("/firmware", hal::HttpMethod::POST,
                                               {"ABCD", "EFGHI"}));
    // The route handler runs once at header-arrival to register on_body()
    // and once on final delivery, mirroring ESPAsyncWebServer's onBody/onRequest.
    TEST_ASSERT_EQUAL_INT(2, hal.mock_request.on_body_call_count);
    TEST_ASSERT_EQUAL_INT(2, body_call_count);
    TEST_ASSERT_TRUE(check_basic_auth(observed_auth.c_str(), "secret"));
    TEST_ASSERT_EQUAL_UINT(9, observed_length);
    TEST_ASSERT_EQUAL_UINT(2, hal.mock_request.body_chunks.size());
    TEST_ASSERT_EQUAL_STRING("ABCDEFGHI", hal.mock_request.body_received.c_str());
    TEST_ASSERT_TRUE(hal.mock_request.final_handler_invoked);
    TEST_ASSERT_EQUAL_INT(0, hal.mock_request.error_responses_sent);
}

/**
 * @brief A BodyHandler returning false emits one error response, ignores
 *        remaining chunks and suppresses final delivery.
 */
void test_body_rejection_sends_one_error_response_and_suppresses_final_handler()
{
    MockWebServerHal hal;
    int body_calls{0};

    hal.on("/firmware", hal::HttpMethod::POST,
           [&](hal::IRequestRef& request)
           {
               request.on_body([&](const uint8_t*, size_t, size_t, size_t)
               {
                   body_calls++;
                   return false;
               });
           });

    hal.mock_request.set_content_length(12);
    TEST_ASSERT_TRUE(hal.simulate_body_request("/firmware", hal::HttpMethod::POST,
                                               {"AAAA", "BBBB", "CCCC"}));
    TEST_ASSERT_EQUAL_INT(1, body_calls);
    TEST_ASSERT_TRUE(hal.mock_request.body_rejected);
    TEST_ASSERT_EQUAL_INT(1, hal.mock_request.rejection_count);
    TEST_ASSERT_EQUAL_UINT(1, hal.mock_request.responses.size());
    TEST_ASSERT_EQUAL_INT(400, hal.mock_request.responses[0].code);
    TEST_ASSERT_EQUAL_INT(1, hal.mock_request.error_responses_sent);
    TEST_ASSERT_EQUAL_UINT(1, hal.mock_request.body_chunks.size());
    TEST_ASSERT_EQUAL_UINT(2, hal.mock_request.chunks_ignored_after_rejection);
    TEST_ASSERT_FALSE(hal.mock_request.final_handler_invoked);
}

/**
 * @brief A rejection after the body handler sent its own error emits no duplicate.
 */
void test_body_handler_own_error_response_not_duplicated_on_rejection()
{
    MockWebServerHal hal;

    hal.on("/firmware", hal::HttpMethod::POST,
           [&](hal::IRequestRef& request)
           {
               request.on_body([&](const uint8_t*, size_t, size_t, size_t)
               {
                   request.send_unauthorized();
                   return false;
               });
           });

    hal.mock_request.set_content_length(8);
    TEST_ASSERT_TRUE(hal.simulate_body_request("/firmware", hal::HttpMethod::POST,
                                               {"AAAA", "BBBB"}));
    TEST_ASSERT_EQUAL_UINT(1, hal.mock_request.responses.size());
    TEST_ASSERT_EQUAL_INT(401, hal.mock_request.responses[0].code);
    TEST_ASSERT_EQUAL_INT(1, hal.mock_request.error_responses_sent);
    TEST_ASSERT_EQUAL_UINT(1, hal.mock_request.chunks_ignored_after_rejection);
    TEST_ASSERT_FALSE(hal.mock_request.final_handler_invoked);
}

/**
 * @brief simulate_disconnect() fires the route's registered disconnect callback.
 */
void test_disconnect_invokes_registered_callback()
{
    MockWebServerHal hal;
    bool disconnected{false};

    hal.on("/firmware", hal::HttpMethod::POST,
           [&](hal::IRequestRef& request)
           {
               request.on_disconnect([&]() { disconnected = true; });
           });

    TEST_ASSERT_TRUE(hal.simulate_body_request("/firmware", hal::HttpMethod::POST,
                                               {"AAAA"}));
    // Registered once in the setup phase and again on final delivery.
    TEST_ASSERT_EQUAL_INT(2, hal.mock_request.on_disconnect_call_count);
    hal.mock_request.simulate_disconnect();
    TEST_ASSERT_EQUAL_INT(1, hal.mock_request.disconnect_callback_invocations);
    TEST_ASSERT_TRUE(disconnected);
}

/**
 * @brief Existing routes remain unchanged when no body callback is registered.
 */
void test_existing_routes_unchanged_without_body_callback()
{
    MockWebServerHal hal;
    int handler_calls{0};

    hal.on("/status", hal::HttpMethod::GET,
           [&](hal::IRequestRef& request)
           {
               handler_calls++;
               request.send(200, "application/json", "{\"ok\":true}");
           });

    TEST_ASSERT_TRUE(hal.simulate_request("/status", hal::HttpMethod::GET));
    TEST_ASSERT_EQUAL_INT(1, handler_calls);
    TEST_ASSERT_EQUAL_INT(0, hal.mock_request.on_body_call_count);
    TEST_ASSERT_EQUAL_INT(0, hal.mock_request.on_disconnect_call_count);
    TEST_ASSERT_TRUE(hal.mock_request.final_handler_invoked);
    TEST_ASSERT_EQUAL_UINT(1, hal.mock_request.responses.size());
    TEST_ASSERT_EQUAL_INT(200, hal.mock_request.responses[0].code);
}

int main()
{
    UNITY_BEGIN();
    RUN_TEST(test_content_length_zero_when_header_absent);
    RUN_TEST(test_content_length_reports_configured_value);
    RUN_TEST(test_body_chunks_delivered_in_order_with_index_total_and_auth);
    RUN_TEST(test_body_rejection_sends_one_error_response_and_suppresses_final_handler);
    RUN_TEST(test_body_handler_own_error_response_not_duplicated_on_rejection);
    RUN_TEST(test_disconnect_invokes_registered_callback);
    RUN_TEST(test_existing_routes_unchanged_without_body_callback);
    return UNITY_END();
}
