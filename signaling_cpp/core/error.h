#ifndef SIGNALING_CPP_CORE_ERROR_H
#define SIGNALING_CPP_CORE_ERROR_H

#include <string>
#include <utility>
#include <expected>

namespace media_server::signaling
{

enum class failure
{
    invalid,
    canceled,
    deadline_exceeded,
    store_failed,
    device_not_found,
    device_exists,
    invalid_device,
    device_offline,
    device_stopping,
    channel_not_found,
    channel_offline,
    live_stopping,
    live_not_found,
    live_changed,
    media_rejected,
    media_failed,
    sip_failed,
    sip_rejected,
    broadcast_busy,
    broadcast_not_found,
    broadcast_rejected,
    broadcast_remote_bye,
    playback_not_streaming,
    playback_control_busy,
    playback_rejected,
    playback_control_invalid,
    source_not_found,
    source_conflict,
    invalid_source,
    rtsp_pull_exists,
    source_not_running,
    media_not_ready,
};

struct error
{
    failure code{failure::invalid};
    int status{};
    std::string detail;
};

template <typename T>
using result = std::expected<T, error>;

inline std::unexpected<error> fail(failure code, std::string detail = {}) { return std::unexpected(error{code, 0, std::move(detail)}); }

inline std::unexpected<error> fail(failure code, int status, std::string detail) { return std::unexpected(error{code, status, std::move(detail)}); }

inline std::unexpected<error> fail(error value) { return std::unexpected(std::move(value)); }

inline std::string describe(const error& value)
{
    if (value.code == failure::media_rejected)
    {
        return "media server rejected request: status=" + std::to_string(value.status) + " code=" + value.detail;
    }
    return value.detail;
}

}    // namespace media_server::signaling

#endif
