#ifndef SIGNALING_CPP_CORE_JSON_H
#define SIGNALING_CPP_CORE_JSON_H

#include <memory>
#include <string>
#include <vector>
#include <cstdint>
#include <optional>
#include <string_view>
#include <initializer_list>

#include <simdjson.h>

namespace media_server::signaling
{

class json_writer
{
   public:
    json_writer& begin_object();
    json_writer& end_object();
    json_writer& begin_array();
    json_writer& end_array();
    json_writer& key(std::string_view name);
    json_writer& value(std::string_view text);
    json_writer& value(const char* text) { return value(std::string_view(text)); }
    json_writer& value(const std::string& text) { return value(std::string_view(text)); }
    json_writer& value(std::int64_t number);
    json_writer& value(std::uint64_t number);
    json_writer& value(int number) { return value(static_cast<std::int64_t>(number)); }
    json_writer& value(unsigned number) { return value(static_cast<std::uint64_t>(number)); }
    json_writer& value(bool flag);
    json_writer& null();
    json_writer& field(std::string_view name, std::string_view text) { return key(name).value(text); }
    json_writer& field(std::string_view name, const char* text) { return key(name).value(text); }
    json_writer& field(std::string_view name, const std::string& text) { return key(name).value(text); }
    json_writer& field(std::string_view name, std::int64_t number) { return key(name).value(number); }
    json_writer& field(std::string_view name, std::uint64_t number) { return key(name).value(number); }
    json_writer& field(std::string_view name, int number) { return key(name).value(number); }
    json_writer& field(std::string_view name, unsigned number) { return key(name).value(number); }
    json_writer& field(std::string_view name, bool flag) { return key(name).value(flag); }
    [[nodiscard]] std::string finish() const { return text_ + "\n"; }
    [[nodiscard]] const std::string& text() const { return text_; }

   private:
    void separate();

    std::string text_;
    std::vector<bool> first_;
    bool after_key_{};
};

std::string json_quote(std::string_view text);

enum class json_field_state
{
    missing,
    null,
    present,
    invalid,
};

class json_object
{
   public:
    static std::optional<json_object> parse(std::string_view body, std::initializer_list<std::string_view> allowed);

    [[nodiscard]] bool has(std::string_view key) const;
    [[nodiscard]] json_field_state string(std::string_view key, std::string& output) const;
    [[nodiscard]] json_field_state integer(std::string_view key, std::int64_t& output) const;
    [[nodiscard]] json_field_state number(std::string_view key, double& output) const;
    [[nodiscard]] json_field_state object(std::string_view key, json_object& output) const;
    [[nodiscard]] std::vector<std::string> keys() const;
    [[nodiscard]] bool only(std::initializer_list<std::string_view> allowed) const;

   private:
    std::shared_ptr<simdjson::dom::parser> parser_;
    simdjson::dom::object object_;
};

}    // namespace media_server::signaling

#endif
