#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include <cerrno>
#include <cstring>
#include <variant>
#include <algorithm>

#include <sqlite3.h>

#include "signaling/store/database.h"

namespace media_server::signaling
{
namespace
{

using parameter = std::variant<std::monostate, std::string_view, std::int64_t>;

class statement
{
   public:
    statement(sqlite3* handle, std::string_view sql, std::initializer_list<parameter> parameters)
    {
        if (sqlite3_prepare_v2(handle, sql.data(), static_cast<int>(sql.size()), &statement_, nullptr) != SQLITE_OK)
        {
            error_ = sqlite3_errmsg(handle);
            return;
        }
        int index = 1;
        for (const auto& value : parameters)
        {
            int bound = SQLITE_OK;
            if (const auto* text = std::get_if<std::string_view>(&value))
            {
                bound = sqlite3_bind_text(statement_, index, text->data(), static_cast<int>(text->size()), SQLITE_TRANSIENT);
            }
            else if (const auto* number = std::get_if<std::int64_t>(&value))
            {
                bound = sqlite3_bind_int64(statement_, index, *number);
            }
            else
            {
                bound = sqlite3_bind_null(statement_, index);
            }
            if (bound != SQLITE_OK)
            {
                error_ = sqlite3_errmsg(handle);
                return;
            }
            ++index;
        }
        handle_ = handle;
    }

    ~statement()
    {
        if (statement_ != nullptr)
        {
            sqlite3_finalize(statement_);
        }
    }

    statement(const statement&) = delete;
    statement& operator=(const statement&) = delete;

    int step()
    {
        if (handle_ == nullptr)
        {
            return SQLITE_ERROR;
        }
        const auto status = sqlite3_step(statement_);
        if (status != SQLITE_ROW && status != SQLITE_DONE)
        {
            error_ = sqlite3_errmsg(handle_);
        }
        return status;
    }

    [[nodiscard]] std::string text(int column) const
    {
        const auto* value = sqlite3_column_text(statement_, column);
        return value != nullptr
                   ? std::string(reinterpret_cast<const char*>(value), static_cast<std::size_t>(sqlite3_column_bytes(statement_, column)))
                   : std::string();
    }

    [[nodiscard]] std::int64_t integer(int column) const { return sqlite3_column_int64(statement_, column); }
    [[nodiscard]] const std::string& error() const { return error_; }

   private:
    sqlite3* handle_{};
    sqlite3_stmt* statement_{};
    std::string error_;
};

std::unexpected<signaling::error> store_error(std::string_view operation, const std::string& detail)
{
    return fail(failure::store_failed, std::string(operation) + ": " + detail);
}

result<int> execute(sqlite3* handle, std::string_view operation, std::string_view sql, std::initializer_list<parameter> parameters)
{
    statement query(handle, sql, parameters);
    if (query.step() != SQLITE_DONE)
    {
        return store_error(operation, query.error());
    }
    return sqlite3_changes(handle);
}

result<void> execute_script(sqlite3* handle, const char* sql)
{
    char* message = nullptr;
    if (sqlite3_exec(handle, sql, nullptr, nullptr, &message) != SQLITE_OK)
    {
        std::string detail = message != nullptr ? message : "unknown";
        sqlite3_free(message);
        return store_error("initialize database", detail);
    }
    return {};
}

constexpr std::string_view source_columns = "source_id, stream_name, url, username, password, desired_state";
constexpr std::string_view push_columns = "device_id, name, protocol, credential, credential_expires_at, credential_used_at";

rtsp_source read_source(const statement& row) { return rtsp_source{row.text(0), row.text(1), row.text(2), row.text(3), row.text(4), row.text(5)}; }

push_device read_push_device(const statement& row)
{
    return push_device{row.text(0), row.text(1), row.text(2), row.text(3), row.integer(4), row.integer(5)};
}

bool valid_port(std::string_view port)
{
    const auto parsed = parse_unsigned(port, 65535);
    return parsed && *parsed != 0;
}

class transaction
{
   public:
    explicit transaction(sqlite3* handle) : handle_(handle) { begun_ = sqlite3_exec(handle_, "BEGIN", nullptr, nullptr, nullptr) == SQLITE_OK; }
    ~transaction()
    {
        if (begun_ && !committed_)
        {
            sqlite3_exec(handle_, "ROLLBACK", nullptr, nullptr, nullptr);
        }
    }
    transaction(const transaction&) = delete;
    transaction& operator=(const transaction&) = delete;

    [[nodiscard]] bool begun() const { return begun_; }
    bool commit()
    {
        committed_ = sqlite3_exec(handle_, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK;
        return committed_;
    }

   private:
    sqlite3* handle_;
    bool begun_{};
    bool committed_{};
};

}    // namespace

std::string_view trim_space(std::string_view value) { return trim(value); }

std::int64_t unix_milli(system_clock::time_point value)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(value.time_since_epoch()).count();
}

system_clock::time_point from_unix_milli(std::int64_t value) { return system_clock::time_point(std::chrono::milliseconds(value)); }

bool valid_pull_source_url(std::string_view value)
{
    if (std::ranges::any_of(value, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F || c == ' '; }))
    {
        return false;
    }
    const auto scheme_end = value.find("://");
    if (scheme_end == std::string_view::npos || scheme_end == 0)
    {
        return false;
    }
    std::string scheme(value.substr(0, scheme_end));
    std::ranges::transform(scheme, scheme.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    auto rest = value.substr(scheme_end + 3);
    const auto authority_end = rest.find_first_of("/?#");
    const auto authority = rest.substr(0, authority_end);
    std::string_view path;
    if (authority_end != std::string_view::npos && rest[authority_end] == '/')
    {
        path = rest.substr(authority_end);
        path = path.substr(0, path.find_first_of("?#"));
    }
    if (authority.empty() || authority.find('@') != std::string_view::npos || authority.ends_with(':'))
    {
        return false;
    }
    std::string_view hostname = authority;
    std::string_view port;
    if (authority.starts_with('['))
    {
        const auto close = authority.find(']');
        if (close == std::string_view::npos)
        {
            return false;
        }
        hostname = authority.substr(1, close - 1);
        const auto after = authority.substr(close + 1);
        if (!after.empty())
        {
            if (!after.starts_with(':'))
            {
                return false;
            }
            port = after.substr(1);
        }
    }
    else if (const auto colon = authority.rfind(':'); colon != std::string_view::npos)
    {
        hostname = authority.substr(0, colon);
        port = authority.substr(colon + 1);
        if (hostname.find(':') != std::string_view::npos)
        {
            return false;
        }
    }
    if (hostname.empty())
    {
        return false;
    }
    if (scheme == "rtmp")
    {
        auto trimmed = path;
        if (trimmed.starts_with('/'))
        {
            trimmed.remove_prefix(1);
        }
        const auto slash = trimmed.find('/');
        if (slash == std::string_view::npos || slash == 0 || slash + 1 >= trimmed.size())
        {
            return false;
        }
    }
    else if (scheme != "rtsp" && scheme != "http")
    {
        return false;
    }
    return port.empty() || valid_port(port);
}

bool valid_rtsp_source(const rtsp_source& source)
{
    bool credentials = source.password.empty() || !source.username.empty();
    if (source.url.starts_with("rtmp://"))
    {
        credentials = source.username.empty() && source.password.empty();
    }
    else if (source.url.starts_with("http://"))
    {
        credentials = source.username.empty();
    }
    return valid_uuid_v4(source.source_id) && !source.stream_name.empty() && valid_pull_source_url(source.url) && credentials &&
           (source.desired_state == source_stopped || source.desired_state == source_running);
}

bool valid_push_protocol(std::string_view protocol) { return protocol == "rtmp" || protocol == "rtsp" || protocol == "whip"; }

database::database(sqlite3* handle) : handle_(handle) {}

database::~database() { sqlite3_close(handle_); }

result<std::unique_ptr<database>> database::open(const std::string& path)
{
    if (path.empty())
    {
        return fail(failure::store_failed, "database path is empty");
    }
    const auto descriptor = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (descriptor < 0)
    {
        return fail(failure::store_failed, std::string("open database file: ") + std::strerror(errno));
    }
    if (::fchmod(descriptor, 0600) != 0)
    {
        const auto detail = std::string("set database permissions: ") + std::strerror(errno);
        ::close(descriptor);
        return fail(failure::store_failed, detail);
    }
    ::close(descriptor);
    sqlite3* handle = nullptr;
    if (sqlite3_open_v2(path.c_str(), &handle, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, nullptr) != SQLITE_OK)
    {
        const std::string detail = handle != nullptr ? sqlite3_errmsg(handle) : "out of memory";
        sqlite3_close(handle);
        return fail(failure::store_failed, "open database: " + detail);
    }
    std::unique_ptr<database> store(new database(handle));
    sqlite3_busy_timeout(handle, 5000);
    auto initialized = execute_script(handle, R"(
        CREATE TABLE IF NOT EXISTS rtsp_sources (
            source_id TEXT PRIMARY KEY,
            stream_name TEXT NOT NULL UNIQUE,
            url TEXT NOT NULL,
            username TEXT NOT NULL,
            password TEXT NOT NULL,
            desired_state TEXT NOT NULL CHECK (desired_state IN ('stopped', 'running'))
        );
        CREATE TABLE IF NOT EXISTS push_devices (
            device_id TEXT PRIMARY KEY,
            name TEXT NOT NULL,
            protocol TEXT NOT NULL CHECK (protocol IN ('rtmp', 'rtsp', 'whip')),
            credential TEXT NOT NULL UNIQUE,
            credential_expires_at INTEGER NOT NULL,
            credential_used_at INTEGER NOT NULL DEFAULT 0
        );
        CREATE TABLE IF NOT EXISTS gb_devices (
            device_id TEXT PRIMARY KEY,
            name TEXT NOT NULL
        );
        CREATE TABLE IF NOT EXISTS gb_broadcast_sequence (
            domain TEXT PRIMARY KEY,
            last_value INTEGER NOT NULL CHECK (last_value BETWEEN 2 AND 9999999)
        ))");
    if (!initialized)
    {
        return fail(initialized.error());
    }
    return store;
}

result<void> database::create_device(const gb_device& device)
{
    if (!valid_digits(device.device_id, 20) || trim_space(device.name).empty())
    {
        return fail(failure::invalid_device, "invalid device");
    }
    const auto changed = execute(
        handle_, "create device", "INSERT INTO gb_devices (device_id, name) VALUES (?, ?) ON CONFLICT DO NOTHING", {device.device_id, device.name});
    if (!changed)
    {
        return fail(changed.error());
    }
    if (*changed == 0)
    {
        return fail(failure::device_exists, "device exists");
    }
    return {};
}

result<gb_device> database::get_device(std::string_view device_id)
{
    statement query(handle_, "SELECT device_id, name FROM gb_devices WHERE device_id = ?", {device_id});
    const auto status = query.step();
    if (status == SQLITE_ROW)
    {
        return gb_device{query.text(0), query.text(1)};
    }
    if (status == SQLITE_DONE)
    {
        return fail(failure::device_not_found, "device not found");
    }
    return store_error("get device", query.error());
}

result<std::vector<gb_device>> database::list_devices()
{
    statement query(handle_, "SELECT device_id, name FROM gb_devices ORDER BY device_id", {});
    std::vector<gb_device> devices;
    int status = SQLITE_ROW;
    while ((status = query.step()) == SQLITE_ROW)
    {
        devices.push_back(gb_device{query.text(0), query.text(1)});
    }
    if (status != SQLITE_DONE)
    {
        return store_error("list devices", query.error());
    }
    return devices;
}

result<void> database::delete_device(std::string_view device_id)
{
    const auto changed = execute(handle_, "delete device", "DELETE FROM gb_devices WHERE device_id = ?", {device_id});
    if (!changed)
    {
        return fail(changed.error());
    }
    if (*changed == 0)
    {
        return fail(failure::device_not_found, "device not found");
    }
    return {};
}

result<std::string> database::next_broadcast_id(std::string_view domain)
{
    if (!valid_digits(domain, 10))
    {
        return fail(failure::invalid_device, "invalid device");
    }
    statement query(handle_,
                    "INSERT INTO gb_broadcast_sequence (domain, last_value) VALUES (?, 2) "
                    "ON CONFLICT(domain) DO UPDATE SET last_value = last_value + 1 WHERE last_value < 9999999 RETURNING last_value",
                    {domain});
    if (query.step() != SQLITE_ROW)
    {
        return store_error("next broadcast id", query.error().empty() ? "sequence exhausted" : query.error());
    }
    const auto sequence = query.integer(0);
    std::array<char, 16> digits{};
    std::snprintf(digits.data(), digits.size(), "%07lld", static_cast<long long>(sequence));
    while (query.step() == SQLITE_ROW)
    {
    }
    return std::string(domain) + "136" + digits.data();
}

result<void> database::create_source(const rtsp_source& source)
{
    if (!valid_rtsp_source(source))
    {
        return fail(failure::invalid_source, "invalid source");
    }
    const auto changed = execute(handle_,
                                 "create source",
                                 "INSERT INTO rtsp_sources (source_id, stream_name, url, username, password, desired_state) "
                                 "VALUES (?, ?, ?, ?, ?, ?) ON CONFLICT DO NOTHING",
                                 {source.source_id, source.stream_name, source.url, source.username, source.password, source.desired_state});
    if (!changed)
    {
        return fail(changed.error());
    }
    if (*changed == 0)
    {
        return fail(failure::source_conflict, "source conflict");
    }
    return {};
}

result<rtsp_source> database::get_source(std::string_view source_id)
{
    statement query(handle_, "SELECT " + std::string(source_columns) + " FROM rtsp_sources WHERE source_id = ?", {source_id});
    const auto status = query.step();
    if (status == SQLITE_ROW)
    {
        return read_source(query);
    }
    if (status == SQLITE_DONE)
    {
        return fail(failure::source_not_found, "source not found");
    }
    return store_error("read source", query.error());
}

result<std::vector<rtsp_source>> database::list_sources()
{
    statement query(handle_, "SELECT " + std::string(source_columns) + " FROM rtsp_sources ORDER BY stream_name, source_id", {});
    std::vector<rtsp_source> sources;
    int status = SQLITE_ROW;
    while ((status = query.step()) == SQLITE_ROW)
    {
        sources.push_back(read_source(query));
    }
    if (status != SQLITE_DONE)
    {
        return store_error("list sources", query.error());
    }
    return sources;
}

result<source_patch_result> database::patch_source(std::string_view source_id, const rtsp_source_patch& patch)
{
    transaction scope(handle_);
    if (!scope.begun())
    {
        return store_error("begin source update", sqlite3_errmsg(handle_));
    }
    auto source = get_source(source_id);
    if (!source)
    {
        return fail(source.error());
    }
    const bool connection_changed = (patch.url && *patch.url != source->url) || (patch.username && *patch.username != source->username) ||
                                    (patch.password && *patch.password != source->password);
    if (patch.stream_name)
    {
        source->stream_name = *patch.stream_name;
    }
    if (patch.url)
    {
        source->url = *patch.url;
    }
    if (patch.username)
    {
        source->username = *patch.username;
    }
    if (patch.password)
    {
        source->password = *patch.password;
    }
    if (!valid_rtsp_source(*source))
    {
        return fail(failure::invalid_source, "invalid source");
    }
    const auto changed = execute(handle_,
                                 "update source",
                                 "UPDATE OR IGNORE rtsp_sources SET stream_name = ?, url = ?, username = ?, password = ? WHERE source_id = ?",
                                 {source->stream_name, source->url, source->username, source->password, source->source_id});
    if (!changed)
    {
        return fail(changed.error());
    }
    if (*changed == 0)
    {
        return fail(failure::source_conflict, "source conflict");
    }
    if (!scope.commit())
    {
        return store_error("commit source update", sqlite3_errmsg(handle_));
    }
    return source_patch_result{std::move(*source), connection_changed};
}

result<void> database::delete_stopped_source(std::string_view source_id)
{
    const auto changed =
        execute(handle_, "delete source", "DELETE FROM rtsp_sources WHERE source_id = ? AND desired_state = ?", {source_id, source_stopped});
    if (!changed)
    {
        return fail(changed.error());
    }
    if (*changed == 0)
    {
        const auto existing = get_source(source_id);
        if (!existing)
        {
            return fail(existing.error());
        }
        return fail(failure::source_conflict, "source conflict");
    }
    return {};
}

result<rtsp_source> database::set_desired_state(std::string_view source_id, std::string_view desired)
{
    if (desired != source_stopped && desired != source_running)
    {
        return fail(failure::invalid_source, "invalid source");
    }
    transaction scope(handle_);
    if (!scope.begun())
    {
        return store_error("begin desired state update", sqlite3_errmsg(handle_));
    }
    const auto changed =
        execute(handle_, "update desired state", "UPDATE rtsp_sources SET desired_state = ? WHERE source_id = ?", {desired, source_id});
    if (!changed)
    {
        return fail(changed.error());
    }
    if (*changed == 0)
    {
        return fail(failure::source_not_found, "source not found");
    }
    auto source = get_source(source_id);
    if (!source)
    {
        return source;
    }
    if (!scope.commit())
    {
        return store_error("commit desired state update", sqlite3_errmsg(handle_));
    }
    return source;
}

result<void> database::create_push_device(const push_device& device)
{
    if (!valid_uuid_v4(device.device_id) || trim_space(device.name).empty() || !valid_push_protocol(device.protocol) ||
        !valid_stream_token(device.credential))
    {
        return fail(failure::invalid_device, "invalid device");
    }
    const auto changed = execute(handle_,
                                 "create push device",
                                 "INSERT INTO push_devices (device_id, name, protocol, credential, credential_expires_at) VALUES (?, ?, ?, ?, ?)",
                                 {device.device_id, device.name, device.protocol, device.credential, device.expires_at});
    if (!changed)
    {
        return fail(changed.error());
    }
    return {};
}

result<push_device> database::get_push_device(std::string_view device_id)
{
    statement query(handle_, "SELECT " + std::string(push_columns) + " FROM push_devices WHERE device_id = ?", {device_id});
    const auto status = query.step();
    if (status == SQLITE_ROW)
    {
        return read_push_device(query);
    }
    if (status == SQLITE_DONE)
    {
        return fail(failure::device_not_found, "device not found");
    }
    return store_error("get push device", query.error());
}

result<std::vector<push_device>> database::list_push_devices()
{
    statement query(handle_, "SELECT " + std::string(push_columns) + " FROM push_devices ORDER BY device_id", {});
    std::vector<push_device> devices;
    int status = SQLITE_ROW;
    while ((status = query.step()) == SQLITE_ROW)
    {
        devices.push_back(read_push_device(query));
    }
    if (status != SQLITE_DONE)
    {
        return store_error("list push devices", query.error());
    }
    return devices;
}

result<void> database::patch_push_device(std::string_view device_id, std::string_view name, const std::optional<std::string>& protocol)
{
    if (trim_space(name).empty() || (protocol && !valid_push_protocol(*protocol)))
    {
        return fail(failure::invalid_device, "invalid device");
    }
    const auto changed = execute(handle_,
                                 "patch push device",
                                 "UPDATE push_devices SET name = ?, protocol = COALESCE(?, protocol) WHERE device_id = ?",
                                 {name, protocol ? parameter(std::string_view(*protocol)) : parameter(std::monostate{}), device_id});
    if (!changed)
    {
        return fail(changed.error());
    }
    if (*changed == 0)
    {
        return fail(failure::device_not_found, "device not found");
    }
    return {};
}

result<void> database::renew_push_credential(std::string_view device_id, std::string_view credential, std::int64_t expires_at)
{
    const auto changed = execute(handle_,
                                 "renew push credential",
                                 "UPDATE push_devices SET credential = ?, credential_expires_at = ?, credential_used_at = 0 WHERE device_id = ?",
                                 {credential, expires_at, device_id});
    if (!changed)
    {
        return fail(changed.error());
    }
    if (*changed == 0)
    {
        return fail(failure::device_not_found, "device not found");
    }
    return {};
}

result<std::string> database::consume_push_credential(std::string_view credential, std::int64_t now)
{
    statement query(handle_,
                    "UPDATE push_devices SET credential_used_at = ? WHERE credential = ? AND credential_used_at = 0 AND credential_expires_at > ? "
                    "RETURNING device_id",
                    {now, credential, now});
    const auto status = query.step();
    if (status == SQLITE_DONE)
    {
        return std::string();
    }
    if (status != SQLITE_ROW)
    {
        return store_error("consume push credential", query.error());
    }
    auto device_id = query.text(0);
    while (query.step() == SQLITE_ROW)
    {
    }
    return device_id;
}

result<void> database::delete_push_device(std::string_view device_id)
{
    const auto changed = execute(handle_, "delete push device", "DELETE FROM push_devices WHERE device_id = ?", {device_id});
    if (!changed)
    {
        return fail(changed.error());
    }
    return {};
}

}    // namespace media_server::signaling
