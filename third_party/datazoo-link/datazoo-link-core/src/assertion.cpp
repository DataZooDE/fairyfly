#include "datazoo/link/core/assertion.hpp"

#include <limits>
#include <mutex>
#include <set>

#include "datazoo/link/core/canonical_json.hpp"
#include "datazoo/link/core/errors.hpp"
#include "datazoo/link/core/jws.hpp"

namespace datazoo::link::core {

bool is_valid_workspace_id(std::string_view res) noexcept {
    if (res.empty() || res.size() > 128) return false;
    if (res.find("..") != std::string_view::npos) return false;
    for (unsigned char ch : res) {
        if (ch <= 0x20 || ch >= 0x7F || ch == '*' || ch == '?' ||
            ch == '\\' || ch == '/' || ch == '#') {
            return false;
        }
    }
    return true;
}

std::string make_assertion_audience(std::string_view outpost_id, uint64_t enrollment_gen) {
    return std::string(outpost_id) + ":" + std::to_string(enrollment_gen);
}

std::string compute_mcp_args_sha256(std::string_view method,
                                    std::string_view name_or_uri,
                                    const nlohmann::json& params) {
    if (!json_value_within_depth(params, kMaxJsonNestingDepth > 0 ? kMaxJsonNestingDepth - 1 : 0)) {
        throw Error(ErrorCode::InvalidArgument, "JCS: params exceeds maximum nesting depth");
    }
    nlohmann::json obj = {
        {"method", std::string(method)},
        {"name_or_uri", std::string(name_or_uri)},
        {"params", params.is_null() ? nlohmann::json::object() : params},
    };
    return jcs_sha256_hex(obj);
}

std::string compute_quack_args_sha256(std::string_view op_type,
                                      std::string_view connection_id_or_digest) {
    nlohmann::json obj = {
        {"op_type", std::string(op_type)},
        {"target", std::string(connection_id_or_digest)},
    };
    return jcs_sha256_hex(obj);
}

std::string sign_assertion(ISigner& signer, const AssertionClaims& c) {
    if (c.iss.empty() || c.tid.empty() || c.aud.empty() || c.sub.empty() ||
        c.jti.empty() || c.req.empty() || c.args_sha256.empty()) {
        throw Error(ErrorCode::AuthInvalid, "assertion: missing required claim");
    }
    if (c.channel != "mcp" && c.channel != "quack") {
        throw Error(ErrorCode::AuthChannelMismatch, "assertion: invalid channel");
    }
    if (c.iat <= 0 || c.exp <= c.iat || (c.exp - c.iat) > kMaxAssertionLifetimeSec) {
        throw Error(ErrorCode::AuthBadLifetime, "assertion: lifetime must be in (0, 60] seconds");
    }
    if (!c.res.empty() && !is_valid_workspace_id(c.res)) {
        throw Error(ErrorCode::InvalidArgument, "assertion: invalid workspace res claim");
    }
    nlohmann::json payload = {
        {"iss", c.iss},
        {"tid", c.tid},
        {"aud", c.aud},
        {"sub", c.sub},
        {"client_id", c.client_id},
        {"platform", c.platform},
        {"jti", c.jti},
        {"req", c.req},
        {"channel", c.channel},
        {"args_sha256", c.args_sha256},
        {"iat", c.iat},
        {"exp", c.exp},
    };
    if (!c.res.empty()) payload["res"] = c.res;
    if (!c.idp_iss.empty()) payload["idp_iss"] = c.idp_iss;
    if (!c.idp_sub.empty()) payload["idp_sub"] = c.idp_sub;
    return jws::encode_es256(
        kAssertionTyp, signer.kid(), payload,
        [&](std::string_view in) { return signer.sign_es256(in); });
}

AssertionVerifier::AssertionVerifier(TrustBundle pinned_bundle,
                                     std::shared_ptr<ITrustBundleVerifier> bundle_verifier,
                                     std::shared_ptr<IClock> clock)
    : bundle_(validate_pinned_trust_bundle(pinned_bundle)),
      bundle_verifier_(std::move(bundle_verifier)),
      clock_(clock ? std::move(clock) : make_system_clock()) {
    if (!bundle_verifier_) {
        throw Error(ErrorCode::InvalidArgument, "assertion verifier: trust bundle verifier required");
    }
    rebuild_cache_locked();
}

void AssertionVerifier::rebuild_cache_locked() {
    online_keys_ = build_online_key_cache(bundle_);
}

void AssertionVerifier::update_bundle(TrustBundle pinned_bundle) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    bundle_ = validate_pinned_trust_bundle(pinned_bundle, &bundle_);
    rebuild_cache_locked();
}

AssertionClaims AssertionVerifier::verify(std::string_view token,
                                             const AssertionVerifyContext& ctx) const {
    if (ctx.expected_outpost_id.empty() || ctx.expected_enrollment_gen == 0 ||
        ctx.expected_request_id.empty() || ctx.expected_args_sha256.empty() ||
        (ctx.expected_channel != "mcp" && ctx.expected_channel != "quack")) {
        throw Error(ErrorCode::InvalidArgument, "assertion: incomplete verification context");
    }

    int64_t now = clock_->now_s();
    std::string expected_issuer;
    std::string expected_tenant;
    jws::VerifiedToken verified;
    {
        std::shared_lock<std::shared_mutex> lk(mu_);
        if (bundle_.not_after <= 0 || now >= bundle_.not_after) {
            throw Error(ErrorCode::TrustExpired, "assertion: pinned trust bundle has expired");
        }
        expected_issuer = bundle_.issuer;
        expected_tenant = bundle_.tenant_id;
        verified = jws::verify_es256(
            token, kAssertionTyp,
            [&](std::string_view kid) -> std::optional<PKey> {
                auto it = online_keys_.find(kid);
                return it == online_keys_.end() ? std::nullopt : std::optional<PKey>(it->second);
            });
    }

    const auto& j = verified.claims;
    static const std::set<std::string_view> kKnownAssertionClaims = {
        "iss", "tid", "aud", "res", "sub", "idp_iss", "idp_sub", "client_id",
        "platform", "jti", "req", "channel", "args_sha256", "iat", "exp",
    };
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (!kKnownAssertionClaims.count(it.key()) && is_security_relevant_unknown_field(it.key())) {
            throw Error(ErrorCode::AuthInvalid,
                        "assertion: unsupported security-relevant claim " + it.key());
        }
    }
    auto get_s = [&](const char* k) -> std::string {
        auto it = j.find(k);
        return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string();
    };

    AssertionClaims c;
    c.iss = get_s("iss");
    c.tid = get_s("tid");
    c.aud = get_s("aud");
    c.res = get_s("res");
    c.sub = get_s("sub");
    c.idp_iss = get_s("idp_iss");
    c.idp_sub = get_s("idp_sub");
    c.client_id = get_s("client_id");
    c.platform = get_s("platform");
    c.jti = get_s("jti");
    c.req = get_s("req");
    c.channel = get_s("channel");
    c.args_sha256 = get_s("args_sha256");
    if (!read_checked_i64(j, "iat", c.iat) || !read_checked_i64(j, "exp", c.exp)) {
        throw Error(ErrorCode::AuthInvalid, "assertion: invalid iat/exp claim");
    }

    if (c.iss != expected_issuer) {
        throw Error(ErrorCode::AuthWrongIssuer, "assertion: issuer mismatch");
    }
    if (c.tid != expected_tenant) {
        throw Error(ErrorCode::AuthWrongTenant, "assertion: tenant mismatch");
    }
    std::string expected_aud = make_assertion_audience(ctx.expected_outpost_id, ctx.expected_enrollment_gen);
    if (c.aud != expected_aud) {
        throw Error(ErrorCode::AuthWrongAudience, "assertion: audience mismatch");
    }
    if (j.contains("res") && (!j["res"].is_string() || !is_valid_workspace_id(c.res))) {
        throw Error(ErrorCode::AuthInvalid, "assertion: invalid workspace res claim");
    }
    if (ctx.expected_res.empty()) {
        if (!c.res.empty()) {
            throw Error(ErrorCode::AuthWrongAudience,
                        "assertion: unexpected workspace res claim on non-workspace-bound verifier");
        }
    } else if (!ct_equals(c.res, ctx.expected_res)) {
        throw Error(ErrorCode::AuthWrongAudience, "assertion: workspace res mismatch");
    }
    if (c.sub.empty()) {
        throw Error(ErrorCode::AuthMissingSub, "assertion: missing subject");
    }
    if (c.jti.empty()) {
        throw Error(ErrorCode::AuthMissingJti, "assertion: missing jti");
    }
    if (c.req != ctx.expected_request_id) {
        throw Error(ErrorCode::AuthInvalid, "assertion: request id mismatch");
    }
    if (c.channel != ctx.expected_channel) {
        throw Error(ErrorCode::AuthChannelMismatch, "assertion: channel mismatch");
    }
    if (c.iat <= 0 || c.exp <= c.iat || (c.exp - c.iat) > kMaxAssertionLifetimeSec) {
        throw Error(ErrorCode::AuthBadLifetime, "assertion: lifetime exceeds 60s maximum");
    }

    int64_t offset = c.iat - now;
    if (c.iat > now + kAssertionFutureLeewaySec) {
        throw ClockSkewError(
            offset,
            "assertion: " + format_clock_skew_guidance(offset, kAssertionFutureLeewaySec));
    }
    if (c.exp <= now - kAssertionExpiryLeewaySec) {
        int64_t late_s = now - c.exp;
        throw ExpiredError(
            late_s, offset,
            "assertion: expired " + std::to_string(late_s) + "s ago. " +
                format_clock_skew_guidance(offset, kAssertionExpiryLeewaySec));
    }

    if (!ct_equals(c.args_sha256, ctx.expected_args_sha256)) {
        throw Error(ErrorCode::AuthArgsMismatch, "assertion: args_sha256 mismatch");
    }
    return c;
}

}  // namespace datazoo::link::core
