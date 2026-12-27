#include "link_state.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#include <wincrypt.h>
#else
#include <sys/stat.h>
#endif

#include "jws.hpp"
#include "util.hpp"

namespace ffy::link {

namespace {
// Compiled-in hosted SaaS offline trust root thumbprints (populated during production root key ceremony).
constexpr const char* kCompiledSaasRootPins[] = {nullptr};

bool is_hosted_saas_url(const std::string& base_url) {
    if (base_url.empty()) return false;
    try {
        auto u = parse_url(base_url);
        std::string h = lower(u.host);
        while (!h.empty() && h.back() == '.') h.pop_back();  // defeat trailing-dot bypass (e.g. fairyfly.io.)
        return h == "app.fairyfly.io" || h == "app.fairyfly.de" || h == "app.fairyfly.app" ||
               h == "fairyfly.io" || h == "fairyfly.de" || h == "fairyfly.app" ||
               (h.size() > 12 && h.compare(h.size() - 12, 12, ".fairyfly.io") == 0) ||
               (h.size() > 12 && h.compare(h.size() - 12, 12, ".fairyfly.de") == 0) ||
               (h.size() > 13 && h.compare(h.size() - 13, 13, ".fairyfly.app") == 0);
    } catch (const Error&) {
        return false;
    }
}

bool is_loopback_url(const std::string& base_url) {
    if (base_url.empty()) return false;
    try {
        auto u = parse_url(base_url);
        return u.host == "127.0.0.1" || iequals(u.host, "localhost") || u.host == "[::1]";
    } catch (const Error&) {
        return false;
    }
}

bool ct_equal_str(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    unsigned char d = 0;
    for (size_t i = 0; i < a.size(); i++) d |= static_cast<unsigned char>(a[i] ^ b[i]);
    return d == 0;
}
}  // namespace

TrustConfig default_trust_config(const std::string& base_url) {
    TrustConfig tc;
    if (auto raw_keys = env_or("FFY_TRUST_ROOT_KEYS"); !raw_keys.empty()) {
        auto j = jws::parse_strict(raw_keys);
        if (!j.is_array()) throw Error("FFY_TRUST_ROOT_KEYS must be a JSON array of JWKs");
        for (const auto& k : j) tc.root_keys.push_back(Jwk::from_json(k));
        if (!tc.root_keys.empty()) tc.require_pin = true;
    }
    for (const auto& p : split_csv(env_or("FFY_TRUST_ROOT_PINS"))) {
        auto t = trim(p);
        if (!t.empty()) {
            tc.root_pins.push_back(t);
            tc.require_pin = true;
        }
    }
    if (is_hosted_saas_url(base_url)) {
        for (size_t i = 0; kCompiledSaasRootPins[i] != nullptr; i++) {
            tc.root_pins.emplace_back(kCompiledSaasRootPins[i]);
        }
        // Always fail closed for hosted SaaS origins even before compiled-in pins are populated.
        tc.require_pin = true;
    } else if (!base_url.empty() && !is_loopback_url(base_url)) {
        // Non-loopback origins fail closed unless explicitly pinned or dev opt-in is set.
        if (env_or("FFY_ALLOW_UNPINNED_DEV") == "1") tc.allow_unpinned = true;
        else if (tc.root_keys.empty() && tc.root_pins.empty()) tc.require_pin = true;
    } else if (tc.root_keys.empty() && tc.root_pins.empty()) {
        tc.allow_unpinned = true;
    }
    return tc;
}

std::optional<nlohmann::json> verify_bootstrap_attestation(const std::string& attestation,
                                                           const std::string& expected_typ,
                                                           const std::string& expected_desktop_tp,
                                                           const TrustConfig& trust) {
    const bool pinned = trust.require_pin || !trust.root_keys.empty() || !trust.root_pins.empty();
    if (attestation.empty()) {
        if (pinned || !trust.allow_unpinned)
            throw Error("bootstrap response is missing the required gateway attestation (possible TLS-intercepting proxy or missing --trust-root-pin)");
        return std::nullopt;
    }
    jws::Token t = jws::parse(attestation);
    if (t.str("alg") != "ES256" || t.str("typ") != expected_typ)
        throw Error("bootstrap attestation: invalid header");
    const std::string kid = t.str("kid");
    if (kid.empty()) throw Error("bootstrap attestation: missing kid");
    nlohmann::json claims = jws::parse_strict(t.payload);
    if (!claims.is_object()) throw Error("bootstrap attestation: malformed claims");

    // Collect candidate verification keys strictly from trusted pins when configured.
    std::optional<PKey> verify_key;
    for (const auto& k : trust.root_keys) {
        PKey ec = k.ec();
        if (thumbprint(ec) == kid) {
            verify_key = ec;
            break;
        }
    }
    auto check_candidate_against_pins = [&](const nlohmann::json& jwk_json) {
        if (!jwk_json.is_object()) return;
        try {
            PKey ec = Jwk::from_json(jwk_json).ec();
            const std::string tp = thumbprint(ec);
            if (tp != kid) return;
            if (pinned || !trust.allow_unpinned) {
                for (const auto& pin : trust.root_pins) {
                    if (ct_equal_str(tp, pin)) {
                        verify_key = ec;
                        return;
                    }
                }
            } else {
                verify_key = ec;
            }
        } catch (const Error&) {}
    };
    if (!verify_key && ((trust.allow_unpinned && !pinned) || !trust.root_pins.empty())) {
        if (claims.contains("root_key")) check_candidate_against_pins(claims["root_key"]);
        if (!verify_key && claims.contains("gateway_keys") && claims["gateway_keys"].is_array()) {
            for (const auto& gk : claims["gateway_keys"]) {
                check_candidate_against_pins(gk);
                if (verify_key) break;
            }
        }
    }
    if (!verify_key) {
        if (pinned || !trust.allow_unpinned)
            throw Error("bootstrap attestation signed by untrusted gateway key (possible TLS-intercepting proxy or wrong trust root pin)");
        throw Error("bootstrap attestation: signing key not found");
    }
    if (!es256_verify(*verify_key, t.input, t.sig))
        throw Error("bootstrap attestation: invalid signature");

    const std::string got_tp = claims.value("desktop_key_thumbprint", std::string());
    if (got_tp.empty() || !ct_equal_str(got_tp, expected_desktop_tp))
        throw Error("bootstrap attestation: desktop key thumbprint mismatch (possible key swap during pairing)");

    // Freshness check (reject stale replays and far-future iat with actionable clock-skew guidance).
    const int64_t iat = claims.contains("iat") && claims["iat"].is_number_integer() ? claims["iat"].get<int64_t>() : int64_t(0);
    const int64_t now = now_unix();
    if (iat <= 0) throw Error("bootstrap attestation: missing iat");
    if (iat > now + 90 || iat < now - 600) {
        const int64_t off = iat - now;
        const int64_t d = off < 0 ? -off : off;
        throw Error("bootstrap attestation: desktop clock is " + std::to_string(d) + " s " +
                    (off < 0 ? "ahead of" : "behind") + " the gateway's; sync the system clock and try again");
    }
    if (claims.contains("exp")) {
        if (!claims["exp"].is_number_integer()) throw Error("bootstrap attestation: invalid exp");
        const int64_t exp = claims["exp"].get<int64_t>();
        if (exp <= 0 || exp < iat) throw Error("bootstrap attestation: invalid exp");
        if (exp < now - 30) throw Error("bootstrap attestation: expired");
    }

    // Validate link_url and gateway_keys for pairing/enrolment attestations (ffl-start+jwt omits them).
    if (expected_typ != "ffl-start+jwt") {
        const std::string link_url = claims.value("link_url", std::string());
        if (link_url.empty()) throw Error("bootstrap attestation: missing link_url");
        try {
            Url u = parse_url(link_url);
            const bool is_loopback = u.host == "127.0.0.1" || iequals(u.host, "localhost") || u.host == "[::1]";
            if (u.scheme != "wss" && !(u.scheme == "ws" && is_loopback))
                throw Error("bootstrap attestation: insecure link_url scheme");
        } catch (const Error&) {
            throw Error("bootstrap attestation: invalid or insecure link_url");
        }

        // Validate non-empty gateway_keys and enforce disjointness from separate offline root_key.
        if (!claims.contains("gateway_keys") || !claims["gateway_keys"].is_array() || claims["gateway_keys"].empty())
            throw Error("bootstrap attestation: missing gateway_keys");
        std::string sep_root_tp;
        if (claims.contains("root_key") && claims["root_key"].is_object()) {
            try { sep_root_tp = thumbprint(Jwk::from_json(claims["root_key"]).ec()); } catch (const Error&) {
                throw Error("bootstrap attestation: invalid root_key");
            }
        }
        for (const auto& gk : claims["gateway_keys"]) {
            if (!gk.is_object()) throw Error("bootstrap attestation: invalid gateway_key entry");
            const std::string gtp = thumbprint(Jwk::from_json(gk).ec());
            if (!sep_root_tp.empty() && ct_equal_str(gtp, sep_root_tp))
                throw Error("bootstrap attestation: offline root key must not be used as online gateway key");
        }
    }
    return claims;
}

namespace fs = std::filesystem;

std::string default_state_path() {
#ifdef _WIN32
    std::string base = env_or("APPDATA", ".");
#else
    std::string base = env_or("XDG_CONFIG_HOME");
    if (base.empty()) base = env_or("HOME", ".") + "/.config";
#endif
    return (fs::path(base) / "fairyfly-link" / "state.json").string();
}

#ifdef _WIN32
std::string protect(const std::string& plain) {
    DATA_BLOB in{DWORD(plain.size()), reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()))}, out{};
    if (!CryptProtectData(&in, L"fairyfly-link", nullptr, nullptr, nullptr, 0, &out)) throw Error("DPAPI protect failed");
    std::string r(reinterpret_cast<char*>(out.pbData), out.cbData);
    LocalFree(out.pbData);
    return r;
}
std::string unprotect(const std::string& blob) {
    DATA_BLOB in{DWORD(blob.size()), reinterpret_cast<BYTE*>(const_cast<char*>(blob.data()))}, out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, 0, &out)) throw Error("DPAPI unprotect failed (different Windows user?)");
    std::string r(reinterpret_cast<char*>(out.pbData), out.cbData);
    LocalFree(out.pbData);
    return r;
}
#else
std::string protect(const std::string& plain) { return plain; }
std::string unprotect(const std::string& blob) { return blob; }
#endif

void save_state(const State& s, const std::string& path) {
    if (!s.key) throw Error("no device key");
    nlohmann::json j = {{"link_url", s.link_url}, {"device_id", s.device_id}, {"issuer", s.issuer}, {"tenant", s.tenant}, {"email", s.email}, {"tenant_name", s.tenant_name},
                        {"key_blob", b64std_encode(protect(ec_private_pem(s.key)))}};
    j["gateway_keys"] = nlohmann::json::array();
    for (auto& k : s.gateway_keys) j["gateway_keys"].push_back(k.to_json());
    fs::create_directories(fs::path(path).parent_path());
    {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        if (!f) throw Error("cannot write " + path);
        f << j.dump(2);
    }
#ifndef _WIN32
    ::chmod(path.c_str(), 0600);
#endif
}

State load_state(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw Error("not enrolled (cannot read " + path + ")");
    std::stringstream ss;
    ss << f.rdbuf();
    auto parsed = jws::parse_strict_nothrow(ss.str());
    if (!parsed || !parsed->is_object()) throw Error("corrupt state file " + path);
    const auto& j = *parsed;
    State s;
    auto str = [&](const char* k) { return j.value(k, std::string()); };
    s.link_url = str("link_url"); s.device_id = str("device_id"); s.issuer = str("issuer"); s.tenant = str("tenant"); s.email = str("email"); s.tenant_name = str("tenant_name");
    for (auto& k : j.value("gateway_keys", nlohmann::json::array())) s.gateway_keys.push_back(Jwk::from_json(k));
    s.key = ec_private_from_pem(unprotect(b64std_decode(str("key_blob"))));
    if (s.device_id.empty() || s.link_url.empty() || s.gateway_keys.empty()) throw Error("incomplete state file " + path);
    return s;
}

}  // namespace ffy::link
