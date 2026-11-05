#include <array>
#include <optional>

#include <openssl/evp.h>
#include <openssl/crypto.h>

#include "signaling_cpp/core/text.h"
#include "signaling_cpp/gb/digest_auth.h"

namespace media_server::signaling
{
namespace
{

constexpr std::string_view digest_opaque = "media-server-signaling";

bool ident_char(char value)
{
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') || (value >= '0' && value <= '9') || value == '-';
}

std::optional<std::map<std::string, std::string, std::less<>>> parse_credentials(std::string_view value)
{
    if (!value.starts_with("Digest "))
    {
        return std::nullopt;
    }
    value.remove_prefix(7);
    std::map<std::string, std::string, std::less<>> result;
    std::size_t index = 0;
    const auto skip_white = [&]
    {
        while (index < value.size() && value[index] == ' ')
        {
            ++index;
        }
    };
    const auto ident = [&]
    {
        const auto start = index;
        while (index < value.size() && ident_char(value[index]))
        {
            ++index;
        }
        return std::string(value.substr(start, index - start));
    };
    for (bool first = true;; first = false)
    {
        skip_white();
        if (index >= value.size())
        {
            break;
        }
        if (!first)
        {
            if (value[index] != ',')
            {
                return std::nullopt;
            }
            ++index;
            skip_white();
        }
        auto key = ident();
        skip_white();
        if (index >= value.size() || value[index] != '=')
        {
            return std::nullopt;
        }
        ++index;
        skip_white();
        std::string parameter;
        if (index < value.size() && value[index] == '"')
        {
            ++index;
            bool escaped = false;
            bool closed = false;
            while (index < value.size())
            {
                const auto character = value[index++];
                if (escaped)
                {
                    parameter += character;
                    escaped = false;
                    continue;
                }
                if (character == '\\')
                {
                    escaped = true;
                    continue;
                }
                if (character == '"')
                {
                    closed = true;
                    break;
                }
                parameter += character;
            }
            if (!closed)
            {
                return std::nullopt;
            }
        }
        else
        {
            parameter = ident();
        }
        if (key == "nc" &&
            (parameter.empty() || parameter.size() > 16 || parameter.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos ||
             std::stoull(parameter, nullptr, 16) > 0x7FFFFFFFULL))
        {
            return std::nullopt;
        }
        result[key] = parameter;
    }
    return result;
}

}    // namespace

std::string md5_hex(std::string_view value)
{
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int size = 0;
    EVP_Digest(value.data(), value.size(), digest.data(), &size, EVP_md5(), nullptr);
    static constexpr std::string_view digits = "0123456789abcdef";
    std::string result;
    for (unsigned int index = 0; index < size; ++index)
    {
        result.push_back(digits[digest[index] >> 4U]);
        result.push_back(digits[digest[index] & 0x0FU]);
    }
    return result;
}

digest_authenticator::digest_authenticator(std::string realm, std::string password) : realm_(std::move(realm)), password_(std::move(password)) {}

std::string digest_authenticator::challenge(std::string_view device_id, steady_clock::time_point now)
{
    const auto nonce = random_hex(16);
    expire(now);
    nonces_[nonce] = nonce_entry{std::string(device_id), now + std::chrono::minutes(5)};
    return "Digest realm=\"" + realm_ + "\", nonce=\"" + nonce + "\", opaque=\"" + std::string(digest_opaque) + "\", algorithm=MD5";
}

void digest_authenticator::expire(steady_clock::time_point now)
{
    std::erase_if(nonces_, [now](const auto& entry) { return now >= entry.second.expires; });
}

bool digest_authenticator::verify(
    std::string_view device_id, std::string_view method, std::string_view request_uri, std::string_view authorization, steady_clock::time_point now)
{
    const auto credentials = parse_credentials(authorization);
    if (!credentials)
    {
        return false;
    }
    const auto field = [&](std::string_view key)
    {
        const auto found = credentials->find(key);
        return found == credentials->end() ? std::string() : found->second;
    };
    const auto nonce = field("nonce");
    if (field("username") != device_id || field("realm") != realm_ || field("uri") != request_uri)
    {
        return false;
    }
    const auto a1 = md5_hex(std::string(device_id) + ":" + realm_ + ":" + password_);
    const auto a2 = md5_hex(std::string(method) + ":" + std::string(request_uri));
    const auto expected = md5_hex(a1 + ":" + nonce + ":" + a2);
    const auto entry = nonces_.find(nonce);
    if (entry == nonces_.end() || entry->second.device_id != device_id || now >= entry->second.expires)
    {
        if (entry != nonces_.end() && now >= entry->second.expires)
        {
            nonces_.erase(entry);
        }
        return false;
    }
    const auto response = field("response");
    if (response.size() != expected.size() || CRYPTO_memcmp(response.data(), expected.data(), expected.size()) != 0)
    {
        return false;
    }
    nonces_.erase(entry);
    return true;
}

}    // namespace media_server::signaling
