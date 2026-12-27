#include "assertion.hpp"

#include "jws.hpp"

namespace ffy::assertion {

std::string sign(Signer& s, const Claims& c) {
    nlohmann::json hdr = {{"alg", "ES256"}, {"typ", "ffl+jwt"}, {"kid", s.kid()}};
    nlohmann::json cl = {{"iss", c.iss}, {"aud", c.aud}, {"sub", c.sub}, {"jti", c.jti}, {"iat", c.iat}, {"exp", c.exp},
                         {"req", c.req}, {"client", c.client}, {"tenant", c.tenant}, {"grants", c.grants.to_json()}};
    if (!c.tool.empty()) cl["tool"] = c.tool;
    if (!c.args_sha256.empty()) cl["args_sha256"] = c.args_sha256;
    if (!c.session.empty()) cl["sid"] = c.session;
    return jws::encode(hdr, cl, [&](const std::string& in) { return s.sign(in); });
}

std::string sign_control(Signer& s, const std::string& type, const std::string& tenant, const std::string& device_id,
                         const std::string& session_hash, const nlohmann::json& body, int64_t iat_ms, const std::string& jti) {
    nlohmann::json hdr = {{"alg", "ES256"}, {"typ", "ffl-ctl+jwt"}, {"kid", s.kid()}};
    const int64_t ts_ms = iat_ms > 0 ? iat_ms : now_ms();
    nlohmann::json cl = {{"t", type},
                         {"tenant", tenant},
                         {"aud", device_id},
                         {"iat", ts_ms / 1000},
                         {"iat_ms", ts_ms},
                         {"jti", jti.empty() ? rand_hex(12) : jti},
                         {"body", body}};
    if (!session_hash.empty()) cl["sid"] = session_hash;
    return jws::encode(hdr, cl, [&](const std::string& in) { return s.sign(in); });
}

std::string clock_skew_message(int64_t offset_s) {
    const int64_t d = offset_s < 0 ? -offset_s : offset_s;
    return "the desktop's clock is " + std::to_string(d) + " s " + (offset_s < 0 ? "ahead of" : "behind") +
           " the gateway's; sync the Windows clock (Settings > Time & language > Date & time > Sync now) and try again";
}

std::string expired_message(int64_t late_s) {
    return "the request reached the desktop too late (" + std::to_string(late_s) +
           " s after its authorization expired); try again, and if this repeats, check the PC's clock";
}

Verifier::Verifier(std::string issuer, std::string tenant, const std::vector<Jwk>& keys) : issuer_(std::move(issuer)), tenant_(std::move(tenant)) {
    if (tenant_.empty()) throw Error("assertion: no tenant in device state (re-enrol)");
    for (auto& k : keys) {
        PKey p = k.ec();
        keys_[thumbprint(p)] = p;
    }
    if (keys_.empty()) throw Error("assertion: no pinned gateway keys");
}

Claims Verifier::verify(const std::string& token, const std::string& device_id, const std::string& request_id) {
    return verify(token, device_id, request_id, ExpectedBinding{});
}

Claims Verifier::verify(const std::string& token, const std::string& device_id, const std::string& request_id, const ExpectedBinding& binding) {
    jws::Token t;
    try {
        t = jws::parse(token);
    } catch (const Error& e) {
        std::string what = e.what();
        if (what.find("duplicate JSON key") != std::string::npos) throw Error("assertion: duplicate key in header");
        throw Error("assertion: malformed");
    }
    if (t.str("alg") != "ES256" || t.str("typ") != "ffl+jwt") throw Error("assertion: bad header");
    auto k = keys_.find(t.str("kid"));
    if (k == keys_.end()) throw Error("assertion: unknown kid (re-enrol to refresh pinned keys)");
    if (!es256_verify(k->second, t.input, t.sig)) throw Error("assertion: bad signature");
    nlohmann::json j;
    try {
        j = jws::parse_strict(t.payload);
    } catch (const Error& e) {
        std::string what = e.what();
        if (what.find("duplicate JSON key") != std::string::npos) throw Error("assertion: duplicate key in claims");
        throw Error("assertion: bad claims");
    }
    if (!j.is_object()) throw Error("assertion: bad claims");
    Claims c;
    auto s = [&](const char* n) { return j.contains(n) && j[n].is_string() ? j[n].get<std::string>() : std::string(); };
    auto i = [&](const char* n) { return j.contains(n) && j[n].is_number_integer() ? j[n].get<int64_t>() : int64_t(0); };
    c.iss = s("iss"); c.aud = s("aud"); c.sub = s("sub"); c.jti = s("jti"); c.req = s("req"); c.client = s("client"); c.tenant = s("tenant");
    c.tool = s("tool"); c.args_sha256 = s("args_sha256"); c.session = s("sid");
    c.iat = i("iat"); c.exp = i("exp");
    if (j.contains("grants")) c.grants = policy::Grants::from_json(j["grants"]);
    int64_t now = now_fn();
    if (c.iss != issuer_) throw Error("assertion: wrong issuer");
    if (c.tenant != tenant_) throw Error("assertion: wrong tenant");
    if (c.aud != device_id) throw Error("assertion: wrong audience");
    if (c.req != request_id) throw Error("assertion: request id mismatch");
    if (c.exp - c.iat > kMaxLifetimeSec) throw Error("assertion: lifetime too long");
    // the gateway minted iat with its own clock just now: iat - now is how far this desktop's clock is behind
    const int64_t offset = c.iat - now;
    auto skew = [&](const char* what) {
        return ClockSkew(offset, std::string("assertion: ") + what + ": desktop clock " + std::to_string(offset < 0 ? -offset : offset) + " s " +
                                     (offset < 0 ? "ahead of" : "behind") + " the gateway (tolerance " + std::to_string(kFutureLeewaySec) + " s)");
    };
    if (c.iat > now + kFutureLeewaySec) throw skew("issued in the future");
    if (c.exp <= now - kExpiryLeewaySec)
        throw Expired(now - c.exp, offset, "assertion: expired " + std::to_string(now - c.exp) + " s ago (slack " + std::to_string(kExpiryLeewaySec) + " s)");
    if (c.jti.empty()) throw Error("assertion: missing jti");
    // S6b: tool, JCS args_sha256, and session handshake nonce hash binding.
    if (binding.require_tool_binding && c.tool.empty()) throw Error("assertion: missing tool binding");
    if (!c.tool.empty() && !binding.tool.empty() && c.tool != binding.tool) throw Error("assertion: tool mismatch");
    if (binding.require_tool_binding && c.args_sha256.empty()) throw Error("assertion: missing args_sha256 binding");
    if (!c.args_sha256.empty() && !binding.args_sha256.empty() && c.args_sha256 != binding.args_sha256)
        throw Error("assertion: args_sha256 mismatch");
    if (binding.require_session_binding && c.session.empty()) throw Error("assertion: missing session binding");
    if (!c.session.empty() && !binding.session.empty() && c.session != binding.session)
        throw Error("assertion: session mismatch");
    std::lock_guard<std::mutex> lk(mu_);
    for (auto it = seen_.begin(); it != seen_.end();) it = it->second < now - kSeenKeepSec ? seen_.erase(it) : std::next(it);
    if (!seen_.emplace(c.jti, c.exp).second) throw Error("assertion: replay");
    return c;
}

nlohmann::json Verifier::verify_control(const std::string& token, const std::string& expected_type, const std::string& device_id,
                                        const std::string& expected_session, bool require_session) {
    if (token.empty()) throw Error("control: missing signature");
    jws::Token t;
    try {
        t = jws::parse(token);
    } catch (const Error& e) {
        std::string what = e.what();
        if (what.find("duplicate JSON key") != std::string::npos) throw Error("control: duplicate key in header");
        throw Error("control: malformed");
    }
    if (t.str("alg") != "ES256" || t.str("typ") != "ffl-ctl+jwt") throw Error("control: bad header");
    auto k = keys_.find(t.str("kid"));
    if (k == keys_.end()) throw Error("control: unknown kid");
    if (!es256_verify(k->second, t.input, t.sig)) throw Error("control: bad signature");
    nlohmann::json j;
    try {
        j = jws::parse_strict(t.payload);
    } catch (const Error& e) {
        std::string what = e.what();
        if (what.find("duplicate JSON key") != std::string::npos) throw Error("control: duplicate key in claims");
        throw Error("control: bad claims");
    }
    if (!j.is_object() || !j.contains("body") || !j["body"].is_object()) throw Error("control: bad claims");
    auto s = [&](const char* n) { return j.contains(n) && j[n].is_string() ? j[n].get<std::string>() : std::string(); };
    if (s("t") != expected_type) throw Error("control: type mismatch");
    if (s("tenant") != tenant_) throw Error("control: wrong tenant");
    if (s("aud") != device_id) throw Error("control: wrong audience");
    const std::string sid = s("sid");
    if (require_session && sid.empty()) throw Error("control: missing session binding");
    if (!sid.empty() && !expected_session.empty() && sid != expected_session) throw Error("control: session mismatch");
    const std::string jti = s("jti");
    if (jti.empty()) throw Error("control: missing jti");
    const int64_t ts_ms = j.contains("iat_ms") && j["iat_ms"].is_number_integer() ? j["iat_ms"].get<int64_t>() : int64_t(0);
    if (ts_ms <= 0) throw Error("control: missing iat_ms");
    // Freshness check aligned with assertion tolerance prevents silent control-frame drops at 61-89s skew.
    const int64_t now = now_fn();
    const int64_t ts_sec = ts_ms / 1000;
    const int64_t off = ts_sec - now;
    if (ts_sec > now + kFutureLeewaySec)
        throw ClockSkew(off, "control: issued in the future: desktop clock " + std::to_string(off) + " s behind the gateway");
    if (ts_sec < now - kFutureLeewaySec)
        throw ClockSkew(off, "control: stale frame: desktop clock " + std::to_string(-off) + " s ahead of the gateway");
    {
        std::lock_guard<std::mutex> lk(mu_);
        const std::string scope = expected_type + "|" + sid;
        auto& seen = seen_ctl_jti_[expected_type];
        for (auto it = seen.begin(); it != seen.end();) it = it->second < ts_ms - kSeenKeepSec * 1000 ? seen.erase(it) : std::next(it);
        if (!seen.emplace(jti, ts_ms).second) throw Error("control: replay");
        auto it = last_ctl_ms_.find(scope);
        if (it != last_ctl_ms_.end() && ts_ms <= it->second) throw Error("control: stale frame (rollback rejected)");
        last_ctl_ms_[scope] = ts_ms;
    }
    return j["body"];
}

void Verifier::clear_session_control(const std::string& sid) {
    if (sid.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    const std::string suffix = "|" + sid;
    for (auto it = last_ctl_ms_.begin(); it != last_ctl_ms_.end();) {
        if (it->first.size() >= suffix.size() &&
            it->first.compare(it->first.size() - suffix.size(), suffix.size(), suffix) == 0)
            it = last_ctl_ms_.erase(it);
        else
            ++it;
    }
}

}  // namespace ffy::assertion
