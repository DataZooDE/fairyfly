#include "link_enrol.hpp"

#include <httplib.h>

#include <atomic>
#include <future>
#include <iostream>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#include "http_client.hpp"
#include "jws.hpp"

namespace ffy::link {

State enrol(const std::string& gateway_base, const std::string& id_token, const std::string& host, const std::string& version,
            const TrustConfig& trust, const PKey& existing_key) {
    State st;
    st.key = existing_key ? existing_key : ec_generate();
    const std::string expected_tp = thumbprint(st.key);
    nlohmann::json body = {{"key", jwk_from_ec(st.key).to_json()}, {"host", host}, {"version", version}};
    HttpRequest r;
    r.method = "POST";
    std::string base = gateway_base;
    while (!base.empty() && base.back() == '/') base.pop_back();
    r.url = base + "/enrol";
    r.headers = {{"Authorization", "Bearer " + id_token}, {"Content-Type", "application/json"}};
    r.body = body.dump();
    r.timeout_ms = 20000;
    auto res = http_do(r);
    if (res.status != 200) throw Error("enrolment refused (HTTP " + std::to_string(res.status) + "): " + trim(res.body.substr(0, 300)));
    auto parsed = jws::parse_strict_nothrow(res.body);
    if (!parsed || !parsed->is_object() || !parsed->contains("device_id") || !parsed->contains("gateway_keys") ||
        !(*parsed)["gateway_keys"].is_array() || (*parsed)["gateway_keys"].empty())
        throw Error("enrolment: malformed response");
    const auto& j = *parsed;
    if (auto outer_tp = j.value("desktop_key_thumbprint", std::string()); !outer_tp.empty() && outer_tp != expected_tp)
        throw Error("enrolment: desktop key thumbprint mismatch");
    const TrustConfig effective_trust = trust.empty() ? default_trust_config(base) : trust;
    auto verified = verify_bootstrap_attestation(j.value("attestation", std::string()), "ffl-enrol+jwt", expected_tp, effective_trust);
    if (verified) {
        const auto& vc = *verified;
        st.device_id = vc.value("device_id", std::string());
        st.link_url = vc.value("link_url", std::string());
        st.issuer = vc.value("iss", std::string());
        st.tenant = vc.value("tenant", std::string());
        st.email = vc.value("email", std::string());
        for (auto& k : vc.value("gateway_keys", nlohmann::json::array())) st.gateway_keys.push_back(Jwk::from_json(k));
    } else {
        auto s = [&](const char* k) { return j.value(k, std::string()); };
        st.device_id = s("device_id");
        st.link_url = s("link_url");
        st.issuer = s("issuer");
        st.tenant = s("tenant");
        st.email = s("email");
        for (auto& k : j["gateway_keys"]) st.gateway_keys.push_back(Jwk::from_json(k));
    }
    if (st.device_id.empty() || st.gateway_keys.empty()) throw Error("enrolment: malformed response");
    if (st.link_url.empty()) throw Error("enrolment: gateway has no public link URL configured (FFY_PUBLIC_LINK_URL)");
    return st;
}

std::string google_login(const std::string& client_id, const std::string& client_secret, const std::function<void(const std::string&)>& open_url,
                         const std::string& auth_endpoint, const std::string& token_endpoint, const std::string& nonce) {
    // loopback redirect (RFC 8252): a one-shot listener on 127.0.0.1 with an OS-chosen port
    httplib::Server cb;
    int port = cb.bind_to_any_port("127.0.0.1");
    if (port <= 0) throw Error("cannot open a loopback port for the sign-in redirect");
    std::string redirect = "http://127.0.0.1:" + std::to_string(port) + "/callback";
    std::string verifier = b64url_encode(rand_bytes(32)), state = b64url_encode(rand_bytes(16));
    std::string challenge = b64url_encode(sha256(verifier));
    std::string url = auth_endpoint + "?client_id=" + url_encode(client_id) + "&redirect_uri=" + url_encode(redirect) +
                      "&response_type=code&scope=" + url_encode("openid email") + "&code_challenge=" + challenge +
                      "&code_challenge_method=S256&state=" + state + "&prompt=select_account";
    if (!nonce.empty()) url += "&nonce=" + url_encode(nonce);

    std::promise<std::string> code_p;
    auto code_f = code_p.get_future();
    std::atomic<bool> answered{false};
    cb.Get("/callback", [&](const httplib::Request& req, httplib::Response& res) {
        auto query = req.target.find('?') == std::string::npos ? std::string() : req.target.substr(req.target.find('?') + 1);
        bool ok = query_get(query, "state") == state && !query_get(query, "code").empty();
        res.set_content(ok ? "<html><body>fairyfly: signed in - you can close this tab.</body></html>"
                           : "<html><body>fairyfly: sign-in failed.</body></html>",
                        "text/html");
        if (answered.exchange(true)) return;
        if (ok) code_p.set_value(query_get(query, "code"));
        else code_p.set_exception(std::make_exception_ptr(Error("login failed: " + query_get(query, "error"))));
    });
    std::thread srv([&] { cb.listen_after_bind(); });
    struct Stop { httplib::Server& s; std::thread& t; ~Stop() { s.stop(); if (t.joinable()) t.join(); } } stop{cb, srv};

    open_url(url);
    if (code_f.wait_for(std::chrono::minutes(5)) != std::future_status::ready) throw Error("login timed out");
    std::string code = code_f.get();

    HttpRequest r;
    r.method = "POST";
    r.url = token_endpoint;
    r.headers = {{"Content-Type", "application/x-www-form-urlencoded"}};
    r.body = "code=" + url_encode(code) + "&client_id=" + url_encode(client_id) + "&client_secret=" + url_encode(client_secret) +
             "&redirect_uri=" + url_encode(redirect) + "&grant_type=authorization_code&code_verifier=" + verifier;
    auto res = http_do(r);
    auto parsed = jws::parse_strict_nothrow(res.body);
    auto j = parsed ? *parsed : nlohmann::json();
    if (!j.is_object() || !j.contains("id_token") || !j["id_token"].is_string()) throw Error("token exchange failed: " + (j.is_object() ? j.value("error_description", std::string("?")) : std::string("?")));
    const std::string id_token = j["id_token"].get<std::string>();
    if (!nonce.empty()) {
        // Check id_token nonce matches the expected desktop key thumbprint before presenting it to /enrol.
        jws::Token tok = jws::parse(id_token);
        nlohmann::json claims = jws::parse_strict(tok.payload);
        const std::string got = claims.is_object() ? claims.value("nonce", std::string()) : std::string();
        unsigned char diff = got.size() == nonce.size() ? 0 : 1;
        for (size_t i = 0; i < got.size() && i < nonce.size(); i++) diff |= static_cast<unsigned char>(got[i] ^ nonce[i]);
        if (!claims.is_object() || diff != 0)
            throw Error("login failed: id_token nonce mismatch (possible proxy tampering)");
    }
    return id_token;
}

bool is_allowed_browser_url(const std::string& url) {
    if (url.empty() || url.size() > 4096) return false;
    for (unsigned char c : url) {
        if (c < 0x21 || c == 0x7f || c == '"') return false;  // reject control chars, whitespace, and quotes
    }
    try {
        Url u = parse_url(url);
        if (u.host.empty()) return false;
        const std::string sch = lower(u.scheme);
        if (sch == "https") return true;
        if (sch == "http") return u.host == "127.0.0.1" || iequals(u.host, "localhost") || u.host == "[::1]";
        return false;
    } catch (const Error&) {
        return false;
    }
}

void open_browser(const std::string& url) {
    if (!is_allowed_browser_url(url)) throw Error("refused to open disallowed URL scheme in browser");
    std::cerr << "Sign in with your company account in the browser. If it does not open, visit:\n" << url << "\n";
#ifdef _WIN32
    ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
#ifdef __APPLE__
    const char* launcher = "open";
#else
    const char* launcher = "xdg-open";
#endif
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    char* argv[] = {const_cast<char*>(launcher), const_cast<char*>(url.c_str()), nullptr};
    pid_t pid = 0;
    int rc = posix_spawnp(&pid, launcher, &fa, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc == 0 && pid > 0) {
        std::thread([pid] {
            int st = 0;
            ::waitpid(pid, &st, 0);
        }).detach();
    }
#endif
}

}  // namespace ffy::link
