#include <chrono>
#include <cstdlib>
#include <string>

#include "infergate/security/jwt_hs256.h"
#include "test_support.h"

int main() {
    using namespace infergate::security;
    const std::string secret = "infergate-test-secret-0123456789";
    JwtVerifierOptions options;
    options.secret = secret;
    options.issuer = "infergate-test";
    options.audience = "chat";
    options.clock_skew = std::chrono::seconds(0);
    JwtHs256Verifier verifier(options);
    const auto now = std::chrono::system_clock::time_point(std::chrono::seconds(1'700'000'000));
    const std::string token = makeHs256TestToken(secret, "user-7", "tenant-a", "key-9",
                                                 1'699'999'900, 1'700'000'100,
                                                 "infergate-test", "chat");
    auto result = verifier.verifyAuthorizationHeader("Bearer " + token, now);
    INFERGATE_CHECK(result.ok());
    INFERGATE_CHECK(result.value().subject == "user-7");
    INFERGATE_CHECK(result.value().tenant == "tenant-a");
    INFERGATE_CHECK(result.value().api_key_id == "key-9");

    std::string tampered = token;
    tampered.back() = tampered.back() == 'A' ? 'B' : 'A';
    INFERGATE_CHECK(!verifier.verifyAuthorizationHeader("Bearer " + tampered, now).ok());
    INFERGATE_CHECK(!verifier.verifyAuthorizationHeader("Basic abc", now).ok());

    const std::string expired = makeHs256TestToken(secret, "user-7", "tenant-a", "key-9",
                                                   1'699'999'000, 1'699'999'999,
                                                   "infergate-test", "chat");
    INFERGATE_CHECK(!verifier.verifyAuthorizationHeader("Bearer " + expired, now).ok());
    const std::string wrong_aud = makeHs256TestToken(secret, "user-7", "tenant-a", "key-9",
                                                     1'699'999'900, 1'700'000'100,
                                                     "infergate-test", "other");
    INFERGATE_CHECK(!verifier.verifyAuthorizationHeader("Bearer " + wrong_aud, now).ok());
    return EXIT_SUCCESS;
}
