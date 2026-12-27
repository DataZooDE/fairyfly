#include "datazoo/link/core/confirm.hpp"

#include <mutex>
#include <set>

#include "datazoo/link/core/assertion.hpp"
#include "datazoo/link/core/canonical_json.hpp"
#include "datazoo/link/core/errors.hpp"
#include "datazoo/link/core/jws.hpp"

namespace datazoo::link::core {

std::string sign_confirm(ISigner& signer,
                         const ConfirmClaims& c,
                         const ToolGrammar& grammar) {
    if (c.iss.empty() || c.tid.empty() || c.aud.empty() || c.res.empty() ||
        c.jti.empty() || c.req_id.empty() || c.sub.empty() || c.device_id.empty() ||
        c.tool.empty() || c.args_sha256.empty() || c.policy_fp.empty()) {
        throw Error(ErrorCode::ApprovalInvalid, "confirm: missing required claim");
    }
    if (!is_valid_workspace_id(c.res)) {
        throw Error(ErrorCode::InvalidArgument, "confirm: invalid workspace res claim");
    }
    if (!grammar.is_valid(c.tool)) {
        throw Error(ErrorCode::ApprovalWrongTool, "confirm: tool name violates configured grammar");
    }
    if (c.iat <= 0 || c.exp <= c.iat || (c.exp - c.iat) > kMaxConfirmLifetimeSec) {
        throw Error(ErrorCode::ApprovalBadLifetime,
                    "confirm: lifetime must be in (0, 300] seconds");
    }
    nlohmann::json payload = {
        {"iss", c.iss},
        {"tid", c.tid},
        {"aud", c.aud},
        {"res", c.res},
        {"jti", c.jti},
        {"req_id", c.req_id},
        {"sub", c.sub},
        {"device_id", c.device_id},
        {"tool", c.tool},
        {"args_sha256", c.args_sha256},
        {"policy_fp", c.policy_fp},
        {"iat", c.iat},
        {"exp", c.exp},
    };
    return jws::encode_es256(
        kConfirmTyp, signer.kid(), payload,
        [&](std::string_view in) { return signer.sign_es256(in); });
}

ConfirmVerifier::ConfirmVerifier(TrustBundle pinned_bundle,
                                 std::shared_ptr<ITrustBundleVerifier> bundle_verifier,
                                 std::shared_ptr<IClock> clock)
    : bundle_(validate_pinned_trust_bundle(pinned_bundle)),
      bundle_verifier_(std::move(bundle_verifier)),
      clock_(clock ? std::move(clock) : make_system_clock()) {
    if (!bundle_verifier_) {
        throw Error(ErrorCode::InvalidArgument, "confirm verifier: trust bundle verifier required");
    }
    rebuild_cache_locked();
}

void ConfirmVerifier::rebuild_cache_locked() {
    online_keys_ = build_online_key_cache(bundle_);
}

void ConfirmVerifier::update_bundle(TrustBundle pinned_bundle) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    bundle_ = validate_pinned_trust_bundle(pinned_bundle, &bundle_);
    rebuild_cache_locked();
}

ConfirmClaims ConfirmVerifier::verify(std::string_view token,
                                      const ConfirmVerifyContext& ctx) const {
    if (ctx.expected_node_id.empty() || ctx.expected_enrollment_gen == 0 ||
        ctx.expected_res.empty() || ctx.expected_sub.empty() ||
        ctx.expected_device_id.empty() || ctx.expected_tool.empty() ||
        ctx.expected_args_sha256.empty() || ctx.expected_policy_fp.empty()) {
        throw Error(ErrorCode::InvalidArgument, "confirm: incomplete verification context");
    }
    if (!ctx.tool_grammar.is_valid(ctx.expected_tool)) {
        throw Error(ErrorCode::ApprovalWrongTool, "confirm: expected tool violates grammar");
    }

    int64_t now = clock_->now_s();
    std::string expected_issuer;
    std::string expected_tenant;
    jws::VerifiedToken verified;
    {
        std::shared_lock<std::shared_mutex> lk(mu_);
        if (bundle_.not_after <= 0 || now >= bundle_.not_after) {
            throw Error(ErrorCode::TrustExpired, "confirm: pinned trust bundle has expired");
        }
        expected_issuer = bundle_.issuer;
        expected_tenant = bundle_.tenant_id;
        verified = jws::verify_es256(
            token, kConfirmTyp,
            [&](std::string_view kid) -> std::optional<PKey> {
                auto it = online_keys_.find(kid);
                return it == online_keys_.end() ? std::nullopt : std::optional<PKey>(it->second);
            });
    }

    const auto& j = verified.claims;
    static const std::set<std::string_view> kKnownConfirmClaims = {
        "iss", "tid", "aud", "res", "jti", "req_id", "sub", "device_id",
        "tool", "args_sha256", "policy_fp", "iat", "exp",
    };
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (!kKnownConfirmClaims.count(it.key()) && is_security_relevant_unknown_field(it.key())) {
            throw Error(ErrorCode::ApprovalInvalid,
                        "confirm: unsupported security-relevant claim " + it.key());
        }
    }
    auto get_s = [&](const char* k) -> std::string {
        auto it = j.find(k);
        return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string();
    };

    ConfirmClaims c;
    c.iss = get_s("iss");
    c.tid = get_s("tid");
    c.aud = get_s("aud");
    c.res = get_s("res");
    c.jti = get_s("jti");
    c.req_id = get_s("req_id");
    c.sub = get_s("sub");
    c.device_id = get_s("device_id");
    c.tool = get_s("tool");
    c.args_sha256 = get_s("args_sha256");
    c.policy_fp = get_s("policy_fp");
    if (!read_checked_i64(j, "iat", c.iat) || !read_checked_i64(j, "exp", c.exp)) {
        throw Error(ErrorCode::ApprovalInvalid, "confirm: invalid iat/exp claim");
    }

    if (c.iss != expected_issuer || c.tid != expected_tenant) {
        throw Error(ErrorCode::ApprovalInvalid, "confirm: issuer or tenant mismatch");
    }
    std::string expected_aud = make_assertion_audience(ctx.expected_node_id, ctx.expected_enrollment_gen);
    if (c.aud != expected_aud) {
        throw Error(ErrorCode::ApprovalWrongAudience, "confirm: audience mismatch");
    }
    if (!is_valid_workspace_id(c.res) || !ct_equals(c.res, ctx.expected_res)) {
        throw Error(ErrorCode::ApprovalWrongAudience, "confirm: workspace res mismatch");
    }
    if (c.jti.empty() || c.req_id.empty() || c.sub.empty() || c.device_id.empty()) {
        throw Error(ErrorCode::ApprovalInvalid, "confirm: missing identity or nonce claim");
    }
    if (!ct_equals(c.sub, ctx.expected_sub)) {
        throw Error(ErrorCode::ApprovalInvalid, "confirm: sub mismatch");
    }
    if (!ct_equals(c.device_id, ctx.expected_device_id)) {
        throw Error(ErrorCode::ApprovalInvalid, "confirm: device_id mismatch");
    }
    if (!ctx.expected_req_id.empty() && !ct_equals(c.req_id, ctx.expected_req_id)) {
        throw Error(ErrorCode::ApprovalInvalid, "confirm: req_id mismatch");
    }
    if (!ctx.tool_grammar.is_valid(c.tool) || c.tool != ctx.expected_tool) {
        throw Error(ErrorCode::ApprovalWrongTool, "confirm: tool mismatch");
    }
    if (!ct_equals(c.policy_fp, ctx.expected_policy_fp)) {
        throw Error(ErrorCode::ApprovalPolicyMismatch, "confirm: policy_fp mismatch");
    }
    if (!ct_equals(c.args_sha256, ctx.expected_args_sha256)) {
        throw Error(ErrorCode::ApprovalArgsMismatch, "confirm: args_sha256 mismatch");
    }
    if (c.iat <= 0 || c.exp <= c.iat || (c.exp - c.iat) > kMaxConfirmLifetimeSec) {
        throw Error(ErrorCode::ApprovalBadLifetime, "confirm: lifetime exceeds 5m maximum");
    }

    int64_t offset = c.iat - now;
    if (c.iat > now + kConfirmFutureLeewaySec) {
        throw ClockSkewError(
            offset,
            "confirm: " + format_clock_skew_guidance(offset, kConfirmFutureLeewaySec));
    }
    if (c.exp <= now - kConfirmExpiryLeewaySec) {
        int64_t late_s = now - c.exp;
        throw ExpiredError(
            late_s, offset,
            "confirm: expired " + std::to_string(late_s) + "s ago. " +
                format_clock_skew_guidance(offset, kConfirmExpiryLeewaySec));
    }
    return c;
}

}  // namespace datazoo::link::core
