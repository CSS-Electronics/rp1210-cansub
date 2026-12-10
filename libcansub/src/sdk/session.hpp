#ifndef CANSUB_SDK_SESSION_HPP
#define CANSUB_SDK_SESSION_HPP

/* One SDK context (one CAN channel) on the SDK's socket glue.
 *
 * The glue owns the sockets and the I/O thread. This class adds what RP1210 needs on top: a reader
 * thread that hands every received frame to the bus (which keeps its own bounded queue), the
 * end-of-stream notification, blocking send with a timeout, and the mapping to status_t. */

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

#include "cansub/cansub_socket_glue_helpers.h"
#include "cansub/status.hpp"

namespace cansub::sdk
{

class session
{
public:
    /* Called with every received frame from the reader thread, with the glue lock held. Must not
     * call back into the session. */
    using frame_handler = std::function<void(const cansub_frame &)>;

    /* Called once when an open data stream ends, for whatever reason. Same rules as above. */
    using end_handler = std::function<void()>;

    session() = default;
    ~session();

    session(const session &) = delete;
    session &operator=(const session &) = delete;

    /* Creates the glue (resolves the host, starts its I/O thread). No REST traffic yet. */
    status_t start(const std::string &host, int channel, frame_handler on_frame, end_handler on_end,
                   std::string &error);

    /* Version check, wait until the channel is stopped, PHY. */
    status_t setup(const cansub_socket_glue_phy &phy, std::string &api_version, std::string &error);

    /* One REST request on the control stream, waiting for its response. */
    status_t request(const char *method, const std::string &path, const std::string &body,
                     int &http_status, std::string &response, std::string &error);

    /* Opens the data stream (the WebSocket), which starts the CAN channel on the device. */
    status_t open(std::string &error);

    status_t send(const cansub_frame &frame);

    bool is_open() const;

    /* Graceful close with the glue's escalation. Idempotent. */
    void close();

private:
    void reader_loop();

    cansub_socket_glue_ctx *glue_ = nullptr;
    int channel_ = 0;
    frame_handler on_frame_;
    end_handler on_end_;
    std::thread reader_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> was_open_{false};
    bool end_reported_ = false; /* only touched by the reader thread and close() after the join */
};

} // namespace cansub::sdk

#endif
