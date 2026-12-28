#ifndef HAL_WEB_SERVER_HAL_IMPL_H
#define HAL_WEB_SERVER_HAL_IMPL_H

#include "hal/web_server_hal.h"
#include "hal/request_arg_store.h"

#include <functional>
#include <string>
#include <vector>

/**
 * @file web_server_hal_impl.h
 * @brief ESP32 concrete implementation of WebServerHal using AsyncWebServer.
 *
 * Wraps the ESPAsyncWebServer library behind the abstract WebServerHal
 * interface. Route handlers use std::function with captures.
 */

/** Forward declaration for AsyncWebServer and AsyncWebServerRequest */
class AsyncWebServer;
class AsyncWebServerRequest;

namespace hal
{

/**
 * @class AsyncRequestRef
 * @brief IRequestRef implementation wrapping AsyncWebServerRequest.
 *
 * Created on the heap for each request and stored on
 * AsyncWebServerRequest::_tempObject so body chunks, disconnect and
 * final request delivery share per-request state. All string accessors
 * copy to internal storage since AsyncWebServerRequest may return
 * String temporaries. Query parameters are stored per name
 * (RequestArgStore), so a handler can hold one parameter's value while
 * reading another.
 */
class AsyncRequestRef : public IRequestRef
{
    public:
        explicit AsyncRequestRef(AsyncWebServerRequest* request);

        const char* uri() const override;

        /**
         * @brief Returns the HTTP method of the request.
         *
         * Only GET and POST are mapped. Any other method (PUT, DELETE,
         * HEAD, etc.) is reported as GET. This is acceptable because only
         * GET and POST routes are registered, but callers should not rely
         * on method() to distinguish non-GET/POST methods.
         */
        HttpMethod method() const override;
        const char* arg(const char* name) const override;
        const char* form_value(const char* name) const override;
        bool form_value_truncated(const char* name) const override;
        const char* header(const char* name) const override;
        const char* auth_header() const override;
        size_t content_length() const override;
        void on_body(BodyHandler handler) override;
        void on_disconnect(std::function<void()> handler) override;

        /**
         * @brief Dispatches one raw body chunk to the registered handler.
         *
         * When the handler returns false, sends a single 400 error
         * response if none has been sent yet and rejects subsequent
         * chunks without aborting the connection.
         *
         * @return true if the chunk was accepted or no handler applies.
         */
        bool handle_body(const uint8_t* data, size_t len, size_t index,
                         size_t total);

        /** @brief Returns whether a body handler rejected this request. */
        bool body_rejected() const;

        /** @brief Returns whether a response has been sent for this request. */
        bool response_sent() const;

        /** @brief Returns whether the route handler ran in the body phase. */
        bool body_phase_handler_called() const;

        /** @brief Marks the route handler as invoked in the body phase. */
        void mark_body_phase_handler_called();

        /** @brief Returns and clears the registered disconnect callback. */
        std::function<void()> take_disconnect_handler();

        void send(int code, const char* content_type,
                  const char* content) override;
        void send(int code, const char* content_type,
                  const uint8_t* data, size_t len) override;

        void send_unauthorized() override;

        bool send_stream_response(
            std::shared_ptr<StreamFrameChannel> channel,
            const char* boundary,
            StreamEndCallback on_end) override;

        bool send_data_response(const char* content_type,
                                size_t total_len,
                                DataFiller filler,
                                const char* filename) override;

    private:
        AsyncWebServerRequest* m_request;

        static constexpr size_t URI_BUF_SIZE = 128;
        static constexpr size_t HEADER_BUF_SIZE = 128;

        /** Buffer for the serialized Content-Disposition header value. */
        static constexpr size_t DISPOSITION_BUF_SIZE = 160;

        /** Room for a full serialized configuration (form payload cap). */
        static constexpr size_t FORM_BUF_SIZE = 1280;

        mutable char m_uri_buf[URI_BUF_SIZE]{};
        /** Per-name query-parameter values; keeps every arg() pointer
         *  valid while further parameters are read. */
        mutable RequestArgStore m_arg_store;
        mutable char m_header_buf[HEADER_BUF_SIZE]{};
        mutable char m_auth_buf[HEADER_BUF_SIZE]{};
        mutable char m_form_buf[FORM_BUF_SIZE]{};

        BodyHandler m_body_handler;
        std::function<void()> m_disconnect_handler;
        bool m_body_rejected{false};
        bool m_response_sent{false};
        bool m_body_phase_handler_called{false};
};

/**
 * @class WebServerHalImpl
 * @brief Concrete WebServerHal wrapping ESPAsyncWebServer.
 *
 * Each route registers directly with the AsyncWebServer using
 * its native std::function-based API. Registrations made before
 * init() are buffered and attached to the route table before the
 * server begins listening, so requests are never served with a
 * partial route table.
 */
class WebServerHalImpl : public WebServerHal
{
    public:
        WebServerHalImpl();
        ~WebServerHalImpl();

        bool init(uint16_t port) override;
        void on(const char* uri, HttpMethod method,
                std::function<void(IRequestRef&)> handler) override;
        void stop() override;

    private:
        /** Route registration buffered while the server is absent. */
        struct PendingRoute
        {
            std::string uri;
            HttpMethod method;
            std::function<void(IRequestRef&)> handler;
        };

        AsyncWebServer* m_server{nullptr};
        std::vector<PendingRoute> m_pending_routes;

        /**
         * @brief Attaches a route handler to the given server.
         *
         * @param server  Server to register the route with.
         * @param uri     URI pattern.
         * @param method  HTTP method.
         * @param handler Handler to invoke on a matching request.
         */
        static void register_route(AsyncWebServer& server, const char* uri,
                                   HttpMethod method,
                                   std::function<void(IRequestRef&)> handler);
};

} // namespace hal

#endif // HAL_WEB_SERVER_HAL_IMPL_H
