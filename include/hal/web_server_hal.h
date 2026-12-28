#ifndef HAL_WEB_SERVER_HAL_H
#define HAL_WEB_SERVER_HAL_H

#include <cstdint>
#include <cstddef>
#include <functional>
#include <memory>

#include "stream_frame_channel.h"

/**
 * @file web_server_hal.h
 * @brief Abstract interface for HTTP server hardware operations.
 *
 * Provides a mockable abstraction over a third-party web server library.
 * Concrete ESP32 implementation and native test mock derive from
 * this interface.
 *
 * Route handlers receive an IRequestRef object through which they
 * inspect the request and send the response. No singleton request
 * accessors are needed — each handler invocation gets its own
 * IRequestRef tied to the specific client connection.
 */

namespace hal
{
/** HTTP Basic auth realm used in authentication challenges. */
/** WWW-Authenticate challenge value for HTTP Basic authentication. */
constexpr char AUTH_CHALLENGE[] = "Basic realm=\"micro-security-cam\"";
/**
 * @brief Callback invoked to fill a data response buffer.
 *
 * Called by the transport whenever it can accept up to @p max_len bytes
 * at @p offset within the response body. Implementations should perform
 * short, self-contained I/O transactions per call (e.g. one bounded SD
 * read) and return the number of bytes written to @p buf (0 on error or
 * when the response is complete).
 *
 * Runs in the transport's task context.
 *
 * @param buf     Buffer to fill.
 * @param max_len Maximum bytes the transport can accept.
 * @param offset  Byte offset of this chunk within the response body.
 * @return Number of bytes written to @p buf (0 completes the response).
 */
using DataFiller = std::function<size_t(uint8_t* buf, size_t max_len, size_t offset)>;

/** HTTP method identifiers */
enum class HttpMethod : uint8_t
{
    GET = 0,
    POST = 1,
};

/**
 * @brief Callback invoked when a streaming response has ended.
 *
 * Fired exactly once when the transport destroys the response object —
 * on client disconnect or after the response completes — so the owner
 * can reclaim the viewer slot. Runs in the transport's task context.
 */
using StreamEndCallback = std::function<void()>;

/**
 * @brief Callback invoked for each raw (non-form) request body chunk.
 *
 * Called by the transport as bytes arrive in order; @p index is the
 * byte offset of this chunk within the body and @p total is the
 * declared body length (0 when unknown). auth_header() and
 * content_length() remain available during delivery so a handler
 * can reject unauthorized or oversized uploads on the first chunk.
 *
 * Returning false rejects the body: the transport sends one error
 * response, ignores remaining chunks, and suppresses the final route
 * handler without aborting the TCP connection.
 *
 * Runs in the transport's task context.
 *
 * @param data  Chunk bytes (owned by the transport for this call).
 * @param len   Number of bytes in this chunk.
 * @param index Byte offset of this chunk within the body.
 * @param total Declared total body length (0 when Content-Length absent).
 * @return true to accept the chunk, false to reject the body.
 */
using BodyHandler = std::function<bool(const uint8_t* data, size_t len,
                                       size_t index, size_t total)>;

/**
 * @class IRequestRef
 * @brief Per-request abstraction
 *
 * Created by the WebServerHal implementation in the route callback
 * and passed directly to the handler. Response methods send data
 * through the underlying client connection.
 */
class IRequestRef
{
    public:
        virtual ~IRequestRef() = default;

        /** @brief Returns the URI of the current request. */
        virtual const char* uri() const = 0;

        /** @brief Returns the HTTP method of the current request. */
        virtual HttpMethod method() const = 0;

        /**
         * @brief Returns the value of a query parameter.
         * @param name Parameter name.
         * @return Parameter value, or empty string if not found.
         */
        virtual const char* arg(const char* name) const = 0;

        /**
         * @brief Returns the value of a parsed POST form parameter.
         *
         * POST parameters (application/x-www-form-urlencoded) are parsed
         * by the transport into named values. Distinct from arg() so that
         * implementations may allocate a larger buffer for form values
         * such as a full serialized configuration.
         *
         * @param name Parameter name.
         * @return Parameter value, or empty string if not found.
         */
        virtual const char* form_value(const char* name) const = 0;

        /**
         * @brief Returns whether a POST form value was truncated.
         *
         * Reports whether the value for @p name exceeded the form-value
         * buffer capacity, so callers can reject oversized values
         * instead of silently applying truncated content. Must be
         * consulted after form_value(); implementations may report the
         * truncation state of the most recent form_value() call.
         *
         * @param name Parameter name.
         * @return true when the value did not fit and was truncated.
         */
        virtual bool form_value_truncated(const char* name) const = 0;

        /**
         * @brief Returns the value of a request header.
         * @param name Header name.
         * @return Header value, or empty string if not found.
         */
        virtual const char* header(const char* name) const = 0;

        /**
         * @brief Returns the HTTP Basic Auth header value.
         *
         * The returned string includes the "Basic " prefix.
         * Returns empty string if no Authorization header present.
         */
        virtual const char* auth_header() const = 0;

        /**
         * @brief Returns the declared request body length in bytes.
         * @return Value of the Content-Length header, or 0 when absent.
         */
        virtual size_t content_length() const = 0;

        /**
         * @brief Registers a callback for raw (non-form) body chunks.
         *
         * Only one callback per request; a later registration replaces
         * an earlier one. Not invoked for application/x-www-form-urlencoded
         * POST bodies, which the transport parses into form values.
         *
         * @param handler Callback receiving each body chunk.
         */
        virtual void on_body(BodyHandler handler) = 0;

        /**
         * @brief Registers a callback fired when the client disconnects
         *        before the request completes.
         *
         * Runs in the transport's task context, before the per-request
         * transport state is released.
         *
         * @param handler Callback invoked on premature disconnect.
         */
        virtual void on_disconnect(std::function<void()> handler) = 0;

        /**
         * @brief Sends a complete HTTP response.
         * @param code         HTTP status code (200, 401, etc.).
         * @param content_type MIME type string.
         * @param content      Response body.
         */
        virtual void send(int code, const char* content_type,
                          const char* content) = 0;

        /**
         * @brief Sends a complete HTTP response with binary body.
         * @param code         HTTP status code.
         * @param content_type MIME type string.
         * @param data         Response body bytes.
         * @param len          Length of data in bytes.
         */
        virtual void send(int code, const char* content_type,
                          const uint8_t* data, size_t len) = 0;

        /**
         * @brief Sends a 401 response with an HTTP Basic
         *        authentication challenge.
         *
         * Emits a "WWW-Authenticate: Basic realm=<realm>" header with
         * the standard authentication-required JSON body. Browsers
         * require the challenge header to trigger a credential prompt.
         */
        virtual void send_unauthorized() = 0;

        /**
         * @brief Attaches a live multipart streaming response to this
         *        request.
         *
         * The response sends the HTTP multipart headers itself, then
         * pulls pre-formatted multipart parts from @p channel as the
         * client acknowledges data (framework flow control), so frame
         * bytes are never truncated by a send-buffer limit. The stream
         * continues until the channel is closed and drained or the
         * client disconnects.
         *
         * Ownership of @p channel is shared: the response holds a
         * reference until it is destroyed. When the transport destroys
         * the response (disconnect or completion), @p on_end fires so
         * the owner can reclaim the viewer slot; the request/response
         * lifecycle itself stays entirely inside the transport, which
         * keeps per-viewer transport objects leak-free.
         *
         * @param channel  Per-viewer frame channel.
         * @param boundary Multipart boundary token (without dashes).
         * @param on_end   Callback fired when the response ends.
         * @return true if the response was attached.
         */
        virtual bool send_stream_response(
            std::shared_ptr<StreamFrameChannel> channel,
            const char* boundary,
            StreamEndCallback on_end) = 0;

        /**
         * @brief Attaches a pull-driven data response with known length.
         *
         * The transport sends the HTTP headers with the given content
         * type and total length, then pulls body chunks from @p filler
         * under framework flow control as the client acknowledges data.
         * The response completes when @p filler has produced
         * @p total_len bytes or returned 0.
         *
         * The filler runs in the transport's task context, so each
         * invocation must be a short self-contained operation (e.g. one
         * bounded, CS-arbitrated SD read).
         *
         * @param content_type MIME type string.
         * @param total_len    Total response body length in bytes.
         * @param filler       Body chunk producer.
         * @param filename     Optional download filename; when supplied,
         *                     the response carries a
         *                     "Content-Disposition: attachment;
         *                     filename=\"<filename>\"" header so the
         *                     client saves the transfer under the file's
         *                     real name.
         * @return true if the response was attached.
         */
        virtual bool send_data_response(const char* content_type,
                                        size_t total_len,
                                        DataFiller filler,
                                        const char* filename = nullptr) = 0;
};

/**
 * @class WebServerHal
 * @brief Abstract interface for async HTTP server operations.
 *
 * Provides route registration and lifecycle management. Routes
 * are registered with std::function-based handlers that receive
 * an IRequestRef for per-request inspection and response.
 */
class WebServerHal
{
    public:
        virtual ~WebServerHal() = default;

        /**
         * @brief Starts the HTTP server on the given port.
         * @param port TCP port number.
         * @return true on success.
         */
        virtual bool init(uint16_t port) = 0;

        /**
         * @brief Registers a route handler.
         *
         * The handler receives an IRequestRef tied to the client
         * connection. Lambdas with captures are supported natively
         * — no static trampolines needed.
         *
         * @param uri     URI pattern (e.g. "/status").
         * @param method  HTTP method.
         * @param handler Callback invoked when the route matches.
         */
        virtual void on(const char* uri, HttpMethod method,
                        std::function<void(IRequestRef&)> handler) = 0;

        /**
         * @brief Stops the HTTP server and releases resources.
         */
        virtual void stop() = 0;
};

} // namespace hal

#endif // HAL_WEB_SERVER_HAL_H
