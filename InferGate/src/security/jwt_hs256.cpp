#include "infergate/security/jwt_hs256.h"

#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <limits>
#include <vector>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include "infergate/json/value.h"
#include "nebula/base/status.h"

namespace infergate::security {
namespace {

nebula::base::Status invalid(std::string message) {
    return {nebula::base::StatusCode::kInvalidArgument, std::move(message)};
}

std::string base64UrlEncode(std::string_view input) {
    if (input.empty()) return {};
    std::string encoded(((input.size() + 2U) / 3U) * 4U, '\0');
    const int written = EVP_EncodeBlock(
        reinterpret_cast<unsigned char*>(encoded.data()),
        reinterpret_cast<const unsigned char*>(input.data()),
        static_cast<int>(input.size()));
    encoded.resize(static_cast<std::size_t>(written));
    while (!encoded.empty() && encoded.back() == '=') encoded.pop_back();
    for (char& c : encoded) {
        if (c == '+') c = '-';
        else if (c == '/') c = '_';
    }
    return encoded;
}

nebula::base::Result<std::string> base64UrlDecode(std::string_view input) {
    std::string normalized(input);
    for (char& c : normalized) {
        if (c == '-') c = '+';
        else if (c == '_') c = '/';
        else if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '=')) {
            return invalid("JWT base64url contains an invalid character");
        }
    }
    const std::size_t remainder = normalized.size() % 4U;
    if (remainder == 1U) return invalid("Invalid JWT base64url length");
    if (remainder != 0U) normalized.append(4U - remainder, '=');
    if (normalized.empty()) return std::string{};
    std::string decoded((normalized.size() / 4U) * 3U, '\0');
    const int written = EVP_DecodeBlock(
        reinterpret_cast<unsigned char*>(decoded.data()),
        reinterpret_cast<const unsigned char*>(normalized.data()),
        static_cast<int>(normalized.size()));
    if (written < 0) return invalid("JWT base64url decoding failed");
    std::size_t padding = 0U;
    if (!normalized.empty() && normalized.back() == '=') ++padding;
    if (normalized.size() >= 2U && normalized[normalized.size() - 2U] == '=') ++padding;
    decoded.resize(static_cast<std::size_t>(written) - padding);
    return decoded;
}

std::string hmacSha256(std::string_view secret, std::string_view input) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0U;
    HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
         reinterpret_cast<const unsigned char*>(input.data()), input.size(),
         digest.data(), &digest_size);
    return std::string(reinterpret_cast<const char*>(digest.data()), digest_size);
}

std::optional<std::int64_t> integerClaim(const infergate::json::Value& root,
                                         std::string_view key) {
    const auto* value = root.find(key);
    if (value == nullptr || !value->isNumber()) return std::nullopt;
    const double number = value->asNumber();
    // JSON numbers are represented as double. Check the exact int64 domain
    // before conversion; static_cast from an out-of-range floating value is not
    // a valid way to reject hostile JWT claims. The upper bound is exclusive
    // because +2^63 is representable as double but not as int64_t.
    constexpr double kInt64Min = -9223372036854775808.0;
    constexpr double kInt64MaxExclusive = 9223372036854775808.0;
    if (!std::isfinite(number) || std::floor(number) != number ||
        number < kInt64Min || number >= kInt64MaxExclusive) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(number);
}

std::optional<std::string> stringClaim(const infergate::json::Value& root,
                                       std::string_view key) {
    const auto* value = root.find(key);
    if (value == nullptr || !value->isString()) return std::nullopt;
    return value->asString();
}

bool audienceClaimMatches(const infergate::json::Value& root,
                          std::string_view expected) {
    const auto* value = root.find("aud");
    if (value == nullptr) return false;
    if (value->isString()) return value->asString() == expected;
    if (!value->isArray()) return false;
    for (const auto& entry : value->asArray()) {
        if (!entry.isString()) return false;
        if (entry.asString() == expected) return true;
    }
    return false;
}

bool expiredWithSkew(std::int64_t now, std::int64_t expiry,
                     std::int64_t skew) noexcept {
    if (skew < 0) return true;
    if (expiry > std::numeric_limits<std::int64_t>::max() - skew) return false;
    return now > expiry + skew;
}

bool beforeNotBeforeWithSkew(std::int64_t now, std::int64_t not_before,
                             std::int64_t skew) noexcept {
    if (skew < 0) return true;
    if (now > std::numeric_limits<std::int64_t>::max() - skew) return false;
    return now + skew < not_before;
}

}  // namespace

JwtHs256Verifier::JwtHs256Verifier(JwtVerifierOptions options)
    : options_(std::move(options)) {
    if (options_.secret.size() < 16U) {
        throw std::invalid_argument("JWT HS256 secret must be at least 16 bytes");
    }
    if (options_.clock_skew < std::chrono::seconds::zero()) {
        throw std::invalid_argument("JWT clock skew must not be negative");
    }
}

nebula::base::Result<AuthPrincipal> JwtHs256Verifier::verifyAuthorizationHeader(
    std::string_view authorization_header,
    std::chrono::system_clock::time_point now) const {
    constexpr std::string_view prefix = "Bearer ";
    if (!authorization_header.starts_with(prefix)) {
        return invalid("Authorization must use a Bearer token");
    }
    const std::string_view token = authorization_header.substr(prefix.size());
    const std::size_t first = token.find('.');
    const std::size_t second = first == std::string_view::npos ? first : token.find('.', first + 1U);
    if (first == std::string_view::npos || second == std::string_view::npos ||
        token.find('.', second + 1U) != std::string_view::npos) {
        return invalid("JWT must contain header.payload.signature");
    }
    const auto header_text = base64UrlDecode(token.substr(0, first));
    const auto payload_text = base64UrlDecode(token.substr(first + 1U, second - first - 1U));
    const auto signature = base64UrlDecode(token.substr(second + 1U));
    if (!header_text.ok()) return header_text.status();
    if (!payload_text.ok()) return payload_text.status();
    if (!signature.ok()) return signature.status();

    const auto header = infergate::json::parse(header_text.value());
    const auto payload = infergate::json::parse(payload_text.value());
    if (!header.ok() || !header.value().isObject()) return invalid("JWT header is not a valid JSON object");
    if (!payload.ok() || !payload.value().isObject()) return invalid("JWT payload is not a valid JSON object");
    const auto alg = stringClaim(header.value(), "alg");
    if (!alg.has_value() || *alg != "HS256") return invalid("Only JWT alg=HS256 is supported");
    if (const auto typ = stringClaim(header.value(), "typ"); typ.has_value() && *typ != "JWT") {
        return invalid("JWT typ must be JWT");
    }

    const std::string signing_input(token.substr(0, second));
    const std::string expected = hmacSha256(options_.secret, signing_input);
    if (signature.value().size() != expected.size() ||
        CRYPTO_memcmp(signature.value().data(), expected.data(), expected.size()) != 0) {
        return invalid("JWT signature verification failed");
    }

    const std::int64_t now_seconds = std::chrono::duration_cast<std::chrono::seconds>(
        now.time_since_epoch()).count();
    const std::int64_t skew = options_.clock_skew.count();
    const auto exp = integerClaim(payload.value(), "exp");
    if (!exp.has_value() || expiredWithSkew(now_seconds, *exp, skew)) {
        return invalid("JWT is expired or missing exp");
    }
    if (const auto nbf = integerClaim(payload.value(), "nbf");
        nbf.has_value() && beforeNotBeforeWithSkew(now_seconds, *nbf, skew)) {
        return invalid("JWT is not active yet");
    }
    if (options_.issuer.has_value()) {
        const auto iss = stringClaim(payload.value(), "iss");
        if (!iss.has_value() || *iss != *options_.issuer) return invalid("JWT issuer mismatch");
    }
    if (options_.audience.has_value() &&
        !audienceClaimMatches(payload.value(), *options_.audience)) {
        return invalid("JWT audience mismatch");
    }
    const auto subject = stringClaim(payload.value(), "sub");
    if (!subject.has_value() || subject->empty()) return invalid("JWT is missing a non-empty sub");

    AuthPrincipal principal;
    principal.subject = *subject;
    principal.tenant = stringClaim(payload.value(), "tenant").value_or("default");
    principal.api_key_id = stringClaim(payload.value(), "api_key_id").value_or("");
    return principal;
}

std::string makeHs256TestToken(std::string_view secret, std::string subject,
                               std::string tenant, std::string api_key_id,
                               std::int64_t issued_at, std::int64_t expires_at,
                               std::optional<std::string> issuer,
                               std::optional<std::string> audience) {
    infergate::json::Value::Object header{{"alg", "HS256"}, {"typ", "JWT"}};
    infergate::json::Value::Object payload{{"sub", std::move(subject)},
                                           {"tenant", std::move(tenant)},
                                           {"api_key_id", std::move(api_key_id)},
                                           {"iat", issued_at}, {"exp", expires_at}};
    if (issuer.has_value()) payload.emplace("iss", *issuer);
    if (audience.has_value()) payload.emplace("aud", *audience);
    const std::string first = base64UrlEncode(infergate::json::stringify(header));
    const std::string second = base64UrlEncode(infergate::json::stringify(payload));
    const std::string signing_input = first + "." + second;
    return signing_input + "." + base64UrlEncode(hmacSha256(secret, signing_input));
}

}  // namespace infergate::security
