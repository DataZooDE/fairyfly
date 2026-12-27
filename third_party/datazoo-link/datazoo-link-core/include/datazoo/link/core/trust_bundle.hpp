#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "datazoo/link/core/crypto.hpp"
#include "datazoo/link/core/signer.hpp"

namespace datazoo::link::core {

inline constexpr std::string_view kTrustBundleTyp = "datazoo-link-trust+jwt";
inline constexpr std::string_view kEnrollmentTyp = "datazoo-link-enroll+jwt";
inline constexpr int64_t kTrustBundleFutureLeewaySec = 30;
inline constexpr int64_t kMaxEnrollmentJwtLifetimeSec = 300;
inline constexpr int64_t kEnrollmentFutureLeewaySec = 30;
inline constexpr int64_t kEnrollmentExpiryLeewaySec = 15;

// Signed trust state for a tenant/gateway pairing.
//
// KEY SEPARATION INVARIANT (S1):
//   - `root_keys` are OFFLINE trust root public keys. ONLY these keys may sign
//     `datazoo-link-trust+jwt` bootstrap bundles and rotations. They MUST NEVER sign
//     online assertions (`datazoo-link+jwt`) or approvals (`datazoo-link-approval+jwt`).
//   - `keys` are ONLINE assertion/approval signing keys. They MUST NEVER overlap
//     with `root_keys` and are REJECTED if used to sign trust bundle rotations.
//
// ROOT-LOSS / STALE-INSTALL RECOVERY:
//   - See docs/trust_root_recovery.md. If an offline root key is lost or a node
//     is stale past `not_after`, do NOT weaken verification or accept self-signed
//     bundles. Rotate online keys with the surviving backup root key, or re-pair
//     out-of-band using a fresh `epl-pair://v2` link/QR carrying the new root
//     thumbprint and a 128-bit single-use secret (bumping `enrollment_gen`).
struct TrustBundle {
    std::string issuer;
    std::string tenant_id;
    uint64_t bundle_version = 0;  // Strictly monotonic; rollback rejected
    int64_t issued_at = 0;
    int64_t not_after = 0;
    std::vector<Jwk> root_keys;            // Offline trust root keys (rotations ONLY)
    std::vector<Jwk> keys;                 // Online assertion/approval keys (NEVER rotations)
    std::vector<std::string> revoked_kids; // Revoked key thumbprints (monotonic)
};

// Strictly validates a pinned TrustBundle (non-empty issuer/tenant, bundle_version > 0,
// not_after > 0, >= 1 valid non-revoked P-256 online key, valid non-overlapping root_keys
// when present). If `previous` is provided, also enforces matching issuer/tenant, strictly
// increasing bundle_version, monotonic revoked_kids, and preserves non-empty root_keys.
TrustBundle validate_pinned_trust_bundle(const TrustBundle& candidate,
                                         const TrustBundle* previous = nullptr);

// Formats a plain-language clock-skew guidance message without widening validity windows.
std::string format_clock_skew_guidance(int64_t offset_s, int64_t tolerance_s);

// Constant-time membership check against a set of non-empty root key thumbprints.
bool pin_set_contains_ct(const std::set<std::string>& pins, std::string_view candidate) noexcept;

class ITrustBundleVerifier {
public:
    virtual ~ITrustBundleVerifier() = default;

    // Verifies an INITIAL bootstrap datazoo-link-trust+jwt strictly against an independently
    // authenticated set of pinned offline root key thumbprints (compiled-in SaaS pin
    // or out-of-band QR/pairing string pin). NEVER self-verifies against `keys`.
    virtual TrustBundle verify_bootstrap(
        std::string_view bundle_jwt,
        std::string_view expected_issuer,
        std::string_view expected_tenant_id,
        const std::set<std::string>& pinned_root_thumbprints,
        int64_t now_s) const = 0;

    // Verifies a signed datazoo-link-trust+jwt update using an ALREADY-PINNED non-revoked
    // OFFLINE ROOT key (`current_pinned.root_keys`). Online assertion keys in
    // `current_pinned.keys` are REJECTED if attempting to rotate the trust bundle.
    virtual TrustBundle verify_rotation(std::string_view bundle_jwt,
                                        const TrustBundle& current_pinned,
                                        int64_t now_s) const = 0;

    // Looks up a pinned ONLINE assertion/approval signing key by kid.
    // Returns nullopt if unknown, revoked, or belonging to `pinned.root_keys`.
    virtual std::optional<PKey> find_key(const TrustBundle& pinned,
                                         std::string_view kid) const = 0;

    // Looks up a pinned OFFLINE ROOT signing key by kid.
    // Returns nullopt if unknown or revoked.
    virtual std::optional<PKey> find_root_key(const TrustBundle& pinned,
                                              std::string_view kid) const = 0;
};

// Builds the cached kid -> PKey map for ONLINE assertion/approval/confirm signing keys,
// excluding revoked kids and all offline trust root keys.
std::map<std::string, PKey, std::less<>> build_online_key_cache(const TrustBundle& bundle);

// Creates the default strict datazoo-link-trust+jwt verifier.
std::unique_ptr<ITrustBundleVerifier> make_trust_bundle_verifier();

// Signs a TrustBundle into an datazoo-link-trust+jwt compact JWS (ES256).
// `root_signer` MUST be the offline trust root signer (separate from `bundle.keys`).
// Recomputes RFC 7638 thumbprints for all root_keys and online keys before encoding.
std::string sign_trust_bundle(ISigner& root_signer, const TrustBundle& bundle);

}  // namespace datazoo::link::core
