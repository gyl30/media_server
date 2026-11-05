#ifndef SIGNALING_CPP_WEB_ASSETS_H
#define SIGNALING_CPP_WEB_ASSETS_H

#include <optional>
#include <string_view>

namespace media_server::signaling
{

struct web_asset
{
    std::string_view name;
    std::string_view content_type;
    std::string_view data;
};

std::optional<web_asset> find_web_asset(std::string_view name);

}    // namespace media_server::signaling

#endif
