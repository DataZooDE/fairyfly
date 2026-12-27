// Persisted enrolment of this desktop. The device private key is protected at rest with DPAPI on Windows.
#pragma once
#include <optional>
#include <string>
#include <vector>

#include "crypto.hpp"

namespace ffy::link {

// S6a: out-of-band trust anchor for verifying /pair/collect and /enrol responses against a TLS-intercepting proxy.
struct TrustConfig {
    std::vector<Jwk> root_keys;         // pinned EC P-256 public root keys
    std::vector<std::string> root_pins; // pinned RFC 7638 thumbprints (base64url SHA-256)
    bool require_pin = false;           // fail closed if attestation is missing or unsigned
    bool allow_unpinned = false;        // explicit local-dev opt-in only (never enabled for hosted SaaS)
    bool empty() const { return root_keys.empty() && root_pins.empty() && !require_pin; }
};

// Loads trust pins from FFY_TRUST_ROOT_KEYS (JSON array of JWKs) / FFY_TRUST_ROOT_PINS (CSV thumbprints),
// plus compiled-in SaaS root pins when base_url matches a hosted SaaS origin.
TrustConfig default_trust_config(const std::string& base_url = {});

// Verifies a signed bootstrap attestation JWS ("ffl-pair+jwt" or "ffl-enrol+jwt") and checks desktop_key_thumbprint.
// When trust is empty and attestation is absent, returns nullopt (legacy unpinned dev compatibility).
// When trust is non-empty, missing/untrusted/invalid attestation throws ffy::Error.
std::optional<nlohmann::json> verify_bootstrap_attestation(const std::string& attestation,
                                                           const std::string& expected_typ,
                                                           const std::string& expected_desktop_tp,
                                                           const TrustConfig& trust);

struct State {
    std::string link_url, device_id, issuer, tenant, email, tenant_name;
    std::string provider, idp_directory;  // who signed the approving person in (shown before saving, not used afterwards)
    bool email_verified = false;
    std::vector<Jwk> gateway_keys;  // pinned at enrolment
    PKey key;                       // device private key
};

std::string default_state_path();
void save_state(const State& s, const std::string& path);
State load_state(const std::string& path);  // throws ffy::Error

// OS-level protection of the key blob (DPAPI on Windows; identity elsewhere - the file is chmod 0600).
std::string protect(const std::string& plain);
std::string unprotect(const std::string& blob);

}  // namespace ffy::link
