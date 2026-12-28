#ifndef MOCK_WEB_SERVER_HAL_H
#define MOCK_WEB_SERVER_HAL_H

#include "hal/web_server_hal.h"
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include <functional>

/**
 * @file mock_web_server_hal.h
 * @brief Configurable mock WebServerHal and IRequestRef for native unit tests.
 *
 * Captures route registrations (with handlers) and simulates request
 * dispatch via simulate_request(). Tests configure the mock request
 * state on MockWebServerHal::mock_request before calling simulate_request(),
 * then inspect mock_request.responses for the handler output.
 */

/**
 * @class MockRequestRef
 * @brief IRequestRef implementation for native tests.
 *
 * All request state (URI, method, args, headers, auth) is configurable
 * via public members and set_* helpers. Response data is captured in
 * the responses vector for test assertions.
 */
class MockRequestRef : public hal::IRequestRef
{
    public:
        // ============================================================
        // Configurable request state
        // ============================================================

        /** Simulated request URI. */
        char request_uri[128]{"/"};

        /** Simulated request method. */
        hal::HttpMethod request_method{hal::HttpMethod::GET};

        /** Simulated query parameters (name → value). */
        static constexpr size_t MAX_ARGS = 4;

        struct ArgEntry
        {
            char name[64]{};
            char value[128]{};
        };
        ArgEntry args[MAX_ARGS]{};
        size_t arg_count{0};

        /** Simulated header (name → value). */
        char header_name[64]{};
        char header_value[128]{};

        /** Simulated Basic Auth header value (with "Basic " prefix). */
        char auth_value[128]{};

        /** Whether a Content-Length header was sent (0 when absent). */
        bool content_length_present{false};

        /** Declared body length when content_length_present is true. */
        size_t content_length_value{0};

        /** Registered raw body callback. */
        hal::BodyHandler body_handler;

        /** Number of on_body() registrations for the current request. */
        int on_body_call_count{0};

        /** Registered premature-disconnect callback. */
        std::function<void()> disconnect_handler;

        /** Number of on_disconnect() registrations for the current request. */
        int on_disconnect_call_count{0};

        /** Number of times simulate_disconnect() invoked the callback. */
        int disconnect_callback_invocations{0};

        /** Record of a raw body chunk delivered to the body handler. */
        struct BodyChunkRecord
        {
            std::string data;
            size_t index{0};
            size_t total{0};
        };
        std::vector<BodyChunkRecord> body_chunks;

        /** Concatenated bytes delivered to the body handler. */
        std::string body_received;

        /** True when BodyHandler returned false for this request. */
        bool body_rejected{false};

        /** Number of BodyHandler false returns for this request. */
        int rejection_count{0};

        /** Chunks not delivered because the body was rejected. */
        size_t chunks_ignored_after_rejection{0};

        /** True when the final route handler ran for this request. */
        bool final_handler_invoked{false};

        /** Number of error responses (status >= 400) sent for this request. */
        int error_responses_sent{0};

        // ============================================================
        // Response tracking
        // ============================================================

        /** Record of a send() call made by the handler. */
        struct ResponseRecord
        {
            int code{0};
            std::string content_type;
            std::string body;
        };
        std::vector<ResponseRecord> responses;

        /** Record of an attached streaming response. */
        struct StreamResponseRecord
        {
            std::shared_ptr<StreamFrameChannel> channel;
            std::function<void()> on_end;
        };
        std::vector<StreamResponseRecord> stream_responses;

        /** Record of an attached data response. */
        struct DataResponseRecord
        {
            std::string content_type;
            size_t total_len{0};
            hal::DataFiller filler;
            /** Download filename supplied by the handler (empty if none). */
            std::string m_filename;
            /** Body collected from the filler at attach time. */
            std::string body;
            /** Set true when the filler produced short or long output. */
            bool fill_mismatch{false};
        };
        std::vector<DataResponseRecord> data_responses;

        /** Value returned by send_stream_response(). */
        bool send_stream_result{true};

        /** Value returned by send_data_response(). */
        bool send_data_result{true};

        /** Simulated POST form parameters (name → value). */
        ArgEntry form_params[2]{};
        size_t form_param_count{0};

        /** Simulated form-value truncation state reported by
         *  form_value_truncated(). */
        bool form_truncated{false};

        // ============================================================
        // Interface implementation
        // ============================================================

        const char* uri() const override
        {
            return request_uri;
        }

        hal::HttpMethod method() const override
        {
            return request_method;
        }

        const char* arg(const char* name) const override
        {
            if (name != nullptr)
            {
                for (size_t i = 0; i < arg_count; i++)
                {
                    if (strcmp(name, args[i].name) == 0)
                    {
                        return args[i].value;
                    }
                }
            }
            return "";
        }

        const char* header(const char* name) const override
        {
            if (name != nullptr && strcmp(name, header_name) == 0)
            {
                return header_value;
            }
            return "";
        }

        const char* auth_header() const override
        {
            return auth_value;
        }

        size_t content_length() const override
        {
            return content_length_present ? content_length_value : 0;
        }

        void on_body(hal::BodyHandler handler) override
        {
            body_handler = std::move(handler);
            on_body_call_count++;
        }

        void on_disconnect(std::function<void()> handler) override
        {
            disconnect_handler = std::move(handler);
            on_disconnect_call_count++;
        }

        void send(int code, const char* content_type,
                  const char* content) override
        {
            if (code >= 400)
            {
                error_responses_sent++;
            }
            ResponseRecord rec;
            rec.code = code;
            rec.content_type = content_type ? content_type : "";
            rec.body = content ? content : "";
            responses.push_back(rec);
        }

        void send(int code, const char* content_type,
                  const uint8_t* data, size_t len) override
        {
            if (code >= 400)
            {
                error_responses_sent++;
            }
            ResponseRecord rec;
            rec.code = code;
            rec.content_type = content_type ? content_type : "";
            rec.body = std::string(reinterpret_cast<const char*>(data), len);
            responses.push_back(rec);
        }

        void send_unauthorized() override
        {
            error_responses_sent++;
            ResponseRecord rec;
            rec.code = 401;
            rec.content_type = "application/json";
            rec.body = "{\"error\":\"authentication required\"}";
            responses.push_back(rec);
        }

        bool send_stream_response(
            std::shared_ptr<StreamFrameChannel> channel,
            const char* boundary,
            std::function<void()> on_end) override
        {
            if (!send_stream_result || !channel || boundary == nullptr)
            {
                return false;
            }
            StreamResponseRecord rec;
            rec.channel = channel;
            rec.on_end = std::move(on_end);
            stream_responses.push_back(std::move(rec));
            return true;
        }

        const char* form_value(const char* name) const override
        {
            if (name != nullptr)
            {
                for (size_t i = 0; i < form_param_count; i++)
                {
                    if (strcmp(name, form_params[i].name) == 0)
                    {
                        return form_params[i].value;
                    }
                }
            }
            return "";
        }

        bool form_value_truncated(const char* name) const override
        {
            (void)name;
            return form_truncated;
        }

        bool send_data_response(const char* content_type,
                                size_t total_len,
                                hal::DataFiller filler,
                                const char* filename) override
        {
            if (!send_data_result || content_type == nullptr || !filler)
            {
                return false;
            }

            DataResponseRecord rec;
            rec.content_type = content_type;
            rec.total_len = total_len;
            rec.filler = filler;
            rec.m_filename = (filename != nullptr) ? filename : "";

            // Collect the body at attach time: pull chunks with a
            // bounded buffer exactly as the transport would, then keep
            // the record for assertions.
            uint8_t chunk[4096];
            size_t produced = 0;
            while (produced < total_len)
            {
                const size_t to_pull =
                    (total_len - produced < sizeof(chunk))
                        ? (total_len - produced) : sizeof(chunk);
                const size_t n = filler(chunk, to_pull, produced);
                if (n == 0)
                {
                    break;
                }
                rec.body.append(reinterpret_cast<const char*>(chunk), n);
                produced += n;
            }
            rec.fill_mismatch = (produced != total_len);
            data_responses.push_back(std::move(rec));
            return true;
        }

        /**
         * @brief Simulates the transport ending a streaming response
         *        (client disconnect or completed stream).
         *
         * Invokes the recorded end callback, which frees the viewer
         * slot, exactly as the transport's response destruction would.
         */
        void end_stream_response(size_t index)
        {
            if (index < stream_responses.size() &&
                stream_responses[index].on_end)
            {
                stream_responses[index].on_end();
            }
        }

        /** @brief Simulates a premature client disconnect before final delivery. */
        void simulate_disconnect()
        {
            if (disconnect_handler)
            {
                disconnect_callback_invocations++;
                disconnect_handler();
            }
        }

        /** @brief Clears per-request response and body-tracking state. */
        void reset_request_state()
        {
            responses.clear();
            stream_responses.clear();
            data_responses.clear();
            body_chunks.clear();
            body_received.clear();
            body_handler = nullptr;
            disconnect_handler = nullptr;
            on_body_call_count = 0;
            on_disconnect_call_count = 0;
            disconnect_callback_invocations = 0;
            body_rejected = false;
            rejection_count = 0;
            chunks_ignored_after_rejection = 0;
            final_handler_invoked = false;
            error_responses_sent = 0;
        }

        // ============================================================
        // Helper methods for test setup
        // ============================================================
        void set_arg(const char* name, const char* value)
        {
            if (name == nullptr || arg_count >= MAX_ARGS)
            {
                return;
            }
            strncpy(args[arg_count].name, name,
                    sizeof(args[arg_count].name) - 1);
            args[arg_count].name[sizeof(args[arg_count].name) - 1] = '\0';
            strncpy(args[arg_count].value, value,
                    sizeof(args[arg_count].value) - 1);
            args[arg_count].value[sizeof(args[arg_count].value) - 1] = '\0';
            arg_count++;
        }

        /** Configure a simulated Content-Length header. */
        void set_content_length(size_t length)
        {
            content_length_present = true;
            content_length_value = length;
        }

        /** Configure a simulated header. */
        void set_header(const char* name, const char* value)
        {
            strncpy(header_name, name, sizeof(header_name) - 1);
            header_name[sizeof(header_name) - 1] = '\0';
            strncpy(header_value, value, sizeof(header_value) - 1);
            header_value[sizeof(header_value) - 1] = '\0';
        }

        /** Configure a simulated POST form parameter. */
        void set_form_value(const char* name, const char* value)
        {
            if (name == nullptr || form_param_count >= 2)
            {
                return;
            }
            strncpy(form_params[form_param_count].name, name,
                    sizeof(form_params[0].name) - 1);
            form_params[form_param_count].name[sizeof(form_params[0].name) - 1] = '\0';
            strncpy(form_params[form_param_count].value, value,
                    sizeof(form_params[0].value) - 1);
            form_params[form_param_count].value[sizeof(form_params[0].value) - 1] = '\0';
            form_param_count++;
        }

        /** Configure a simulated Basic Auth header from user:password. */
        void set_auth(const char* user, const char* password)
        {
            char raw[256];
            snprintf(raw, sizeof(raw), "%s:%s", user, password);

            static const char* TABLE =
                "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                "abcdefghijklmnopqrstuvwxyz"
                "0123456789+/";

            size_t len = strlen(raw);
            size_t out = 0;
            auth_value[out++] = 'B';
            auth_value[out++] = 'a';
            auth_value[out++] = 's';
            auth_value[out++] = 'i';
            auth_value[out++] = 'c';
            auth_value[out++] = ' ';

            unsigned int accum = 0;
            int bits = 0;
            for (size_t i = 0; i < len && out < sizeof(auth_value) - 1; i++)
            {
                accum = (accum << 8) | static_cast<unsigned char>(raw[i]);
                bits += 8;
                while (bits >= 6 && out < sizeof(auth_value) - 1)
                {
                    bits -= 6;
                    auth_value[out++] =
                        TABLE[(accum >> bits) & 0x3F];
                }
            }
            if (bits > 0 && out < sizeof(auth_value) - 1)
            {
                auth_value[out++] =
                    TABLE[(accum << (6 - bits)) & 0x3F];
            }
            while (out % 4 != 0 && out < sizeof(auth_value) - 1)
            {
                auth_value[out++] = '=';
            }
            auth_value[out] = '\0';
        }
};

/**
 * @class MockWebServerHal
 * @brief Configurable mock WebServerHal for native unit tests.
 *
 * Stores route registrations with their std::function handlers.
 * Tests configure mock_request state, then call simulate_request()
 * to invoke a route's handler with that mock request.
 */
class MockWebServerHal : public hal::WebServerHal
{
    public:
        // ============================================================
        // Configurable return values
        // ============================================================

        /** Value returned by init(). */
        bool init_result{true};

        // ============================================================
        // Call tracking
        // ============================================================

        int init_call_count{0};
        int stop_call_count{0};

        /** Record of a route registration. */
        struct RouteRecord
        {
            std::string uri;
            hal::HttpMethod method;
            std::function<void(hal::IRequestRef&)> handler;
        };
        std::vector<RouteRecord> registered_routes;

        /**
         * @brief Mock request object shared with simulate_request().
         *
         * Configure state on this object before calling simulate_request().
         * After the call, inspect mock_request.responses for handler output.
         */
        MockRequestRef mock_request;

        // ============================================================
        // Interface implementation
        // ============================================================

        bool init(uint16_t /*port*/) override
        {
            init_call_count++;
            return init_result;
        }

        void on(const char* uri, hal::HttpMethod method,
                std::function<void(hal::IRequestRef&)> handler) override
        {
            registered_routes.push_back({uri, method, std::move(handler)});
        }

        void stop() override
        {
            stop_call_count++;
        }

        // ============================================================
        // Simulation helper
        // ============================================================

        /**
         * @brief Simulates a request matching the given URI and method.
         *
         * Finds the registered handler and invokes it with mock_request.
         * The test should configure mock_request before calling this.
         *
         * @param uri     Request URI to match.
         * @param method  HTTP method to match.
         * @return true if a handler was found and invoked.
         */
        bool simulate_request(const char* uri, hal::HttpMethod method)
        {
            mock_request.reset_request_state();

            for (auto& route : registered_routes)
            {
                if (route.uri == uri && route.method == method)
                {
                    mock_request.final_handler_invoked = true;
                    route.handler(mock_request);
                    return true;
                }
            }
            return false;
        }

        /**
         * @brief Simulates a raw-body request delivered in ordered chunks.
         *
         * Runs the matching route handler (so it can register on_body() and
         * on_disconnect()), delivers each chunk with index/total, then runs
         * the final route handler unless the body handler rejected it.
         *
         * @param uri     Request URI to match.
         * @param method  HTTP method to match.
         * @param chunks  Ordered body chunks (binary-safe).
         * @return true if a handler was found and invoked.
         */
        bool simulate_body_request(const char* uri, hal::HttpMethod method,
                                   const std::vector<std::string>& chunks)
        {
            mock_request.reset_request_state();

            for (auto& route : registered_routes)
            {
                if (route.uri == uri && route.method == method)
                {
                    route.handler(mock_request);

                    size_t total = 0;
                    if (mock_request.content_length_present)
                    {
                        total = mock_request.content_length_value;
                    }
                    else
                    {
                        for (const std::string& chunk : chunks)
                        {
                            total += chunk.size();
                        }
                    }

                    size_t index = 0;
                    for (const std::string& chunk : chunks)
                    {
                        if (mock_request.body_rejected ||
                            mock_request.error_responses_sent > 0 ||
                            !mock_request.body_handler)
                        {
                            mock_request.chunks_ignored_after_rejection++;
                            continue;
                        }

                        MockRequestRef::BodyChunkRecord record;
                        record.data = chunk;
                        record.index = index;
                        record.total = total;
                        mock_request.body_chunks.push_back(std::move(record));
                        mock_request.body_received.append(chunk);
                        const uint8_t* data =
                            reinterpret_cast<const uint8_t*>(chunk.data());
                        if (!mock_request.body_handler(data, chunk.size(),
                                                      index, total))
                        {
                            mock_request.body_rejected = true;
                            mock_request.rejection_count++;
                            if (mock_request.error_responses_sent == 0)
                            {
                                mock_request.send(400, "application/json",
                                                  "{\"error\":\"body rejected\"}");
                            }
                        }
                        index += chunk.size();
                    }

                    // Final delivery is suppressed once the body has been
                    // rejected or an error response has already been sent.
                    if (!mock_request.body_rejected &&
                        mock_request.error_responses_sent == 0)
                    {
                        mock_request.final_handler_invoked = true;
                        route.handler(mock_request);
                    }
                    return true;
                }
            }
            return false;
        }
};

#endif // MOCK_WEB_SERVER_HAL_H
