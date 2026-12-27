#include "link_pair.hpp"

#include <algorithm>
#include <istream>
#include <ostream>

#include <thread>

#include "http_client.hpp"
#include "jws.hpp"
#include "proto.hpp"

namespace ffy::link {

using json = nlohmann::json;

namespace {
HttpResponse post(const std::string& url, const json& body) {
    HttpRequest r;
    r.method = "POST";
    r.url = url;
    r.headers = {{"Content-Type", "application/json"}};
    r.body = body.dump();
    r.timeout_ms = 15000;
    return http_do(r);
}
}  // namespace

PairingClient::PairingClient(std::string base, std::string host, std::string os, std::string version, TrustConfig trust)
    : base_(std::move(base)), host_(std::move(host)), os_(std::move(os)), version_(std::move(version)), trust_(std::move(trust)) {
    while (!base_.empty() && base_.back() == '/') base_.pop_back();
    if (trust_.empty()) trust_ = default_trust_config(base_);
}

PairingDisplay PairingClient::start() {
    key_ = ec_generate();
    desktop_key_tp_ = thumbprint(key_);
    auto res = post(base_ + "/pair/start", {{"key", jwk_from_ec(key_).to_json()}, {"host", host_}, {"os", os_}, {"version", version_}});
    auto parsed = jws::parse_strict_nothrow(res.body);
    if (res.status != 200 || !parsed || !parsed->is_object()) throw Error("pairing could not start (HTTP " + std::to_string(res.status) + ")");
    const auto& j = *parsed;
    pid_ = j.value("pid", "");
    status_ = "pending";
    std::string link = j.value("link", "");
    // S6a: validate link shares the exact configured origin and ALWAYS rebuild the fragment with the
    // desktop's own key thumbprint so a TLS-intercepting proxy cannot pre-append an attacker thumbprint.
    if (link.rfind(base_ + "/p#", 0) != 0)
        throw Error("pairing: unexpected link origin in /pair/start response");
    const std::string frag = link.substr(base_.size() + 3);
    const auto d1 = frag.find('.');
    if (d1 == std::string::npos || d1 == 0)
        throw Error("pairing: malformed link fragment");
    const std::string link_pid = frag.substr(0, d1);
    const auto d2 = frag.find('.', d1 + 1);
    const std::string link_secret = d2 == std::string::npos ? frag.substr(d1 + 1) : frag.substr(d1 + 1, d2 - d1 - 1);
    if (link_pid != pid_ || link_secret.empty())
        throw Error("pairing: mismatched pairing id or missing secret in link");
    link = base_ + "/p#" + link_pid + "." + link_secret + "." + desktop_key_tp_;
    // S6a: verify signed ffl-start+jwt attestation against pinned trust root before displaying code/match,
    // closing both stripped match_nonce and ground match_nonce' attacks on manual-code pairing.
    auto verified_start = verify_bootstrap_attestation(j.value("start_attestation", std::string()), "ffl-start+jwt", desktop_key_tp_, trust_);
    std::string shown_code = j.value("code", "");
    std::string shown_match = j.value("match", "");
    if (verified_start) {
        const auto& vs = *verified_start;
        if (vs.value("pid", std::string()) != pid_) throw Error("pairing: start attestation pid mismatch");
        shown_code = vs.value("code", std::string());
        shown_match = vs.value("match", std::string());
        if (shown_code.empty() || shown_match.empty()) throw Error("pairing: malformed start attestation");
    } else if (const std::string mn = j.value("match_nonce", ""); !mn.empty()) {
        shown_match = proto::derive_pairing_match(mn, pid_, desktop_key_tp_);
    }
    return {link, shown_code, shown_match, j.value("expires_in", 0)};
}

std::optional<State> PairingClient::collect(const std::string& pid, const PKey& key) {
    std::string sig = b64url_encode(es256_sign(key, "ffy-pair-collect|" + pid));
    auto res = post(base_ + "/pair/collect", {{"pid", pid}, {"sig", sig}});
    auto parsed = jws::parse_strict_nothrow(res.body);
    if (res.status == 202) return std::nullopt;
    if (res.status != 200 || !parsed || !parsed->is_object()) {
        if (parsed && parsed->is_object() && parsed->contains("status")) status_ = parsed->value("status", "expired");
        else if (res.status == 404 || res.status == 410) status_ = "expired";
        return std::nullopt;
    }
    const auto& j = *parsed;
    const std::string expected_tp = thumbprint(key);
    if (auto outer_tp = j.value("desktop_key_thumbprint", std::string()); !outer_tp.empty() && outer_tp != expected_tp)
        throw Error("pairing: desktop key thumbprint mismatch");
    // S6a: verify signed attestation against pinned trust root (fail closed when trust_ is non-empty).
    auto verified = verify_bootstrap_attestation(j.value("attestation", std::string()), "ffl-pair+jwt", expected_tp, trust_);
    State st;
    st.key = key;
    if (verified) {
        const auto& vc = *verified;
        if (vc.value("pid", std::string()) != pid) throw Error("pairing: attestation pid mismatch");
        st.device_id = vc.value("device_id", std::string());
        st.tenant = vc.value("tenant", std::string());
        st.link_url = vc.value("link_url", std::string());
        st.issuer = vc.value("iss", std::string());
        // Read confirmation identity fields exclusively from the signed attestation.
        st.email = vc.value("email", std::string());
        st.tenant_name = vc.value("tenant_name", std::string());
        st.provider = vc.value("provider", std::string());
        st.email_verified = vc.value("email_verified", false);
        st.idp_directory = vc.value("idp_directory", std::string());
        for (auto& k : vc.value("gateway_keys", json::array())) st.gateway_keys.push_back(Jwk::from_json(k));
    } else {
        st.device_id = j.value("device_id", "");
        st.tenant = j.value("tenant", "");
        st.link_url = j.value("link_url", "");
        st.issuer = j.value("issuer", "");
        st.email = j.value("email", "");
        st.tenant_name = j.value("tenant_name", "");
        st.provider = j.value("provider", "");
        st.email_verified = j.value("email_verified", false);
        st.idp_directory = j.value("idp_directory", "");
        for (auto& k : j.value("gateway_keys", json::array())) st.gateway_keys.push_back(Jwk::from_json(k));
    }
    if (st.device_id.empty() || st.gateway_keys.empty()) throw Error("pairing: malformed result");
    status_ = "approved";
    return st;
}

std::optional<State> PairingClient::poll() {
    if (pid_.empty()) throw Error("pairing not started");
    return collect(pid_, key_);
}

bool PairingClient::collect_as(const std::string& pid, const PKey& key) { return collect(pid, key).has_value(); }

std::optional<State> PairingClient::wait(int timeout_s, int interval_ms) {
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_s);
    while (std::chrono::steady_clock::now() < end) {
        if (auto st = poll()) return st;
        if (status_ != "pending") return std::nullopt;
        std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
    }
    return std::nullopt;
}

bool confirm_pairing(const State& st, std::istream& in, std::ostream& out) {
    // The organisation's name is chosen by whoever created it; the e-mail address is only trustworthy when the
    // identity provider verified it. Both facts are shown, so a stranger's organisation is recognisable.
    std::string who = st.provider == "google" ? "Google" : st.provider == "microsoft" ? "Microsoft Entra" : st.provider;
    out << "\nThis desktop will act for " << st.email;
    if (st.email_verified) out << " (address verified by " << who << ")";
    else out << " (signed in with " << (who.empty() ? "an unknown provider" : who) << "; this address was NOT verified by it"
             << (st.idp_directory.empty() ? "" : ", directory " + st.idp_directory) << ")";
    out << "\nin the organisation \"" << (st.tenant_name.empty() ? st.tenant : st.tenant_name) << "\" (id " << st.tenant << ").\n"
        << "AI assistants of that organisation can then read this computer's SAP screens.\n";
    if (!st.email_verified) out << "WARNING: only continue if YOU just approved this on your own phone.\n";
    out << "If this is not your own account, answer no.\nType yes to confirm: " << std::flush;
    std::string answer;
    if (!std::getline(in, answer)) return false;
    return lower(trim(answer)) == "yes";
}

std::string format_pairing_number(const std::string& match) {
    if (match.size() != 6 || !std::all_of(match.begin(), match.end(), [](char c) { return c >= '0' && c <= '9'; })) return match;
    return match.substr(0, 3) + " " + match.substr(3);
}

}  // namespace ffy::link
