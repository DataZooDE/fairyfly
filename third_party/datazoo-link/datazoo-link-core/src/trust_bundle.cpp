#include "datazoo/link/core/trust_bundle.hpp"

#include <algorithm>
#include <limits>
#include <set>

#include "datazoo/link/core/canonical_json.hpp"
#include "datazoo/link/core/errors.hpp"
#include "datazoo/link/core/jws.hpp"

namespace datazoo::link::core {

namespace {

bool is_revoked(const std::vector<std::string>& revoked_kids, std::string_view kid) {
    return std::find(revoked_kids.begin(), revoked_kids.end(), kid) != revoked_kids.end();
}

void reject_unknown_security_claims(const nlohmann::json& claims,
                                    const std::set<std::string_view>& known_claims) {
    for (auto it = claims.begin(); it != claims.end(); ++it) {
        if (!known_claims.count(it.key()) && is_security_relevant_unknown_field(it.key())) {
            throw Error(ErrorCode::TrustInvalid,
                        "trust bundle: unsupported security-relevant claim " + it.key());
        }
    }
}

TrustBundle parse_bundle_claims(const nlohmann::json& c,
                                const std::vector<std::string>& prior_revoked,
                                int64_t now_s) {
    static const std::set<std::string_view> kKnownClaims = {
        "iss", "tid", "bundle_version", "iat", "not_after", "keys", "root_keys", "revoked_kids",
    };
    reject_unknown_security_claims(c, kKnownClaims);

    auto get_str = [&](const char* k) -> std::string {
        auto it = c.find(k);
        return (it != c.end() && it->is_string()) ? it->get<std::string>() : std::string();
    };
    auto get_u64 = [&](const char* k) -> uint64_t {
        auto it = c.find(k);
        if (it == c.end() || !it->is_number_integer()) return 0;
        if (it->is_number_unsigned()) return it->get<uint64_t>();
        int64_t v = it->get<int64_t>();
        return v > 0 ? static_cast<uint64_t>(v) : 0;
    };

    TrustBundle next;
    next.issuer = get_str("iss");
    next.tenant_id = get_str("tid");
    next.bundle_version = get_u64("bundle_version");
    if (!read_checked_i64(c, "iat", next.issued_at) ||
        !read_checked_i64(c, "not_after", next.not_after)) {
        throw Error(ErrorCode::TrustInvalid, "trust bundle: invalid timestamp claim");
    }
    if (next.issued_at <= 0) {
        throw Error(ErrorCode::TrustInvalid, "trust bundle: invalid issued_at timestamp");
    }
    if (next.issued_at > now_s + kTrustBundleFutureLeewaySec) {
        throw Error(ErrorCode::TrustInvalid,
                    "trust bundle: " + format_clock_skew_guidance(next.issued_at - now_s,
                                                                  kTrustBundleFutureLeewaySec));
    }
    if (next.not_after <= now_s || next.not_after <= next.issued_at) {
        throw Error(ErrorCode::TrustExpired,
                    "trust bundle: expired or invalid not_after. Check your system clock (NTP sync) "
                    "or re-pair this device to obtain a current trust bundle.");
    }

    // Preserve previously revoked kids monotonically; fail closed on malformed entries.
    std::set<std::string> revoked_set(prior_revoked.begin(), prior_revoked.end());
    if (auto it = c.find("revoked_kids"); it != c.end()) {
        if (!it->is_array()) {
            throw Error(ErrorCode::TrustInvalid, "trust bundle: revoked_kids must be an array");
        }
        for (const auto& rk : *it) {
            if (!rk.is_string() || rk.get_ref<const std::string&>().empty()) {
                throw Error(ErrorCode::TrustInvalid,
                            "trust bundle: revoked_kids entries must be non-empty strings");
            }
            revoked_set.insert(rk.get<std::string>());
        }
    }
    next.revoked_kids.assign(revoked_set.begin(), revoked_set.end());

    auto root_it = c.find("root_keys");
    if (root_it == c.end() || !root_it->is_array() || root_it->empty()) {
        throw Error(ErrorCode::TrustInvalid,
                    "trust bundle: missing or empty root_keys array (offline trust root required)");
    }
    for (const auto& jk : *root_it) {
        next.root_keys.push_back(Jwk::from_json(jk));
    }

    auto keys_it = c.find("keys");
    if (keys_it == c.end() || !keys_it->is_array()) {
        throw Error(ErrorCode::TrustEmptyKeys, "trust bundle: missing keys array");
    }
    for (const auto& jk : *keys_it) {
        next.keys.push_back(Jwk::from_json(jk));
    }
    return next;
}

}  // namespace

std::string format_clock_skew_guidance(int64_t offset_s, int64_t tolerance_s) {
    if (offset_s > 0) {
        return "your system clock appears to be " + std::to_string(offset_s) +
               "s behind the gateway (allowed skew: " + std::to_string(tolerance_s) +
               "s). Sync your system clock (NTP) and try again.";
    }
    return "your system clock appears to be " + std::to_string(-offset_s) +
           "s ahead of the gateway (allowed skew: " + std::to_string(tolerance_s) +
           "s). Sync your system clock (NTP) and try again.";
}

bool pin_set_contains_ct(const std::set<std::string>& pins, std::string_view candidate) noexcept {
    bool found = false;
    for (const auto& pin : pins) {
        if (!pin.empty() && ct_equals(pin, candidate)) {
            found = true;
        }
    }
    return found;
}

TrustBundle validate_pinned_trust_bundle(const TrustBundle& candidate,
                                         const TrustBundle* previous) {
    if (candidate.issuer.empty() || candidate.tenant_id.empty()) {
        throw Error(ErrorCode::TrustInvalid, "trust bundle: missing issuer or tenant_id");
    }
    if (candidate.bundle_version == 0) {
        throw Error(ErrorCode::TrustInvalid, "trust bundle: bundle_version must be > 0");
    }
    if (candidate.not_after <= 0) {
        throw Error(ErrorCode::TrustInvalid, "trust bundle: not_after must be > 0");
    }
    if (previous) {
        if (candidate.issuer != previous->issuer) {
            throw Error(ErrorCode::TrustIssuerMismatch, "trust bundle: issuer mismatch");
        }
        if (candidate.tenant_id != previous->tenant_id) {
            throw Error(ErrorCode::TrustTenantMismatch, "trust bundle: tenant mismatch");
        }
        if (candidate.bundle_version <= previous->bundle_version) {
            throw Error(ErrorCode::TrustRollback,
                        "trust bundle: rollback rejected (version must strictly increase)");
        }
    }

    std::set<std::string> revoked_set;
    for (const auto& rk : candidate.revoked_kids) {
        if (rk.empty()) {
            throw Error(ErrorCode::TrustInvalid, "trust bundle: empty entry in revoked_kids");
        }
        revoked_set.insert(rk);
    }
    if (previous) {
        for (const auto& old_rk : previous->revoked_kids) {
            if (!revoked_set.count(old_rk)) {
                throw Error(ErrorCode::TrustRollback,
                            "trust bundle: revoked_kids must be monotonic (cannot unrevoke key)");
            }
        }
    }

    TrustBundle out;
    out.issuer = candidate.issuer;
    out.tenant_id = candidate.tenant_id;
    out.bundle_version = candidate.bundle_version;
    out.issued_at = candidate.issued_at;
    out.not_after = candidate.not_after;
    out.revoked_kids.assign(revoked_set.begin(), revoked_set.end());

    // Normalize and deduplicate offline root keys.
    std::set<std::string> seen_root_kids;
    size_t active_root_keys = 0;
    for (const auto& jwk : candidate.root_keys) {
        PKey p = jwk.ec();
        Jwk normalized = jwk_from_ec(p);
        if (seen_root_kids.insert(normalized.kid).second) {
            if (!revoked_set.count(normalized.kid)) {
                ++active_root_keys;
            }
            out.root_keys.push_back(std::move(normalized));
        }
    }
    if (!candidate.root_keys.empty() && active_root_keys == 0) {
        throw Error(ErrorCode::TrustEmptyKeys,
                    "trust bundle: no non-revoked active offline root P-256 keys remain");
    }
    if (previous && !previous->root_keys.empty() && out.root_keys.empty()) {
        throw Error(ErrorCode::TrustInvalid,
                    "trust bundle: rotation cannot strip offline root_keys");
    }

    // Normalize and deduplicate online assertion/approval keys; enforce strict separation
    // from offline root_keys!
    std::set<std::string> seen_kids;
    size_t active_keys = 0;
    for (const auto& jwk : candidate.keys) {
        PKey p = jwk.ec();
        Jwk normalized = jwk_from_ec(p);
        if (seen_root_kids.count(normalized.kid)) {
            throw Error(ErrorCode::TrustInvalid,
                        "trust bundle: offline root key must not be used as an online assertion key");
        }
        if (seen_kids.insert(normalized.kid).second) {
            if (!revoked_set.count(normalized.kid)) {
                ++active_keys;
            }
            out.keys.push_back(std::move(normalized));
        }
    }
    if (active_keys == 0) {
        throw Error(ErrorCode::TrustEmptyKeys, "trust bundle: no non-revoked active P-256 keys remain");
    }
    return out;
}

namespace {

class DefaultTrustBundleVerifier final : public ITrustBundleVerifier {
public:
    std::optional<PKey> find_root_key(const TrustBundle& pinned,
                                      std::string_view kid) const override {
        if (kid.empty() || is_revoked(pinned.revoked_kids, kid)) {
            return std::nullopt;
        }
        for (const auto& jwk : pinned.root_keys) {
            try {
                PKey p = jwk.ec();
                if (thumbprint(p) == kid) {
                    return p;
                }
            } catch (const Error&) {
                continue;
            }
        }
        return std::nullopt;
    }

    std::optional<PKey> find_key(const TrustBundle& pinned, std::string_view kid) const override {
        if (kid.empty() || is_revoked(pinned.revoked_kids, kid)) {
            return std::nullopt;
        }
        // Key separation: offline root keys are NEVER accepted as online assertion keys.
        for (const auto& rk : pinned.root_keys) {
            try {
                if (thumbprint(rk.ec()) == kid) {
                    return std::nullopt;
                }
            } catch (const Error&) {
                continue;
            }
        }
        for (const auto& jwk : pinned.keys) {
            try {
                PKey p = jwk.ec();
                if (thumbprint(p) == kid) {
                    return p;
                }
            } catch (const Error&) {
                continue;
            }
        }
        return std::nullopt;
    }

    TrustBundle verify_bootstrap(
        std::string_view bundle_jwt,
        std::string_view expected_issuer,
        std::string_view expected_tenant_id,
        const std::set<std::string>& pinned_root_thumbprints,
        int64_t now_s) const override {
        if (expected_issuer.empty() || expected_tenant_id.empty()) {
            throw Error(ErrorCode::TrustInvalid,
                        "trust bundle: expected issuer and tenant_id are required");
        }
        if (pinned_root_thumbprints.empty()) {
            throw Error(ErrorCode::TrustInvalid,
                        "trust bundle: cannot verify bootstrap trust bundle without an independently "
                        "authenticated root pin");
        }

        // Strict JWS header parse (rejects duplicate keys, oversized input, deep nesting).
        auto tok = jws::parse(bundle_jwt);
        if (tok.str("alg") != "ES256") {
            throw Error(ErrorCode::JwsBadAlg, "trust bundle: must use ES256");
        }
        if (tok.str("typ") != kTrustBundleTyp) {
            throw Error(ErrorCode::JwsBadTyp, "trust bundle: must have typ datazoo-link-trust+jwt");
        }
        const std::string header_kid = tok.str("kid");
        if (header_kid.empty() || !pin_set_contains_ct(pinned_root_thumbprints, header_kid)) {
            throw Error(ErrorCode::JwsUnknownKid,
                        "The gateway's security root does not match the trusted pin. "
                        "Pairing was stopped to protect your connection.");
        }

        // Parse payload strictly ONLY to extract root_keys candidates; signature verification
        // still strictly requires the matching key's recomputed RFC 7638 thumbprint to match
        // our independently pinned root thumbprint AND not be revoked!
        auto pre_claims = parse_strict_json(tok.payload, kMaxJsonNestingDepth);
        if (!pre_claims.has_value() || !pre_claims->is_object()) {
            throw Error(ErrorCode::JwsMalformed,
                        "trust bundle: payload must be a valid duplicate-free JSON object");
        }
        auto root_it = pre_claims->find("root_keys");
        if (root_it == pre_claims->end() || !root_it->is_array() || root_it->empty()) {
            throw Error(ErrorCode::TrustInvalid,
                        "trust bundle: missing or empty root_keys array (self-signed bundles rejected)");
        }
        std::vector<Jwk> root_candidates;
        for (const auto& jk : *root_it) {
            root_candidates.push_back(Jwk::from_json(jk));
        }

        std::set<std::string> revoked_in_bundle;
        if (auto rev_it = pre_claims->find("revoked_kids"); rev_it != pre_claims->end()) {
            if (!rev_it->is_array()) {
                throw Error(ErrorCode::TrustInvalid, "trust bundle: revoked_kids must be an array");
            }
            for (const auto& rk : *rev_it) {
                if (!rk.is_string() || rk.get_ref<const std::string&>().empty()) {
                    throw Error(ErrorCode::TrustInvalid,
                                "trust bundle: invalid revoked_kids entry");
                }
                revoked_in_bundle.insert(rk.get<std::string>());
            }
        }

        auto verified = jws::verify_es256(
            bundle_jwt, kTrustBundleTyp,
            [&](std::string_view kid) -> std::optional<PKey> {
                if (kid.empty() || !pin_set_contains_ct(pinned_root_thumbprints, kid)) {
                    return std::nullopt;
                }
                if (revoked_in_bundle.count(std::string(kid)) > 0) {
                    return std::nullopt;
                }
                for (const auto& jwk : root_candidates) {
                    try {
                        PKey p = jwk.ec();
                        if (ct_equals(thumbprint(p), kid)) {
                            return p;
                        }
                    } catch (const Error&) {
                        continue;
                    }
                }
                return std::nullopt;
            });

        TrustBundle next = parse_bundle_claims(verified.claims, {}, now_s);
        if (!ct_equals(next.issuer, expected_issuer)) {
            throw Error(ErrorCode::TrustIssuerMismatch,
                        "trust bundle: issuer does not match gateway_origin");
        }
        if (next.tenant_id != expected_tenant_id) {
            throw Error(ErrorCode::TrustTenantMismatch, "trust bundle: tenant_id mismatch");
        }
        return validate_pinned_trust_bundle(next);
    }

    TrustBundle verify_rotation(std::string_view bundle_jwt,
                                const TrustBundle& current_pinned,
                                int64_t now_s) const override {
        if (current_pinned.issuer.empty() || current_pinned.tenant_id.empty()) {
            throw Error(ErrorCode::TrustInvalid,
                        "trust bundle: current pinned state missing issuer/tenant");
        }
        if (current_pinned.root_keys.empty()) {
            throw Error(ErrorCode::TrustInvalid,
                        "trust bundle: current pinned state has no offline root_keys; "
                        "online assertion keys cannot rotate trust bundles");
        }
        // Only an already-pinned non-revoked OFFLINE ROOT key may sign trust-bundle rotations.
        auto verified = jws::verify_es256(
            bundle_jwt, kTrustBundleTyp,
            [&](std::string_view kid) { return find_root_key(current_pinned, kid); });

        TrustBundle next = parse_bundle_claims(verified.claims, current_pinned.revoked_kids, now_s);
        return validate_pinned_trust_bundle(next, &current_pinned);
    }
};

}  // namespace

std::map<std::string, PKey, std::less<>> build_online_key_cache(const TrustBundle& bundle) {
    std::map<std::string, PKey, std::less<>> out;
    std::set<std::string> revoked(bundle.revoked_kids.begin(), bundle.revoked_kids.end());
    std::set<std::string> root_kids;
    for (const auto& rk : bundle.root_keys) {
        root_kids.insert(thumbprint(rk.ec()));
    }
    for (const auto& jwk : bundle.keys) {
        PKey p = jwk.ec();
        std::string tp = thumbprint(p);
        if (!revoked.count(tp) && !root_kids.count(tp)) {
            out.emplace(std::move(tp), std::move(p));
        }
    }
    return out;
}

std::unique_ptr<ITrustBundleVerifier> make_trust_bundle_verifier() {
    return std::make_unique<DefaultTrustBundleVerifier>();
}

std::string sign_trust_bundle(ISigner& root_signer, const TrustBundle& bundle) {
    if (bundle.root_keys.empty()) {
        throw Error(ErrorCode::TrustInvalid,
                    "trust bundle: root_keys must not be empty when signing trust bundle");
    }
    nlohmann::json root_keys_json = nlohmann::json::array();
    std::set<std::string> root_kids;
    for (const auto& k : bundle.root_keys) {
        Jwk normalized = jwk_from_ec(k.ec());
        root_kids.insert(normalized.kid);
        root_keys_json.push_back(normalized.to_json());
    }
    if (!root_kids.count(root_signer.kid())) {
        throw Error(ErrorCode::TrustInvalid,
                    "trust bundle: signer kid must belong to bundle.root_keys (offline trust root)");
    }
    nlohmann::json keys_json = nlohmann::json::array();
    for (const auto& k : bundle.keys) {
        Jwk normalized = jwk_from_ec(k.ec());
        if (root_kids.count(normalized.kid)) {
            throw Error(ErrorCode::TrustInvalid,
                        "trust bundle: offline root key must not appear in online keys");
        }
        keys_json.push_back(normalized.to_json());
    }
    nlohmann::json claims = {
        {"iss", bundle.issuer},
        {"tid", bundle.tenant_id},
        {"bundle_version", bundle.bundle_version},
        {"iat", bundle.issued_at},
        {"not_after", bundle.not_after},
        {"root_keys", root_keys_json},
        {"keys", keys_json},
        {"revoked_kids", bundle.revoked_kids},
    };
    return jws::encode_es256(
        kTrustBundleTyp, root_signer.kid(), claims,
        [&](std::string_view in) { return root_signer.sign_es256(in); });
}

}  // namespace datazoo::link::core
