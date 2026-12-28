#include "ota_service.h"
#include "version.h"
#include "web_auth_util.h"

#include <cstdio>
#include <cstring>

namespace
{

/** Delay before restarting after a successful image application. */
constexpr hal::millis_t RESTART_DELAY_MS = 500;

/** JSON body returned when no web password is configured. */
constexpr char NO_PASSWORD_ERROR[] = "{\"error\":\"authentication required\"}";

/** JSON body returned for a missing or zero Content-Length. */
constexpr char NO_LENGTH_ERROR[] = "{\"error\":\"missing content length\"}";

/** JSON body returned when the declared image exceeds the OTA slot. */
constexpr char TOO_LARGE_ERROR[] = "{\"error\":\"firmware too large\"}";

/** JSON body returned when no inactive OTA slot is available. */
constexpr char UNAVAILABLE_ERROR[] = "{\"error\":\"ota unavailable\"}";

/** JSON body returned when the delivered byte count is short or long. */
constexpr char LENGTH_MISMATCH_ERROR[] = "{\"error\":\"incomplete firmware\"}";

/** JSON body returned when platform image validation fails. */
constexpr char VALIDATION_ERROR[] = "{\"error\":\"firmware validation failed\"}";

/** JSON body returned when the deferred restart cannot be scheduled. */
constexpr char RESTART_ERROR[] = "{\"error\":\"restart scheduling failed\"}";

/** JSON body returned when capture cannot be quiesced. */
constexpr char QUIESCE_ERROR[] = "{\"error\":\"capture quiesce failed\"}";

/** JSON body returned when the OTA HAL cannot open an update. */
constexpr char BEGIN_ERROR[] = "{\"error\":\"ota begin failed\"}";

} // namespace

OtaService::OtaService(hal::OtaHal& ota, hal::RestartHal& restart,
                       ITimeService& time, LoggingService& log)
    : m_ota(ota)
    , m_restart(restart)
    , m_time(time)
    , m_log(log)
{
}

void OtaService::register_firmware_route(hal::WebServerHal& web,
                                         const char* password)
{
    if (password != nullptr)
    {
        strncpy(m_password, password, sizeof(m_password) - 1);
        m_password[sizeof(m_password) - 1] = '\0';
    }
    else
    {
        m_password[0] = '\0';
    }

    web.on("/firmware", hal::HttpMethod::POST,
           [this](hal::IRequestRef& request)
           {
               this->handle_firmware_request(request);
           });
}

void OtaService::set_quiesce_callback(QuiesceCallback callback)
{
    m_quiesce = std::move(callback);
}

bool OtaService::is_busy() const
{
    return m_state == State::UPLOADING || m_state == State::APPLYING;
}

const char* OtaService::ota_status() const
{
    switch (m_state)
    {
        case State::IDLE:
            return "idle";
        case State::UPLOADING:
            return "uploading";
        case State::APPLYING:
            return "applying";
        case State::ERROR:
            return "error";
    }
    return "error";
}

void OtaService::tick()
{
    if (m_state != State::UPLOADING || !m_active_request)
    {
        return;
    }

    if (ITimeService::elapsed_ms(m_last_activity_ms, m_time.now()) >=
        IDLE_TIMEOUT_MS)
    {
        m_log.warn(SUBSYSTEM, "OTA upload idle timeout after %lu ms",
                   static_cast<unsigned long>(IDLE_TIMEOUT_MS));
        abort_upload();
    }
}

bool OtaService::confirm_boot()
{
    return m_ota.confirm_boot();
}

void OtaService::handle_firmware_request(hal::IRequestRef& request)
{
    if (m_active_request && &request == m_request)
    {
        finish_upload(request);
    }
    else if (m_active_request)
    {
        request.send(409, "application/json", "{\"error\":\"ota in progress\"}");
    }
    else
    {
        setup_upload(request);
    }
}

void OtaService::reject_setup(hal::IRequestRef& request, int code,
                              const char* message)
{
    request.send(code, "application/json", message);
    m_state = State::ERROR;
    m_log.warn(SUBSYSTEM, "OTA upload rejected (%d)", code);
}

void OtaService::abort_upload()
{
    m_active_request = false;
    m_request = nullptr;
    m_received_bytes = 0;
    m_declared_size = 0;

    if (m_update_open)
    {
        m_ota.abort();
        m_update_open = false;
    }
    m_state = State::ERROR;
}

void OtaService::setup_upload(hal::IRequestRef& request)
{
    if (m_state == State::UPLOADING || m_state == State::APPLYING)
    {
        request.send(409, "application/json", "{\"error\":\"ota in progress\"}");
        return;
    }

    // Firmware updates change the boot image, so they require a
    // configured password and valid Basic credentials — never an
    // unauthenticated open-AP upload.
    if (m_password[0] == '\0')
    {
        reject_setup(request, 401, NO_PASSWORD_ERROR);
        return;
    }
    if (!check_basic_auth(request.auth_header(), m_password))
    {
        request.send_unauthorized();
        m_state = State::ERROR;
        m_log.warn(SUBSYSTEM, "OTA upload rejected: invalid Basic auth");
        return;
    }

    hal::OtaCapabilities caps;
    if (!m_ota.capabilities(caps) || caps.max_image_size == 0)
    {
        reject_setup(request, 503, UNAVAILABLE_ERROR);
        return;
    }

    const size_t declared = request.content_length();
    if (declared == 0)
    {
        reject_setup(request, 400, NO_LENGTH_ERROR);
        return;
    }
    if (declared > caps.max_image_size)
    {
        reject_setup(request, 413, TOO_LARGE_ERROR);
        return;
    }

    // Rejections above happen before quiesce or flash writes, so
    // capture and the previous boot slot remain untouched.
    request.on_disconnect([this]()
                          {
                              this->on_disconnect();
                          });
    request.on_body([this](const uint8_t* data, size_t len,
                           size_t index, size_t total)
                    {
                        return this->handle_body_chunk(data, len,
                                                       index, total);
                    });

    // Quiesce once, synchronously, before opening an OTA handle.
    if (!m_quiesce())
    {
        m_log.warn(SUBSYSTEM, "OTA upload aborted: capture quiesce failed");
        abort_upload();
        request.send(503, "application/json", QUIESCE_ERROR);
        return;
    }

    m_update_open = true;
    if (!m_ota.begin(declared))
    {
        m_log.error(SUBSYSTEM, "OTA begin failed for %zu bytes", declared);
        abort_upload();
        request.send(500, "application/json", BEGIN_ERROR);
        return;
    }

    m_declared_size = declared;
    m_received_bytes = 0;
    m_last_activity_ms = m_time.now();
    m_active_request = true;
    m_request = &request;
    m_state = State::UPLOADING;
    m_log.info(SUBSYSTEM, "OTA upload started (%zu bytes)", declared);
}

bool OtaService::handle_body_chunk(const uint8_t* data, size_t len,
                                   size_t index, size_t total)
{
    if (!m_active_request || m_state != State::UPLOADING)
    {
        return false;
    }
    if (index != m_received_bytes ||
        (total != 0 && total != m_declared_size) ||
        len > m_declared_size - m_received_bytes)
    {
        m_log.warn(SUBSYSTEM, "OTA body chunk outside declared image size");
        abort_upload();
        return false;
    }
    if (!m_ota.write_chunk(data, len))
    {
        m_log.error(SUBSYSTEM, "OTA chunk write failed at offset %zu", index);
        abort_upload();
        return false;
    }

    m_received_bytes += len;
    m_last_activity_ms = m_time.now();
    return true;
}

void OtaService::finish_upload(hal::IRequestRef& request)
{
    m_active_request = false;
    m_request = nullptr;

    if (m_state != State::UPLOADING)
    {
        return;
    }

    if (m_received_bytes != m_declared_size)
    {
        m_log.warn(SUBSYSTEM, "OTA image length mismatch: got %zu, expected %zu",
                   m_received_bytes, m_declared_size);
        abort_upload();
        request.send(400, "application/json", LENGTH_MISMATCH_ERROR);
        return;
    }

    if (!m_ota.finish())
    {
        m_log.error(SUBSYSTEM, "OTA finish failed");
        abort_upload();
        request.send(500, "application/json", VALIDATION_ERROR);
        return;
    }

    m_update_open = false;

    if (!m_restart.schedule_restart(RESTART_DELAY_MS))
    {
        m_log.error(SUBSYSTEM, "Failed to schedule deferred OTA restart");
        m_state = State::ERROR;
        request.send(500, "application/json", RESTART_ERROR);
        return;
    }

    m_state = State::APPLYING;

    char version_buf[32] = "unknown";
    version::get_version_string(version_buf, sizeof(version_buf));
    char response[128];
    snprintf(response, sizeof(response),
             "{\"result\":\"ok\",\"version\":\"%s\"}", version_buf);

    m_log.info(SUBSYSTEM, "OTA image applied (%zu bytes), restart scheduled",
               m_received_bytes);
    request.send(200, "application/json", response);
}

void OtaService::on_disconnect()
{
    if (!m_active_request || m_state != State::UPLOADING)
    {
        return;
    }

    m_log.warn(SUBSYSTEM, "OTA client disconnected, aborting upload");
    abort_upload();
}
