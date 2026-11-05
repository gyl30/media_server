#ifndef SIGNALING_CPP_GB_DIGEST_AUTH_H
#define SIGNALING_CPP_GB_DIGEST_AUTH_H

#include <map>
#include <string>
#include <string_view>

#include "signaling_cpp/core/async_event.h"

namespace media_server::signaling
{

class digest_authenticator
{
   public:
    digest_authenticator(std::string realm, std::string password);

    std::string challenge(std::string_view device_id, steady_clock::time_point now);
    bool verify(std::string_view device_id,
                std::string_view method,
                std::string_view request_uri,
                std::string_view authorization,
                steady_clock::time_point now);
    void expire(steady_clock::time_point now);

   private:
    struct nonce_entry
    {
        std::string device_id;
        steady_clock::time_point expires;
    };

    std::string realm_;
    std::string password_;
    std::map<std::string, nonce_entry, std::less<>> nonces_;
};

[[nodiscard]] std::string md5_hex(std::string_view value);

}    // namespace media_server::signaling

#endif
