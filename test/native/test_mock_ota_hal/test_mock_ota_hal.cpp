#include <unity.h>
#include "mock_ota_hal.h"
#include <cstring>
#include <vector>

/**
 * @file test_mock_ota_hal.cpp
 * @brief Native conformance tests for MockOtaHal.
 *
 * Verifies the default state, configurable capabilities and return
 * values, and call/chunk recording that downstream OtaService tests
 * rely on.
 */

/**
 * @brief A fresh mock reports usable capabilities and no recorded calls.
 */
void test_default_state()
{
    MockOtaHal mock;

    TEST_ASSERT_EQUAL_INT(0, mock.capabilities_call_count);
    TEST_ASSERT_EQUAL_INT(0, mock.begin_call_count);
    TEST_ASSERT_EQUAL_INT(0, mock.write_chunk_call_count);
    TEST_ASSERT_EQUAL_INT(0, mock.finish_call_count);
    TEST_ASSERT_EQUAL_INT(0, mock.abort_call_count);
    TEST_ASSERT_EQUAL_INT(0, mock.confirm_boot_call_count);
    TEST_ASSERT_EQUAL_UINT32(0, mock.last_image_size);
    TEST_ASSERT_EQUAL_UINT32(0, mock.written_chunks.size());
    TEST_ASSERT_EQUAL_UINT32(0, mock.written_image.size());

    hal::OtaCapabilities caps{0, false};
    TEST_ASSERT_TRUE(mock.capabilities(caps));
    TEST_ASSERT_TRUE(caps.max_image_size > 0);
    TEST_ASSERT_TRUE(caps.supports_rollback);
    TEST_ASSERT_EQUAL_INT(1, mock.capabilities_call_count);
}

/**
 * @brief Configurable capabilities and availability are reported verbatim.
 */
void test_configurable_capabilities()
{
    MockOtaHal mock;
    mock.capabilities_result = {4096, false};
    mock.capabilities_available = false;

    hal::OtaCapabilities caps{123, true};
    TEST_ASSERT_FALSE(mock.capabilities(caps));
    TEST_ASSERT_EQUAL_UINT32(0, caps.max_image_size);
    TEST_ASSERT_FALSE(caps.supports_rollback);
    TEST_ASSERT_EQUAL_INT(1, mock.capabilities_call_count);

    mock.capabilities_available = true;
    TEST_ASSERT_TRUE(mock.capabilities(caps));
    TEST_ASSERT_EQUAL_UINT32(4096, caps.max_image_size);
    TEST_ASSERT_FALSE(caps.supports_rollback);
    TEST_ASSERT_EQUAL_INT(2, mock.capabilities_call_count);
}

/**
 * @brief Configurable return values are returned by each method.
 */
void test_configurable_return_values()
{
    MockOtaHal mock;
    mock.begin_result = false;
    mock.write_chunk_result = false;
    mock.finish_result = false;
    mock.abort_result = false;
    mock.confirm_boot_result = true;

    const uint8_t data[] = {0xE9, 0x01};
    TEST_ASSERT_FALSE(mock.begin(16));
    TEST_ASSERT_FALSE(mock.write_chunk(data, sizeof(data)));
    TEST_ASSERT_FALSE(mock.finish());
    TEST_ASSERT_FALSE(mock.abort());
    TEST_ASSERT_TRUE(mock.confirm_boot());
}

/**
 * @brief Every method call is recorded, including the declared size.
 */
void test_call_recording()
{
    MockOtaHal mock;
    mock.confirm_boot_result = true;
    hal::OtaCapabilities caps{};
    TEST_ASSERT_TRUE(mock.capabilities(caps));
    TEST_ASSERT_TRUE(mock.begin(128));
    TEST_ASSERT_TRUE(mock.finish());
    TEST_ASSERT_TRUE(mock.abort());
    TEST_ASSERT_TRUE(mock.confirm_boot());

    TEST_ASSERT_EQUAL_INT(1, mock.capabilities_call_count);
    TEST_ASSERT_EQUAL_INT(1, mock.begin_call_count);
    TEST_ASSERT_EQUAL_INT(1, mock.finish_call_count);
    TEST_ASSERT_EQUAL_INT(1, mock.abort_call_count);
    TEST_ASSERT_EQUAL_INT(1, mock.confirm_boot_call_count);
    TEST_ASSERT_EQUAL_UINT32(128, mock.last_image_size);
}

/**
 * @brief Chunks are recorded individually and as a flattened image.
 */
void test_chunk_recording_and_reset()
{
    MockOtaHal mock;
    const uint8_t first[] = {0xE9, 0x00, 0x00};
    const uint8_t second[] = {0x01, 0x02};

    TEST_ASSERT_TRUE(mock.begin(sizeof(first) + sizeof(second)));
    TEST_ASSERT_TRUE(mock.write_chunk(first, sizeof(first)));
    TEST_ASSERT_TRUE(mock.write_chunk(second, sizeof(second)));

    TEST_ASSERT_EQUAL_INT(2, mock.write_chunk_call_count);
    TEST_ASSERT_EQUAL_UINT32(sizeof(second), mock.last_chunk_len);
    TEST_ASSERT_EQUAL_UINT32(2, mock.written_chunks.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(first, mock.written_chunks[0].data(), sizeof(first));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(second, mock.written_chunks[1].data(), sizeof(second));

    const uint8_t expected[] = {0xE9, 0x00, 0x00, 0x01, 0x02};
    TEST_ASSERT_EQUAL_UINT32(sizeof(expected), mock.written_image.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, mock.written_image.data(), sizeof(expected));

    mock.reset();
    TEST_ASSERT_EQUAL_INT(0, mock.begin_call_count);
    TEST_ASSERT_EQUAL_INT(0, mock.write_chunk_call_count);
    TEST_ASSERT_EQUAL_UINT32(0, mock.written_chunks.size());
    TEST_ASSERT_EQUAL_UINT32(0, mock.written_image.size());
    TEST_ASSERT_EQUAL_UINT32(0, mock.last_image_size);
    // Configurable results survive reset().
    mock.begin_result = false;
    mock.reset();
    TEST_ASSERT_FALSE(mock.begin_result);
}

int main()
{
    UNITY_BEGIN();

    RUN_TEST(test_default_state);
    RUN_TEST(test_configurable_capabilities);
    RUN_TEST(test_configurable_return_values);
    RUN_TEST(test_call_recording);
    RUN_TEST(test_chunk_recording_and_reset);

    return UNITY_END();
}
