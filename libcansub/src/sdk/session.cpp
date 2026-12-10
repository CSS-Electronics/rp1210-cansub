#include "session.hpp"

#include <cstdio>
#include <vector>

#include "convert.hpp"

namespace cansub::sdk
{

namespace
{

constexpr uint32_t setup_timeout_ms = 10000;   /* version, wait for stopped (2 s), PHY */
constexpr uint32_t request_timeout_ms = 10000; /* connect + TLS + one REST request, as before */
constexpr uint32_t open_timeout_ms = 5000;     /* data stream: connect + TLS + WebSocket upgrade */
constexpr uint32_t close_timeout_ms = 2000;    /* graceful close 1 s, then forced close 1 s */
constexpr uint32_t send_timeout_ms = 1000;     /* a full transmit queue */
constexpr uint32_t reader_wait_ms = 100;       /* reader wake-up when idle, to see stop_ */
constexpr size_t response_limit = 64 * 1024;   /* REST bodies are small (filter lists at most) */

std::string result_name(cansub_result code)
{
    char name[64] = "";
    const cansub_result size = cansub_result_name(code, name, sizeof(name));

    return (size > 0 && (size_t)size <= sizeof(name)) ? name : "result " + std::to_string(code);
}

} // namespace

session::~session()
{
    close();
}

status_t session::start(const std::string &host, int channel, frame_handler on_frame, end_handler on_end,
                        std::string &error)
{
    if (glue_ != nullptr)
    {
        return status_t::already_open;
    }

    cansub_context_options options = {};
    options.struct_size = sizeof(options);
    options.host = host.c_str();
    options.channel = (uint32_t)channel;
    options.accept_any_device = accept_any_device_for(host) ? 1 : 0;

    char reason[256] = "";
    glue_ = cansub_socket_glue_create(&options, 1, reason, sizeof(reason));

    if (glue_ == nullptr)
    {
        error = reason;

        return (error.find("invalid options") != std::string::npos) ? status_t::invalid_argument
                                                                    : status_t::connect_failed;
    }

    channel_ = channel;
    on_frame_ = std::move(on_frame);
    on_end_ = std::move(on_end);
    stop_ = false;
    was_open_ = false;
    end_reported_ = false;
    reader_ = std::thread([this] { reader_loop(); });

    return status_t::ok;
}

status_t session::setup(const cansub_socket_glue_phy &phy, std::string &api_version, std::string &error)
{
    if (glue_ == nullptr)
    {
        return status_t::not_open;
    }

    char reason[256] = "";
    uint32_t version = 0;
    const cansub_result result =
        cansub_socket_glue_setup(glue_, 0, &phy, setup_timeout_ms, &version, reason, sizeof(reason));
    error = reason;

    if (version != 0)
    {
        api_version = api_version_text(version);
    }

    switch (result)
    {
        case CANSUB_RESULT_OK:            return status_t::ok;
        case CANSUB_RESULT_NOT_SUPPORTED: return status_t::api_version_unsupported;
        case CANSUB_RESULT_AGAIN:         return status_t::channel_busy;
        case CANSUB_RESULT_NOT_FOUND:     return status_t::invalid_argument;
        case CANSUB_RESULT_INVALID_ARG:   return status_t::invalid_argument;
        default:                          return status_t::http_error;
    }
}

status_t session::request(const char *method, const std::string &path, const std::string &body,
                          int &http_status, std::string &response, std::string &error)
{
    http_status = 0;
    response.clear();

    if (glue_ == nullptr)
    {
        return status_t::not_open;
    }

    std::vector<char> buffer(response_limit);

    cansub_socket_glue_http_request call = {};
    call.method = method;
    call.path = path.c_str();
    call.body = body.empty() ? nullptr : body.c_str();

    cansub_socket_glue_http_response reply = {};
    reply.buffer = buffer.data();
    reply.buffer_size = buffer.size();

    const cansub_result size = cansub_socket_glue_request(glue_, 0, &call, &reply, request_timeout_ms);

    if (size < 0)
    {
        error = std::string(method) + " " + path + ": " + result_name(size);

        return (size == CANSUB_RESULT_CLOSED) ? status_t::disconnected : status_from_result(size);
    }

    if ((size_t)size > buffer.size())
    {
        error = std::string(method) + " " + path + ": response too large";

        return status_t::protocol_error;
    }

    http_status = (int)reply.http_status;
    response.assign(buffer.data(), (size_t)size);

    return status_t::ok;
}

status_t session::open(std::string &error)
{
    if (glue_ == nullptr)
    {
        return status_t::not_open;
    }

    char reason[256] = "";
    const cansub_result result = cansub_socket_glue_start(glue_, 0, open_timeout_ms, reason, sizeof(reason));
    error = reason;

    if (result == CANSUB_RESULT_OK)
    {
        was_open_ = true;

        return status_t::ok;
    }

    return status_from_result(result);
}

status_t session::send(const cansub_frame &frame)
{
    if (glue_ == nullptr)
    {
        return status_t::not_open;
    }

    const uint64_t deadline = cansub_socket_glue_now() + (uint64_t)send_timeout_ms * 1000000ull;

    for (;;)
    {
        cansub_result result = CANSUB_RESULT_ERROR;
        cansub_state state = CANSUB_STATE_INVALID;

        CANSUB_SOCKET_GLUE_WITH(glue_, 0, api)
        {
            result = cansub_frame_send(api, &frame);
            state = cansub_get_state(api);
        }

        switch (result)
        {
            case CANSUB_RESULT_OK:
                return status_t::ok;
            case CANSUB_RESULT_AGAIN:
            case CANSUB_RESULT_MEMORY:
            {
                if (state != CANSUB_STATE_OPEN && !was_open_)
                {
                    return status_t::not_open;
                }

                const uint64_t now = cansub_socket_glue_now();

                if (now >= deadline)
                {
                    return status_t::queue_full;
                }

                cansub_socket_glue_wait(glue_, 0, CANSUB_READY_CAN_TX,
                                        (uint32_t)((deadline - now + 999999ull) / 1000000ull));
                break;
            }
            case CANSUB_RESULT_CLOSED:        return status_t::disconnected;
            case CANSUB_RESULT_INVALID_STATE: return status_t::not_open;
            case CANSUB_RESULT_INVALID_ARG:   return status_t::invalid_argument;
            default:                          return status_t::internal_error;
        }
    }
}

bool session::is_open() const
{
    bool open = false;

    if (glue_ != nullptr)
    {
        CANSUB_SOCKET_GLUE_WITH(glue_, 0, api)
        {
            open = (cansub_get_state(api) == CANSUB_STATE_OPEN);
        }
    }

    return open;
}

void session::close()
{
    if (glue_ == nullptr)
    {
        return;
    }

    /* The reader keeps delivering frames until the close completes, as before. */
    (void)cansub_socket_glue_close(glue_, 0, close_timeout_ms);

    stop_ = true;

    if (reader_.joinable())
    {
        reader_.join();
    }

    if (was_open_ && !end_reported_ && on_end_)
    {
        end_reported_ = true;
        on_end_();
    }

    cansub_socket_glue_destroy(glue_);
    glue_ = nullptr;
}

void session::reader_loop()
{
    while (!stop_)
    {
        cansub_socket_glue_wait(glue_, 0, CANSUB_READY_CAN_RX, reader_wait_ms);

        CANSUB_SOCKET_GLUE_WITH(glue_, 0, api)
        {
            cansub_frame frame;

            while (cansub_frame_recv(api, &frame) == CANSUB_RESULT_OK)
            {
                if (on_frame_)
                {
                    on_frame_(frame);
                }
            }

            /* Report the end of an open data stream once. */
            if (was_open_ && !end_reported_ && cansub_get_state(api) != CANSUB_STATE_OPEN)
            {
                end_reported_ = true;

                if (on_end_)
                {
                    on_end_();
                }
            }
        }
    }
}

} // namespace cansub::sdk
