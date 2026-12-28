#ifndef OTA_SERVICE_H
#define OTA_SERVICE_H

#include "hal/ota_hal.h"
#include "hal/restart_hal.h"
#include "hal/time_hal.h"
#include "hal/web_server_hal.h"
#include "logging_service.h"
#include "time_service.h"

#include <cstddef>
#include <cstdint>
#include <functional>

/**
 * @file ota_service.h
 * @brief Firmware upload state machine and POST /firmware route handler.
 *
 * Owns the OTA lifecycle from declared-size validation and body streaming
 * through deferred restart and boot confirmation. Platform-specific image
 * application is delegated to OtaHal; the route itself only handles auth,
 * size/byte-count checks, quiesce ordering and HTTP responses.
 */
class OtaService
{
    public:
        /** Lifecycle states reported by ota_status(). */
        enum class State
        {
            IDLE,
            UPLOADING,
            APPLYING,
            ERROR
        };

        /** Maximum idle time between body chunks before aborting. */
        static constexpr hal::millis_t IDLE_TIMEOUT_MS = 30000;

        /** Callback invoked once before starting a flash update. */
        using QuiesceCallback = std::function<bool()>;

        /**
         * @brief Constructs the OTA service.
         *
         * @param ota     OTA HAL for applying and confirming images.
         * @param restart Restart HAL for the deferred reboot.
         * @param time    Time service for idle-timeout tracking.
         * @param log     Logging service for diagnostics.
         */
        OtaService(hal::OtaHal& ota, hal::RestartHal& restart,
                   ITimeService& time, LoggingService& log);

        /**
         * @brief Registers POST /firmware and snapshots the web password.
         *
         * @param web      Web server to register the route with.
         * @param password Configured web password; when null or empty,
         *                 firmware uploads are refused with 401.
         */
        void register_firmware_route(hal::WebServerHal& web,
                                     const char* password);

        /**
         * @brief Injects the callback that quiesces capture before begin().
         *
         * Defaults to a no-op returning true.
         *
         * @param callback Callback returning false to abort the upload.
         */
        void set_quiesce_callback(QuiesceCallback callback);

        /** @brief Returns true while an upload or pending restart is active. */
        bool is_busy() const;

        /** @brief Returns "idle", "uploading", "applying" or "error". */
        const char* ota_status() const;

        /**
         * @brief Checks the idle timeout for an active upload.
         *
         * Called periodically from the main loop.
         */
        void tick();

        /**
         * @brief Delegates pending-rollback confirmation to OtaHal.
         * @return true if a pending rollback was cancelled.
         */
        bool confirm_boot();

        /**
         * @brief Route handler invoked once at setup (first body chunk) and
         *        once at final delivery.
         * @param request Current HTTP request.
         */
        void handle_firmware_request(hal::IRequestRef& request);

        /**
         * @brief Body chunk callback; writes bytes to OtaHal in order.
         *
         * @param data  Chunk bytes.
         * @param len   Chunk length.
         * @param index Byte offset of the chunk.
         * @param total Declared body length.
         * @return true to accept the chunk, false to reject the body.
         */
        bool handle_body_chunk(const uint8_t* data, size_t len,
                               size_t index, size_t total);

        /** @brief Aborts an active upload when the client disconnects. */
        void on_disconnect();

    private:
        static constexpr const char* SUBSYSTEM = "OTA";
        static constexpr size_t PASSWORD_MAX_LENGTH = 64;

        hal::OtaHal& m_ota;
        hal::RestartHal& m_restart;
        ITimeService& m_time;
        LoggingService& m_log;

        QuiesceCallback m_quiesce{[]() { return true; }};
        char m_password[PASSWORD_MAX_LENGTH]{};

        State m_state{State::IDLE};
        bool m_active_request{false};
        bool m_update_open{false};
        /** Identity of the request that opened the active upload. */
        const hal::IRequestRef* m_request{nullptr};
        size_t m_declared_size{0};
        size_t m_received_bytes{0};
        hal::millis_t m_last_activity_ms{0};

        /** @brief Rejects setup with an HTTP error without aborting flash. */
        void reject_setup(hal::IRequestRef& request, int code,
                          const char* message);

        /** @brief Aborts any in-progress OTA update and enters error state. */
        void abort_upload();

        /** @brief Setup phase on the first route-handler invocation. */
        void setup_upload(hal::IRequestRef& request);

        /** @brief Final delivery phase once all body chunks arrived. */
        void finish_upload(hal::IRequestRef& request);
};

#endif // OTA_SERVICE_H
