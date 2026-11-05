#ifndef SIGNALING_CPP_GB_MANSCDP_H
#define SIGNALING_CPP_GB_MANSCDP_H

#include <memory>
#include <string>
#include <vector>
#include <cstdint>
#include <optional>
#include <string_view>

#include <pugixml.hpp>

#include "signaling_cpp/core/error.h"

namespace media_server::signaling
{

class manscdp_document
{
   public:
    [[nodiscard]] pugi::xml_node root() const { return document_->document_element(); }
    [[nodiscard]] std::string root_name() const { return root().name(); }

   private:
    friend result<manscdp_document> decode_manscdp(std::string_view body);

    std::shared_ptr<pugi::xml_document> document_;
};

result<manscdp_document> decode_manscdp(std::string_view body);

struct xml_int
{
    bool valid{true};
    std::optional<std::int64_t> value;
};

[[nodiscard]] std::optional<std::string> xml_text(pugi::xml_node parent, const char* name);
[[nodiscard]] std::string xml_string(pugi::xml_node parent, const char* name);
[[nodiscard]] xml_int xml_integer(pugi::xml_node parent, const char* name);
[[nodiscard]] xml_int xml_attribute_integer(pugi::xml_node node, const char* name);
[[nodiscard]] pugi::xml_node xml_last_child(pugi::xml_node parent, const char* name);

[[nodiscard]] std::string xml_escape(std::string_view value);
[[nodiscard]] std::string manscdp_query(std::string_view command,
                                        std::int64_t sn,
                                        std::string_view device_id,
                                        std::string_view start_time = {},
                                        std::string_view end_time = {},
                                        std::string_view type = {});
[[nodiscard]] std::string manscdp_ptz(std::int64_t sn, std::string_view device_id, std::string_view command);
[[nodiscard]] std::string manscdp_alarm_response(std::int64_t sn, std::string_view device_id);

}    // namespace media_server::signaling

#endif
