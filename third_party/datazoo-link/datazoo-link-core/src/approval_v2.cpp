#include "datazoo/link/core/approval_v2.hpp"

#include <limits>
#include <mutex>
#include <set>

#include "datazoo/link/core/assertion.hpp"
#include "datazoo/link/core/canonical_json.hpp"
#include "datazoo/link/core/crypto.hpp"
#include "datazoo/link/core/errors.hpp"
#include "datazoo/link/core/jws.hpp"

namespace datazoo::link::core {

std::string sign_approval_v2(ISigner& signer, const ApprovalV2Claims& c) {
    if (c.iss.empty() || c.tid.empty() || c.aud.empty() || c.jti.empty() ||
        c.req_id.empty() || c.req_sub.empty() || c.app_sub.empty() ||
        c.sid.empty() || c.client.empty() || c.tool.empty() ||
        c.args_sha256.empty() || c.policy_fp.empty()) {
        throw Error(ErrorCode::ApprovalInvalid, "approval: missing required claim");
    }
    if (c.max_rows < 0) {
        throw Error(ErrorCode::ApprovalInvalid, "approval: max_rows must be non-negative");
    }
    if (c.app_sub == c.req_sub) {
        throw Error(ErrorCode::ApprovalSelfApproved,
                    "GW-R003: approver must differ from requester (four-eyes required)");
    }
    if (c.iat <= 0 || c.exp <= c.iat || (c.exp - c.iat) > kMaxApprovalLifetimeSec) {
        throw Error(ErrorCode::ApprovalBadLifetime,
                    "approval: lifetime must be in (0, 900] seconds");
    }
    nlohmann::json payload = {
        {"iss", c.iss},
        {"tid", c.tid},
        {"aud", c.aud},
        {"jti", c.jti},
        {"req_id", c.req_id},
        {"req_sub", c.req_sub},
        {"app_sub", c.app_sub},
        {"sid", c.sid},
        {"client", c.client},
        {"tool", c.tool},
        {"routes", c.routes},
        {"args_sha256", c.args_sha256},
        {"policy_fp", c.policy_fp},
        {"max_rows", c.max_rows},
        {"iat", c.iat},
        {"exp", c.exp},
    };
    return jws::encode_es256(
        kApprovalV2Typ, signer.kid(), payload,
        [&](std::string_view in) { return signer.sign_es256(in); });
}

ApprovalV2Verifier::ApprovalV2Verifier(TrustBundle pinned_bundle,
                                       std::shared_ptr<ITrustBundleVerifier> bundle_verifier,
                                       std::shared_ptr<IClock> clock)
    : bundle_(validate_pinned_trust_bundle(pinned_bundle)),
      bundle_verifier_(std::move(bundle_verifier)),
      clock_(clock ? std::move(clock) : make_system_clock()) {
    if (!bundle_verifier_) {
        throw Error(ErrorCode::InvalidArgument, "approval verifier: trust bundle verifier required");
    }
    rebuild_cache_locked();
}

void ApprovalV2Verifier::rebuild_cache_locked() {
    online_keys_ = build_online_key_cache(bundle_);
}

void ApprovalV2Verifier::update_bundle(TrustBundle pinned_bundle) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    bundle_ = validate_pinned_trust_bundle(pinned_bundle, &bundle_);
    rebuild_cache_locked();
}

ApprovalV2Claims ApprovalV2Verifier::verify(std::string_view token,
                                               const ApprovalV2VerifyContext& ctx) const {
    if (ctx.expected_outpost_id.empty() || ctx.expected_enrollment_gen == 0 ||
        ctx.expected_req_sub.empty() || ctx.expected_sid.empty() ||
        ctx.expected_client.empty() || ctx.expected_tool.empty() ||
        ctx.expected_args_sha256.empty() || ctx.expected_policy_fp.empty()) {
        throw Error(ErrorCode::InvalidArgument, "approval: incomplete verification context");
    }

    int64_t now = clock_->now_s();
    std::string expected_issuer;
    std::string expected_tenant;
    jws::VerifiedToken verified;
    {
        std::shared_lock<std::shared_mutex> lk(mu_);
        if (bundle_.not_after <= 0 || now >= bundle_.not_after) {
            throw Error(ErrorCode::TrustExpired, "approval: pinned trust bundle has expired");
        }
        expected_issuer = bundle_.issuer;
        expected_tenant = bundle_.tenant_id;
        verified = jws::verify_es256(
            token, kApprovalV2Typ,
            [&](std::string_view kid) -> std::optional<PKey> {
                auto it = online_keys_.find(kid);
                return it == online_keys_.end() ? std::nullopt : std::optional<PKey>(it->second);
            });
    }

    const auto& j = verified.claims;
    static const std::set<std::string_view> kKnownApprovalClaims = {
        "iss", "tid", "aud", "jti", "req_id", "req_sub", "app_sub", "sid",
        "client", "tool", "routes", "args_sha256", "policy_fp", "max_rows", "iat", "exp",
    };
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (!kKnownApprovalClaims.count(it.key()) && is_security_relevant_unknown_field(it.key())) {
            throw Error(ErrorCode::ApprovalInvalid,
                        "approval: unsupported security-relevant claim " + it.key());
        }
    }
    auto get_s = [&](const char* k) -> std::string {
        auto it = j.find(k);
        return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string();
    };

    ApprovalV2Claims c;
    c.iss = get_s("iss");
    c.tid = get_s("tid");
    c.aud = get_s("aud");
    c.jti = get_s("jti");
    c.req_id = get_s("req_id");
    c.req_sub = get_s("req_sub");
    c.app_sub = get_s("app_sub");
    c.sid = get_s("sid");
    c.client = get_s("client");
    c.tool = get_s("tool");
    c.args_sha256 = get_s("args_sha256");
    c.policy_fp = get_s("policy_fp");
    if (!read_checked_i64(j, "max_rows", c.max_rows) ||
        !read_checked_i64(j, "iat", c.iat) ||
        !read_checked_i64(j, "exp", c.exp)) {
        throw Error(ErrorCode::ApprovalInvalid, "approval: invalid numeric claim");
    }
    if (c.max_rows < 0) {
        throw Error(ErrorCode::ApprovalInvalid, "approval: max_rows must be non-negative");
    }
    if (auto it = j.find("routes"); it != j.end()) {
        if (!it->is_array()) {
            throw Error(ErrorCode::ApprovalInvalid, "approval: routes must be an array");
        }
        for (const auto& r : *it) {
            if (!r.is_string()) {
                throw Error(ErrorCode::ApprovalInvalid, "approval: route entries must be strings");
            }
            c.routes.push_back(r.get<std::string>());
        }
    }

    if (c.iss != expected_issuer || c.tid != expected_tenant) {
        throw Error(ErrorCode::ApprovalInvalid, "approval: issuer or tenant mismatch");
    }
    std::string expected_aud = make_assertion_audience(ctx.expected_outpost_id, ctx.expected_enrollment_gen);
    if (c.aud != expected_aud) {
        throw Error(ErrorCode::ApprovalWrongAudience, "approval: audience mismatch");
    }
    if (c.jti.empty() || c.req_id.empty() || c.req_sub.empty() || c.app_sub.empty()) {
        throw Error(ErrorCode::ApprovalInvalid, "approval: missing identity or nonce claim");
    }
    if (c.app_sub == c.req_sub) {
        throw Error(ErrorCode::ApprovalSelfApproved,
                    "GW-R003: approver must differ from requester");
    }
    // Bind token to the ACTUAL invoking caller (prevents admin Bob from reusing Alice's approval).
    if (!ct_equals(c.req_sub, ctx.expected_req_sub)) {
        throw Error(ErrorCode::ApprovalInvalid, "approval: req_sub does not match caller");
    }
    if (!ctx.expected_req_id.empty() && !ct_equals(c.req_id, ctx.expected_req_id)) {
        throw Error(ErrorCode::ApprovalInvalid, "approval: req_id mismatch");
    }
    if (c.sid != ctx.expected_sid || c.client != ctx.expected_client) {
        throw Error(ErrorCode::ApprovalWrongSite, "approval: site/client mismatch");
    }
    if (c.tool != ctx.expected_tool) {
        throw Error(ErrorCode::ApprovalWrongTool, "approval: tool mismatch");
    }
    if (!ct_equals(c.policy_fp, ctx.expected_policy_fp)) {
        throw Error(ErrorCode::ApprovalPolicyMismatch, "approval: policy_fp mismatch");
    }
    if (!ct_equals(c.args_sha256, ctx.expected_args_sha256)) {
        throw Error(ErrorCode::ApprovalArgsMismatch, "approval: args_sha256 mismatch");
    }
    if (c.iat <= 0 || c.exp <= c.iat || (c.exp - c.iat) > kMaxApprovalLifetimeSec) {
        throw Error(ErrorCode::ApprovalBadLifetime, "approval: lifetime exceeds 15m maximum");
    }

    if (c.iat > now + kApprovalFutureLeewaySec) {
        throw Error(ErrorCode::ApprovalInvalid,
                    "approval: " + format_clock_skew_guidance(c.iat - now, kApprovalFutureLeewaySec));
    }
    if (c.exp <= now - kApprovalExpiryLeewaySec) {
        throw Error(ErrorCode::ApprovalExpired,
                    "approval: expired. Check your system clock (NTP sync) or request a new approval.");
    }
    return c;
}

}  // namespace datazoo::link::core
