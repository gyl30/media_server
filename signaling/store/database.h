#ifndef SIGNALING_STORE_DATABASE_H
#define SIGNALING_STORE_DATABASE_H

#include <memory>
#include <string>
#include <vector>
#include <cstdint>
#include <optional>
#include <string_view>

#include "signaling/core/text.h"
#include "signaling/core/error.h"

struct sqlite3;

namespace media_server::signaling
{

struct gb_device
{
    std::string device_id;
    std::string name;
};

struct rtsp_source
{
    std::string source_id;
    std::string stream_name;
    std::string url;
    std::string username;
    std::string password;
    std::string desired_state;
};

struct rtsp_source_patch
{
    std::optional<std::string> stream_name;
    std::optional<std::string> url;
    std::optional<std::string> username;
    std::optional<std::string> password;
};

struct source_patch_result
{
    rtsp_source source;
    bool connection_changed;
};

struct push_device
{
    std::string device_id;
    std::string name;
    std::string protocol;
    std::string credential;
    std::int64_t expires_at{};
    std::int64_t used_at{};
};

inline constexpr std::string_view source_stopped = "stopped";
inline constexpr std::string_view source_running = "running";

[[nodiscard]] bool valid_pull_source_url(std::string_view value);
[[nodiscard]] bool valid_rtsp_source(const rtsp_source& source);
[[nodiscard]] bool valid_push_protocol(std::string_view protocol);
[[nodiscard]] std::string_view trim_space(std::string_view value);
[[nodiscard]] std::int64_t unix_milli(system_clock::time_point value);
[[nodiscard]] system_clock::time_point from_unix_milli(std::int64_t value);

class database
{
   public:
    static result<std::unique_ptr<database>> open(const std::string& path);
    ~database();
    database(const database&) = delete;
    database& operator=(const database&) = delete;

    result<void> create_device(const gb_device& device);
    result<gb_device> get_device(std::string_view device_id);
    result<std::vector<gb_device>> list_devices();
    result<void> delete_device(std::string_view device_id);
    result<std::string> next_broadcast_id(std::string_view domain);

    result<void> create_source(const rtsp_source& source);
    result<rtsp_source> get_source(std::string_view source_id);
    result<std::vector<rtsp_source>> list_sources();
    result<source_patch_result> patch_source(std::string_view source_id, const rtsp_source_patch& patch);
    result<void> delete_stopped_source(std::string_view source_id);
    result<rtsp_source> set_desired_state(std::string_view source_id, std::string_view desired);

    result<void> create_push_device(const push_device& device);
    result<push_device> get_push_device(std::string_view device_id);
    result<std::vector<push_device>> list_push_devices();
    result<void> patch_push_device(std::string_view device_id, std::string_view name, const std::optional<std::string>& protocol);
    result<void> renew_push_credential(std::string_view device_id, std::string_view credential, std::int64_t expires_at);
    result<std::string> consume_push_credential(std::string_view credential, std::int64_t now);
    result<void> delete_push_device(std::string_view device_id);

   private:
    explicit database(sqlite3* handle);

    sqlite3* handle_;
};

}    // namespace media_server::signaling

#endif
