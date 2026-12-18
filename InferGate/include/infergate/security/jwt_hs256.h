#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <string_view>

#include "nebula/base/result.h"

namespace infergate::security {

struct AuthPrincipal {
    std::string subject;
    std::string tenant;
    std::string api_key_id;
};

struct JwtVerifierOptions {
    std::string secret;
    std::optional<std::string> issuer;
    std::optional<std::string> audience;
    std::chrono::seconds clock_skew{30};
};

class JwtHs256Verifier final {
  public:
    explicit JwtHs256Verifier(JwtVerifierOptions options);

    [[nodiscard]] nebula::base::Result<AuthPrincipal> verifyAuthorizationHeader(
        std::string_view authorization_header,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now()) const;

  private:
    JwtVerifierOptions options_;
};

std::string makeHs256TestToken(std::string_view secret, std::string subject,
                               std::string tenant, std::string api_key_id,
                               std::int64_t issued_at, std::int64_t expires_at,
                               std::optional<std::string> issuer = std::nullopt,
                               std::optional<std::string> audience = std::nullopt);

}  // namespace infergate::security
