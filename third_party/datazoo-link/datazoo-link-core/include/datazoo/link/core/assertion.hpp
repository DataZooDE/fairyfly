#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <shared_mutex>
#include <string>
#include <string_view>

#include "datazoo/link/core/clock.hpp"
#include "datazoo/link/core/crypto.hpp"
#include "datazoo/link/core/signer.hpp"
#include "datazoo/link/core/trust_bundle.hpp"

namespace datazoo::link::core {

inline constexpr std::string_view kAssertionTyp = "datazoo-link+jwt";
inline constexpr int64_t kMaxAssertionLifetimeSec = 60;
inline constexpr int64_t kAssertionFutureLeewaySec = 30;
inline constexpr int64_t kAssertionExpiryLeewaySec = 15;
inline constexpr int64_t kAssertionSeenKeepSec = 120;
static_assert(kAssertionSeenKeepSec > kAssertionExpiryLeewaySec,
              "Replay cache retention must exceed assertion expiry leeway");

struct AssertionClaims {
    std::string iss;
    std::string tid;
    std::string aud;          // "<node_id>:<enrollment_gen>"
    std::string sub;          // Immutable cloud user ID (never email)
    std::string idp_iss;      // Optional enterprise SSO issuer
    std::string idp_sub;      // Optional enterprise SSO immutable sub
    std::string client_id;
    std::string platform;
    std::string jti;          // 128-bit unique token ID
    std::string req;          // Request ID (<shard_id>.<random>)
    std::string channel;      // "mcp" | "quack"
    std::string args_sha256;  // Lower-case hex SHA-256 of RFC 8785 JCS args
    int64_t iat = 0;
    int64_t exp = 0;
    std::string res;          // Optional signed workspace/resource identifier
};

struct AssertionVerifyContext {
    std::string expected_outpost_id;
    uint64_t expected_enrollment_gen = 0;
    std::string expected_request_id;
    std::string expected_channel;      // "mcp" | "quack"
    std::string expected_args_sha256;  // Required exact match (constant-time)
    std::string expected_res;          // Optional: when non-empty, token MUST carry matching res
};

// Shared strict validator for workspace/resource (`res`) claims across assertions & confirmations.
// Rejects empty, >128 bytes, whitespace/control chars, wildcards (*, ?), '/', '\', '#', and "..".
bool is_valid_workspace_id(std::string_view res) noexcept;

std::string make_assertion_audience(std::string_view outpost_id, uint64_t enrollment_gen);
std::string compute_mcp_args_sha256(std::string_view method,
                                    std::string_view name_or_uri,
                                    const nlohmann::json& params);
std::string compute_quack_args_sha256(std::string_view op_type,
                                      std::string_view connection_id_or_digest);

// Signs an datazoo-link+jwt call assertion (ES256). Rejects lifetime > 60s or invalid claims.
std::string sign_assertion(ISigner& signer, const AssertionClaims& claims);

// Thread-safe cryptographic + policy verifier for datazoo-link+jwt call assertions.
// Replay (jti) checking is delegated to IReplayLedger in datazoo-link-node so it persists across restarts.
class AssertionVerifier {
public:
    AssertionVerifier(TrustBundle pinned_bundle,
                      std::shared_ptr<ITrustBundleVerifier> bundle_verifier,
                      std::shared_ptr<IClock> clock = nullptr);

    // Atomically advances the pinned trust bundle (validates issuer, tenant, keys, monotonic version).
    void update_bundle(TrustBundle pinned_bundle);

    // Throws Error (or ClockSkewError / ExpiredError) with closed ErrorCode on any failure.
    AssertionClaims verify(std::string_view token, const AssertionVerifyContext& ctx) const;

private:
    void rebuild_cache_locked();

    mutable std::shared_mutex mu_;
    TrustBundle bundle_;
    std::map<std::string, PKey, std::less<>> online_keys_;
    std::shared_ptr<ITrustBundleVerifier> bundle_verifier_;
    std::shared_ptr<IClock> clock_;
};

}  // namespace datazoo::link::core
