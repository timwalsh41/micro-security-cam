#ifndef MOCK_SNTP_HAL_H
#define MOCK_SNTP_HAL_H

#include "hal/sntp_hal.h"
#include <cstring>

/**
 * @brief Scriptable SntpHal mock for native tests.
 *
 * Tests queue sync events with push_sync_event() and observe the
 * start/stop interactions through the recorded members.
 */
class MockSntpHal : public hal::SntpHal
{
    public:
        static constexpr size_t MAX_EVENTS = 4;

        bool start_result{true};
        bool started{false};
        int start_call_count{0};
        int stop_call_count{0};
        char last_server[64]{};

        uint32_t pending_epochs[MAX_EVENTS]{};
        size_t pending_count{0};

        bool start(const char* server) override
        {
            start_call_count++;
            if (server != nullptr)
            {
                strncpy(last_server, server, sizeof(last_server) - 1);
                last_server[sizeof(last_server) - 1] = '\0';
            }
            else
            {
                last_server[0] = '\0';
            }
            if (start_result)
            {
                started = true;
            }
            return start_result;
        }

        void stop() override
        {
            stop_call_count++;
            started = false;
        }

        bool take_sync_event(uint32_t& epoch_out) override
        {
            if (pending_count == 0)
            {
                return false;
            }
            epoch_out = pending_epochs[0];
            pending_count--;
            for (size_t i = 0; i < pending_count; i++)
            {
                pending_epochs[i] = pending_epochs[i + 1];
            }
            return true;
        }

        /**
         * @brief Queues a completed sync event for take_sync_event().
         */
        void push_sync_event(uint32_t epoch)
        {
            if (pending_count < MAX_EVENTS)
            {
                pending_epochs[pending_count++] = epoch;
            }
        }
};

#endif // MOCK_SNTP_HAL_H
