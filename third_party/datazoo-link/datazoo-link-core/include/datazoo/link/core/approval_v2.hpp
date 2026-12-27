#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

#include "datazoo/link/core/clock.hpp"
#include "datazoo/link/core/crypto.hpp"
#include "datazoo/link/core/signer.hpp"
#include "datazoo/link/core/trust_bundle.hpp"

namespace datazoo::link::core {

inline constexpr std::string_view kApprovalV2Typ = "datazoo-link-approval+jwt";
inline constexpr int64_t kMaxApprovalLifetimeSec = 900;      // 15 min hard cap
inline constexpr int64_t kDefaultApprovalLifetimeSec = 300;  // 5 min default
inline constexpr int64_t kApprovalFutureLeewaySec = 30;
inline constexpr int64_t kApprovalExpiryLeewaySec = 15;

struct ApprovalV2Claims {
    std::string iss;
    std::string tid;
    std::string aud;          // "<outpost_id>:<enrollment_gen>"
    std::string jti;          // Single-use nonce ID
    std::string req_id;       // Pending approval request ID
    std::string req_sub;      // Requesting user immutable ID
    std::string app_sub;      // Approving admin immutable ID (MUST != req_sub!)
    std::string sid;          // SAP SID
    std::string client;       // SAP client
    std::string tool;         // Registered pack.tool
    std::vector<std::string> routes;
    std::string args_sha256;  // SHA-256 hex of RFC 8785 JCS args
    std::string policy_fp;    // Outpost policy fingerprint
    int64_t max_rows = 0;
    int64_t iat = 0;
    int64_t exp = 0;
};

struct ApprovalV2VerifyContext {
    std::string expected_outpost_id;
    uint64_t expected_enrollment_gen = 0;
    std::string expected_req_sub;      // Required: must match token req_sub (and != app_sub!)
    std::string expected_req_id;       // Optional: if non-empty, must match token req_id
    std::string expected_sid;
    std::string expected_client;
    std::string expected_tool;
    std::string expected_args_sha256;
    std::string expected_policy_fp;
};

// Signs an datazoo-link-approval+jwt v2 token (ES256).
// Enforces app_sub != req_sub, max_rows >= 0, and exp - iat <= 900s before signing.
std::string sign_approval_v2(ISigner& signer, const ApprovalV2Claims& claims);

// Thread-safe verifier for datazoo-link-approval+jwt v2 strictly against a pinned TrustBundle.
// Replay (single-use consumption) is enforced atomically in state.duckdb (datazoo-link-node).
class ApprovalV2Verifier {
public:
    ApprovalV2Verifier(TrustBundle pinned_bundle,
                       std::shared_ptr<ITrustBundleVerifier> bundle_verifier,
                       std::shared_ptr<IClock> clock = nullptr);

    // Atomically advances the pinned trust bundle (validates issuer, tenant, keys, monotonic version).
    void update_bundle(TrustBundle pinned_bundle);

    // Throws Error with closed ErrorCode (GW-R003 on self-approval, etc.) on failure.
    ApprovalV2Claims verify(std::string_view token, const ApprovalV2VerifyContext& ctx) const;

private:
    void rebuild_cache_locked();

    mutable std::shared_mutex mu_;
    TrustBundle bundle_;
    std::map<std::string, PKey, std::less<>> online_keys_;
    std::shared_ptr<ITrustBundleVerifier> bundle_verifier_;
    std::shared_ptr<IClock> clock_;
};

}  // namespace datazoo::link::core
