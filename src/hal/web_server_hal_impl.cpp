#include "hal/web_server_hal_impl.h"
#include "async_stream_response.h"
#include <cstdio>
#include <cstring>

#include <ESPAsyncWebServer.h>
#include <cstdlib>
#include <functional>
#include <new>

namespace hal
{

namespace
{
/**
 * @brief Retrieves the per-request AsyncRequestRef stored on _tempObject.
 */
AsyncRequestRef* get_request_ref(AsyncWebServerRequest* request)
{
    return static_cast<AsyncRequestRef*>(request->_tempObject);
}

/**
 * @brief Destroys and frees the per-request AsyncRequestRef.
 *
 * AsyncWebServerRequest frees _tempObject with free() in its destructor,
 * so explicit destruction plus free() here avoids leaking captured
 * std::function state while clearing _tempObject prevents a double free.
 *
 * @return The disconnect handler registered on the ref, if any.
 */
std::function<void()> release_request_ref(AsyncWebServerRequest* request)
{
    AsyncRequestRef* ref = get_request_ref(request);
    if (ref == nullptr)
    {
        return nullptr;
    }
    request->_tempObject = nullptr;
    std::function<void()> disconnect_handler = ref->take_disconnect_handler();
    ref->~AsyncRequestRef();
    std::free(ref);
    return disconnect_handler;
}

/**
 * @brief Allocates the per-request AsyncRequestRef once and registers
 *        the disconnect hook on the underlying request.
 */
AsyncRequestRef* ensure_request_ref(AsyncWebServerRequest* request)
{
    AsyncRequestRef* ref = get_request_ref(request);
    if (ref != nullptr)
    {
        return ref;
    }

    void* storage = std::malloc(sizeof(AsyncRequestRef));
    if (storage == nullptr)
    {
        return nullptr;
    }
    ref = new (storage) AsyncRequestRef(request);
    request->_tempObject = ref;

    request->onDisconnect([request]()
    {
        std::function<void()> disconnect_handler =
            release_request_ref(request);
        if (disconnect_handler)
        {
            disconnect_handler();
        }
    });
    return ref;
}
} // namespace

// ============================================================
// AsyncRequestRef
// ============================================================

AsyncRequestRef::AsyncRequestRef(AsyncWebServerRequest* request)
    : m_request(request)
{
}

const char* AsyncRequestRef::uri() const
{
    if (m_request != nullptr)
    {
        strncpy(m_uri_buf, m_request->url().c_str(), URI_BUF_SIZE - 1);
        m_uri_buf[URI_BUF_SIZE - 1] = '\0';
        return m_uri_buf;
    }
    return "";
}

HttpMethod AsyncRequestRef::method() const
{
    // GET/POST-only mapping limitation is documented in the header
    if (m_request != nullptr)
    {
        auto m = m_request->method();
        if (m == HTTP_POST)
        {
            return HttpMethod::POST;
        }
    }
    return HttpMethod::GET;
}

const char* AsyncRequestRef::arg(const char* name) const
{
    if (m_request != nullptr && name != nullptr)
    {
        String val = m_request->arg(name);
        // Values are stored per parameter name: a handler that reads a
        // second parameter keeps valid pointers to the first one.
        return m_arg_store.put(name, val.c_str());
    }
    return "";
}

const char* AsyncRequestRef::header(const char* name) const
{
    if (m_request != nullptr && name != nullptr)
    {
        String val = m_request->header(name);
        strncpy(m_header_buf, val.c_str(), HEADER_BUF_SIZE - 1);
        m_header_buf[HEADER_BUF_SIZE - 1] = '\0';
        return m_header_buf;
    }
    return "";
}

const char* AsyncRequestRef::auth_header() const
{
    if (m_request != nullptr)
    {
        String val = m_request->header("Authorization");
        strncpy(m_auth_buf, val.c_str(), HEADER_BUF_SIZE - 1);
        m_auth_buf[HEADER_BUF_SIZE - 1] = '\0';
        return m_auth_buf;
    }
    return "";
}

size_t AsyncRequestRef::content_length() const
{
    if (m_request != nullptr)
    {
        return m_request->contentLength();
    }
    return 0;
}

void AsyncRequestRef::on_body(BodyHandler handler)
{
    m_body_handler = std::move(handler);
}

void AsyncRequestRef::on_disconnect(std::function<void()> handler)
{
    m_disconnect_handler = std::move(handler);
}

bool AsyncRequestRef::handle_body(const uint8_t* data, size_t len,
                                  size_t index, size_t total)
{
    if (m_response_sent || m_body_rejected || !m_body_handler)
    {
        return !m_body_rejected;
    }
    if (!m_body_handler(data, len, index, total))
    {
        m_body_rejected = true;
        if (!m_response_sent)
        {
            send(400, "application/json", "{\"error\":\"body rejected\"}");
        }
        return false;
    }
    return true;
}

bool AsyncRequestRef::body_rejected() const
{
    return m_body_rejected;
}

bool AsyncRequestRef::response_sent() const
{
    return m_response_sent;
}

bool AsyncRequestRef::body_phase_handler_called() const
{
    return m_body_phase_handler_called;
}

void AsyncRequestRef::mark_body_phase_handler_called()
{
    m_body_phase_handler_called = true;
}

std::function<void()> AsyncRequestRef::take_disconnect_handler()
{
    return std::move(m_disconnect_handler);
}

const char* AsyncRequestRef::form_value(const char* name) const
{
    if (m_request != nullptr && name != nullptr)
    {
        String val = m_request->arg(name);
        strncpy(m_form_buf, val.c_str(), FORM_BUF_SIZE - 1);
        m_form_buf[FORM_BUF_SIZE - 1] = '\0';
        return m_form_buf;
    }
    return "";
}

bool AsyncRequestRef::form_value_truncated(const char* name) const
{
    if (m_request != nullptr && name != nullptr)
    {
        return m_request->arg(name).length() > FORM_BUF_SIZE - 1;
    }
    return false;
}

void AsyncRequestRef::send(int code, const char* content_type,
                           const char* content)
{
    if (m_request != nullptr)
    {
        m_response_sent = true;
        m_request->send(code, content_type, content);
    }
}

void AsyncRequestRef::send(int code, const char* content_type,
                           const uint8_t* data, size_t len)
{
    if (m_request != nullptr)
    {
        m_response_sent = true;
        m_request->send(code, content_type, data, len);
    }
}

void AsyncRequestRef::send_unauthorized()
{
    if (m_request != nullptr)
    {
        m_response_sent = true;
        // Browsers require a WWW-Authenticate challenge header to
        // trigger a credential prompt on a 401; beginResponse +
        // addHeader attaches it alongside the JSON error body that
        // scripted clients already expect.
        AsyncWebServerResponse* response =
            m_request->beginResponse(401, "application/json",
                                     "{\"error\":\"authentication required\"}");
        response->addHeader("WWW-Authenticate", AUTH_CHALLENGE);
        m_request->send(response);
    }
}

bool AsyncRequestRef::send_stream_response(
    std::shared_ptr<StreamFrameChannel> channel,
    const char* boundary,
    StreamEndCallback on_end)
{
    if (m_request == nullptr || !channel || boundary == nullptr)
    {
        return false;
    }

    // The response is owned by the request from here on: the transport
    // sends it, pulls parts from the channel under framework flow
    // control, and destroys it on disconnect or completion (firing
    // on_end so the viewer slot can be reclaimed).
    AsyncJpegStreamResponse* response =
        new AsyncJpegStreamResponse(std::move(channel), boundary,
                                    std::move(on_end));
    m_request->send(response);
    m_response_sent = true;
    return true;
}

bool AsyncRequestRef::send_data_response(const char* content_type,
                                         size_t total_len,
                                         DataFiller filler,
                                         const char* filename)
{
    if (m_request == nullptr || content_type == nullptr || !filler)
    {
        return false;
    }

    // The library's AwsResponseFiller matches DataFiller's signature:
    // (buf, maxLen, index) where index is the byte offset of the chunk
    // within the response body.
    AsyncWebServerResponse* response =
        m_request->beginResponse(content_type, total_len,
                                 [filler](uint8_t* buf, size_t max_len,
                                          size_t index) -> size_t
                                 {
                                     return filler(buf, max_len, index);
                                 });
    if (filename != nullptr)
    {
        // A download filename seeds the client's save dialog with the
        // file's real name; beginResponse + addHeader attaches it
        // alongside the data response headers (same pattern as the
        // WWW-Authenticate challenge).
        char disposition[DISPOSITION_BUF_SIZE];
        snprintf(disposition, sizeof(disposition),
                 "attachment; filename=\"%s\"", filename);
        response->addHeader("Content-Disposition", disposition);
    }
    m_request->send(response);
    m_response_sent = true;
    return true;
}

// ============================================================
// WebServerHalImpl
// ============================================================

WebServerHalImpl::WebServerHalImpl()
    : m_server(nullptr)
{
}

WebServerHalImpl::~WebServerHalImpl()
{
    stop();
    delete m_server;
    m_server = nullptr;
}

bool WebServerHalImpl::init(uint16_t port)
{
    stop();
    delete m_server;

    m_server = new AsyncWebServer(port);

    // Complete the route table before the server starts listening:
    // handlers registered while the server was absent are attached
    // here, so begin() never serves a request with a partial route
    // table.
    for (PendingRoute& route : m_pending_routes)
    {
        register_route(*m_server, route.uri.c_str(), route.method,
                       std::move(route.handler));
    }
    m_pending_routes.clear();

    m_server->begin();

    return true;
}

void WebServerHalImpl::on(const char* uri, HttpMethod method,
                          std::function<void(IRequestRef&)> handler)
{
    if (m_server == nullptr)
    {
        // Buffer the registration; init() replays it before begin().
        PendingRoute route;
        route.uri = (uri != nullptr) ? uri : "";
        route.method = method;
        route.handler = std::move(handler);
        m_pending_routes.push_back(std::move(route));
        return;
    }

    register_route(*m_server, uri, method, std::move(handler));
}

void WebServerHalImpl::register_route(AsyncWebServer& server,
                                      const char* uri, HttpMethod method,
                                      std::function<void(IRequestRef&)> handler)
{
    WebRequestMethodComposite arduino_method = (method == HttpMethod::POST)
        ? HTTP_POST
        : HTTP_GET;

    server.on(uri, arduino_method,
              [handler](AsyncWebServerRequest* request)
              {
                  AsyncRequestRef* ref = ensure_request_ref(request);
                  if (ref == nullptr)
                  {
                      request->send(500, "application/json",
                                    "{\"error\":\"out of memory\"}");
                      return;
                  }
                  // Final delivery is suppressed once the body has been
                  // rejected or the request was already answered, so a
                  // rejection emits exactly one error response.
                  if (!ref->body_rejected() && !ref->response_sent())
                  {
                      handler(*ref);
                  }
                  release_request_ref(request);
              },
              nullptr,
              [handler](AsyncWebServerRequest* request, uint8_t* data,
                        size_t len, size_t index, size_t total)
              {
                  AsyncRequestRef* ref = ensure_request_ref(request);
                  if (ref == nullptr)
                  {
                      return;
                  }
                  if (index == 0 && !ref->body_phase_handler_called())
                  {
                      ref->mark_body_phase_handler_called();
                      // Header-complete setup phase: the route registers its
                      // body and disconnect handlers and can reject
                      // unauthorized or oversized uploads before consuming
                      // body chunks.
                      handler(*ref);
                  }
                  ref->handle_body(data, len, index, total);
              });
}

void WebServerHalImpl::stop()
{
    if (m_server != nullptr)
    {
        m_server->end();
    }
}

} // namespace hal
