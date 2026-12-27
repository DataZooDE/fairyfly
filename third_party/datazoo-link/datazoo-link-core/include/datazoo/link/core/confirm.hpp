#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <shared_mutex>
#include <string>
#include <string_view>

#include "datazoo/link/core/clock.hpp"
#include "datazoo/link/core/crypto.hpp"
#include "datazoo/link/core/signer.hpp"
#include "datazoo/link/core/tool_grammar.hpp"
#include "datazoo/link/core/trust_bundle.hpp"

namespace datazoo::link::core {

// Separate Solo second-device user-presence confirmation token.
// NEVER accepted by ApprovalV2Verifier, and NEVER relaxes four-eyes
// (app_sub != req_sub) on datazoo-link-approval+jwt.
inline constexpr std::string_view kConfirmTyp = "datazoo-link-confirm+jwt";
inline constexpr int64_t kMaxConfirmLifetimeSec = 300;      // 5 min hard cap
inline constexpr int64_t kDefaultConfirmLifetimeSec = 120;  // 2 min default
inline constexpr int64_t kConfirmFutureLeewaySec = 30;
inline constexpr int64_t kConfirmExpiryLeewaySec = 15;

struct ConfirmClaims {
    std::string iss;
    std::string tid;
    std::string aud;          // "<node_id>:<enrollment_gen>"
    std::string res;          // Workspace / resource identifier
    std::string jti;          // Single-use nonce ID
    std::string req_id;       // Pending confirmation request ID
    std::string sub;          // Single user immutable ID (owner confirming from second device)
    std::string device_id;    // Confirming second device ID
    std::string tool;         // Product-validated tool name (ToolGrammar)
    std::string args_sha256;  // SHA-256 hex of RFC 8785 JCS args
    std::string policy_fp;    // Node policy fingerprint
    int64_t iat = 0;
    int64_t exp = 0;
};

struct ConfirmVerifyContext {
    std::string expected_node_id;
    uint64_t expected_enrollment_gen = 0;
    std::string expected_res;
    std::string expected_sub;
    std::string expected_device_id;
    std::string expected_req_id;  // Optional: if non-empty, must match token req_id
    std::string expected_tool;
    std::string expected_args_sha256;
    std::string expected_policy_fp;
    ToolGrammar tool_grammar = ToolGrammar::dotted_or_simple();
};

// Signs a datazoo-link-confirm+jwt token (ES256).
// Enforces non-empty fields, ToolGrammar validity, and exp - iat <= 300s.
std::string sign_confirm(ISigner& signer,
                         const ConfirmClaims& claims,
                         const ToolGrammar& grammar = ToolGrammar::dotted_or_simple());

// Thread-safe verifier for datazoo-link-confirm+jwt strictly against cached online keys
// from a pinned TrustBundle (offline trust root keys are NEVER accepted).
class ConfirmVerifier {
public:
    ConfirmVerifier(TrustBundle pinned_bundle,
                    std::shared_ptr<ITrustBundleVerifier> bundle_verifier,
                    std::shared_ptr<IClock> clock = nullptr);

    void update_bundle(TrustBundle pinned_bundle);

    // Throws Error (or ClockSkewError / ExpiredError) on any failure.
    ConfirmClaims verify(std::string_view token, const ConfirmVerifyContext& ctx) const;

private:
    void rebuild_cache_locked();

    mutable std::shared_mutex mu_;
    TrustBundle bundle_;
    std::map<std::string, PKey, std::less<>> online_keys_;
    std::shared_ptr<ITrustBundleVerifier> bundle_verifier_;
    std::shared_ptr<IClock> clock_;
};

}  // namespace datazoo::link::core
