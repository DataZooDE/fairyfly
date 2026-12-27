#include "datazoo/link/node/pairing_client.hpp"

#include <limits>
#include <nlohmann/json.hpp>
#include <set>

#include "datazoo/link/core/canonical_json.hpp"
#include "datazoo/link/core/errors.hpp"
#include "datazoo/link/core/jws.hpp"
#include "datazoo/link/core/sas.hpp"
#include "datazoo/link/core/trust_bundle.hpp"

namespace datazoo::link::node {
namespace core = ::datazoo::link::core;

namespace {

struct SecretGuard {
    std::string& s;
    explicit SecretGuard(std::string& ref) : s(ref) {}
    ~SecretGuard() { core::cleanse(s); }
    SecretGuard(const SecretGuard&) = delete;
    SecretGuard& operator=(const SecretGuard&) = delete;
};

bool is_loopback_host(std::string_view host) noexcept {
    std::string h = core::lower(std::string(host));
    return h == "127.0.0.1" || h == "localhost" || h == "::1" || h == "[::1]";
}

std::string normalize_origin(std::string_view origin, bool allow_insecure_transport) {
    auto u = parse_url(origin);
    if (u.scheme != "https") {
        if (!(allow_insecure_transport && u.scheme == "http" && is_loopback_host(u.host))) {
            throw core::Error(core::ErrorCode::InvalidArgument,
                              "pairing: gateway_origin must use https://");
        }
    }
    if (!u.target.empty() && u.target != "/") {
        throw core::Error(core::ErrorCode::InvalidArgument,
                          "pairing: gateway_origin must not contain path/query");
    }
    std::string out = u.scheme + "://" + core::lower(u.host);
    bool default_port = (u.scheme == "https" && u.port == "443") ||
                        (u.scheme == "http" && u.port == "80");
    if (!u.port.empty() && !default_port) {
        out += ":" + u.port;
    }
    return out;
}

void validate_link_url(std::string_view link_url,
                       std::string_view origin_host,
                       const PairingClientConfig& cfg) {
    auto u = parse_url(link_url);
    if (u.scheme != "wss") {
        if (!(cfg.allow_insecure_transport && u.scheme == "ws" && is_loopback_host(u.host))) {
            throw core::Error(core::ErrorCode::InvalidArgument,
                              "pairing: link_url must use wss://");
        }
    }
    std::string host_low = core::lower(u.host);
    std::string orig_low = core::lower(std::string(origin_host));
    bool host_ok = (host_low == orig_low);
    if (!host_ok) {
        for (const auto& allowed : cfg.allowed_link_hosts) {
            if (core::lower(allowed) == host_low) {
                host_ok = true;
                break;
            }
        }
    }
    if (!host_ok) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          "pairing: link_url host does not match gateway_origin or allowlist");
    }
}

std::string req_str(const nlohmann::json& j, const char* k, bool allow_empty = false) {
    auto it = j.find(k);
    if (it == j.end() || !it->is_string()) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          std::string("pairing: missing/invalid string field ") + k);
    }
    std::string v = it->get<std::string>();
    if (!allow_empty && v.empty()) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          std::string("pairing: empty field ") + k);
    }
    return v;
}

}  // namespace

PairingClient::PairingClient(std::shared_ptr<IHttpClient> http_client,
                             std::shared_ptr<IEnrollmentStore> enrollment_store,
                             std::shared_ptr<IReplayLedger> replay_ledger,
                             std::shared_ptr<core::IClock> clock,
                             std::shared_ptr<IReplayLedger> approval_ledger,
                             PairingClientConfig config)
    : http_(std::move(http_client)),
      store_(std::move(enrollment_store)),
      replay_ledger_(std::move(replay_ledger)),
      approval_ledger_(std::move(approval_ledger)),
      clock_(clock ? std::move(clock) : core::make_system_clock()),
      cfg_(std::move(config)) {
    if (!http_ || !store_ || !replay_ledger_) {
        throw core::Error(core::ErrorCode::InvalidArgument,
                          "pairing_client: http, store, and replay_ledger are required");
    }
}

PairingClient::~PairingClient() {
    reject_local();
}

PendingPairing PairingClient::claim(const PairingClaimRequest& req) {
    std::string origin_raw = req.gateway_origin;
    std::string code = req.code;
    std::string pair_secret = req.pair_secret_raw;
    SecretGuard pair_secret_guard(pair_secret);
    std::string explicit_root_tp = req.trust_root_thumbprint;

    if (!req.pairing_string.empty()) {
        core::PairingString ps =
            core::parse_pairing_string(req.pairing_string, cfg_.allow_insecure_transport);
        SecretGuard ps_secret_guard(ps.pair_secret_raw);
        if (!origin_raw.empty() &&
            normalize_origin(origin_raw, cfg_.allow_insecure_transport) != ps.gateway_origin) {
            throw core::Error(core::ErrorCode::InvalidArgument,
                              "Pairing link origin does not match the entered gateway address.");
        }
        origin_raw = ps.gateway_origin;
        code = ps.code;
        pair_secret = ps.pair_secret_raw;
        explicit_root_tp = ps.trust_root_thumbprint;
    }

    if (code.empty()) {
        throw core::Error(core::ErrorCode::InvalidArgument, "pairing: code must not be empty");
    }
    if (pair_secret.size() < core::kMinPairingSecretBytes) {
        throw core::Error(
            core::ErrorCode::InvalidArgument,
            "Use the full pairing link/QR code from your gateway admin panel "
            "(bare typed codes without a 128-bit pairing secret are disabled for security).");
    }

    // Determine independently authenticated trust root pin set.
    // NEVER allow pairing to proceed without an out-of-band root pin (S1).
    std::set<std::string> effective_pins;
    if (!cfg_.pinned_root_thumbprints.empty() && !explicit_root_tp.empty()) {
        if (!core::pin_set_contains_ct(cfg_.pinned_root_thumbprints, explicit_root_tp)) {
            throw core::Error(
                core::ErrorCode::TrustInvalid,
                "This pairing link does not match your gateway's trusted security root. "
                "Generate a fresh pairing link from the gateway admin panel and try again.");
        }
        effective_pins.insert(explicit_root_tp);
    } else if (!explicit_root_tp.empty()) {
        effective_pins.insert(explicit_root_tp);
    } else if (!cfg_.pinned_root_thumbprints.empty()) {
        effective_pins = cfg_.pinned_root_thumbprints;
    } else {
        throw core::Error(
            core::ErrorCode::TrustInvalid,
            "Cannot verify this gateway's identity safely: use the full pairing link/QR code "
            "from your gateway admin panel or configure a pinned trust root.");
    }

    const std::string origin = normalize_origin(origin_raw, cfg_.allow_insecure_transport);

    core::PKey op_key = core::ec_generate();
    core::Jwk op_jwk = core::jwk_from_ec(op_key);
    const std::string op_tp = core::jwk_thumbprint(op_jwk);
    std::string priv_pem = core::ec_private_pem(op_key);
    SecretGuard priv_guard(priv_pem);
    const std::string nonce_c = core::rand_hex(16);

    HttpRequest http_req;
    http_req.method = "POST";
    http_req.url = origin + "/pair/claim";
    http_req.headers = {{"Content-Type", "application/json"}};
    http_req.timeout_ms = req.timeout_ms;
    http_req.ca_bundle_path = req.ca_bundle_path;
    http_req.body = nlohmann::json{
        {"code", code},
        {"pubkey_jwk", op_jwk.to_json()},
        {"nonce_c", nonce_c},
        {"host", req.host},
        {"sap_sid", req.sap_sid},
        {"sap_client", req.sap_client},
        {"version", req.outpost_version},
    }.dump();

    HttpResponse resp = http_->send(http_req);
    if (resp.status < 200 || resp.status >= 300) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          "pairing: /pair/claim rejected with HTTP " + std::to_string(resp.status));
    }

    auto parsed = core::parse_strict_json(resp.body);
    if (!parsed.has_value() || !parsed->is_object()) {
        throw core::Error(core::ErrorCode::MalformedInput,
                          "pairing: /pair/claim returned invalid or duplicate-key JSON");
    }
    const nlohmann::json& j = *parsed;

    std::string pairing_id = req_str(j, "pairing_id");
    std::string resp_origin =
        normalize_origin(req_str(j, "gateway_origin"), cfg_.allow_insecure_transport);
    std::string tenant_id = req_str(j, "tenant_id");
    std::string org_name = req_str(j, "org_name");
    std::string admin_display = req_str(j, "admin_display");
    std::string nonce_g = req_str(j, "nonce_g");
    std::string gw_sas = req_str(j, "sas");
    std::string resp_root_tp = req_str(j, "trust_root_thumbprint");

    if (resp_origin != origin) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          "The gateway returned a mismatched address. Pairing was stopped to "
                          "protect your connection.");
    }
    if (!core::pin_set_contains_ct(effective_pins, resp_root_tp)) {
        throw core::Error(
            core::ErrorCode::TrustInvalid,
            "The gateway's security root does not match your trusted pairing link. "
            "Pairing was stopped — a proxy or different server may be intercepting this connection.");
    }

    // Fail-fast clock-skew detection BEFORE admin confirm and outpost commit!
    int64_t server_time_s = 0;
    if (core::read_checked_i64(j, "server_time_s", server_time_s) && server_time_s > 0) {
        int64_t offset_s = server_time_s - clock_->now_s();
        if (offset_s > core::kTrustBundleFutureLeewaySec ||
            offset_s < -core::kTrustBundleFutureLeewaySec) {
            throw core::ClockSkewError(
                offset_s,
                "pairing: " + core::format_clock_skew_guidance(
                                  offset_s, core::kTrustBundleFutureLeewaySec));
        }
    }

    // Mutual HMAC authentication over the full pairing transcript when out-of-band secret is present.
    bool mutual_hmac_ok = false;
    if (!pair_secret.empty()) {
        std::string gw_mac = req_str(j, "gw_mac");
        std::string expected_gw_mac = core::compute_pairing_transcript_mac(
            pair_secret, origin, tenant_id, pairing_id, resp_root_tp, op_tp, nonce_g, nonce_c,
            "gateway-v2");
        if (!core::verify_pairing_transcript_mac(expected_gw_mac, gw_mac)) {
            throw core::Error(
                core::ErrorCode::ProtocolViolation,
                "Could not verify the gateway's pairing handshake. Pairing was stopped to protect "
                "your connection — check for a network proxy or generate a new pairing link.");
        }
        mutual_hmac_ok = true;
    }

    std::string computed_sas = core::compute_pairing_sas_v2(
        origin, tenant_id, code, op_jwk, resp_root_tp, nonce_g, nonce_c);
    if (!core::verify_pairing_sas(computed_sas, gw_sas)) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          "The verification code did not match the gateway response. "
                          "Pairing was stopped to protect your connection.");
    }

    PendingState st;
    st.info.pairing_id = std::move(pairing_id);
    st.info.gateway_origin = origin;
    st.info.tenant_id = std::move(tenant_id);
    st.info.org_name = std::move(org_name);
    st.info.admin_display = std::move(admin_display);
    st.info.sas = std::move(computed_sas);
    st.info.trust_root_thumbprint = std::move(resp_root_tp);
    st.info.outpost_pubkey_kid = op_tp;
    st.info.mutual_hmac_verified = mutual_hmac_ok;
    st.info.local_confirmed = false;  // Hard local confirmation gate!
    st.code = std::move(code);
    st.nonce_c = nonce_c;
    st.nonce_g = std::move(nonce_g);
    st.privkey_pem = std::move(priv_pem);
    st.pair_secret_raw = std::move(pair_secret);
    st.pubkey_thumbprint = op_tp;
    st.pinned_root_thumbprints = {st.info.trust_root_thumbprint};
    st.ca_bundle_path = req.ca_bundle_path;

    PendingPairing snapshot = st.info;
    std::lock_guard<std::mutex> lk(mu_);
    if (pending_.has_value()) {
        core::cleanse(pending_->privkey_pem);
        core::cleanse(pending_->pair_secret_raw);
    }
    st.epoch = ++pairing_epoch_;
    pending_ = std::move(st);
    return snapshot;
}

std::optional<PendingPairing> PairingClient::pending() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!pending_.has_value()) return std::nullopt;
    return pending_->info;
}

void PairingClient::confirm_local(std::string_view pairing_id, std::string_view expected_sas) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!pending_.has_value()) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          "pairing: no pending pairing to confirm");
    }
    if (pending_->info.pairing_id != pairing_id) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          "pairing: pairing_id mismatch on local confirmation");
    }
    if (!core::verify_pairing_sas(pending_->info.sas, expected_sas)) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          "pairing: SAS mismatch on local confirmation");
    }
    pending_->info.local_confirmed = true;
}

void PairingClient::reject_local() {
    std::lock_guard<std::mutex> lk(mu_);
    ++pairing_epoch_;
    if (pending_.has_value()) {
        core::cleanse(pending_->privkey_pem);
        core::cleanse(pending_->pair_secret_raw);
        pending_.reset();
    }
}

CloudEnrollment PairingClient::collect(int timeout_ms) {
    PendingState st;
    SecretGuard st_priv_guard(st.privkey_pem);
    SecretGuard st_secret_guard(st.pair_secret_raw);
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!pending_.has_value()) {
            throw core::Error(core::ErrorCode::ProtocolViolation,
                              "pairing: no pending pairing to collect");
        }
        if (!pending_->info.local_confirmed) {
            throw core::Error(core::ErrorCode::ProtocolViolation,
                              "pairing: explicit local confirmation required before collect");
        }
        st = *pending_;
    }

    std::string proof_msg = core::build_collect_proof_message(
        st.info.gateway_origin, st.info.tenant_id, st.info.pairing_id,
        st.pubkey_thumbprint, st.nonce_g, st.nonce_c);
    core::PKey op_priv = core::ec_private_from_pem(st.privkey_pem);
    std::string sig_raw = core::es256_sign(op_priv, proof_msg);
    std::string sig_b64u = core::b64url_encode(sig_raw);

    nlohmann::json req_body = {
        {"pairing_id", st.info.pairing_id},
        {"nonce_c", st.nonce_c},
        {"sig", sig_b64u},
    };
    if (!st.pair_secret_raw.empty()) {
        req_body["client_mac"] = core::compute_pairing_transcript_mac(
            st.pair_secret_raw, st.info.gateway_origin, st.info.tenant_id, st.info.pairing_id,
            st.info.trust_root_thumbprint, st.pubkey_thumbprint, st.nonce_g, st.nonce_c,
            "outpost-v2");
    }

    HttpRequest http_req;
    http_req.method = "POST";
    http_req.url = st.info.gateway_origin + "/pair/collect";
    http_req.headers = {{"Content-Type", "application/json"}};
    http_req.timeout_ms = timeout_ms;
    http_req.ca_bundle_path = st.ca_bundle_path;
    http_req.body = req_body.dump();

    // Transport errors propagate while keeping pending_ intact so caller can retry idempotently.
    HttpResponse resp = http_->send(http_req);
    if (resp.status < 200 || resp.status >= 300) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          "pairing: /pair/collect rejected with HTTP " + std::to_string(resp.status));
    }

    auto parsed = core::parse_strict_json(resp.body);
    if (!parsed.has_value() || !parsed->is_object()) {
        throw core::Error(core::ErrorCode::MalformedInput,
                          "pairing: /pair/collect returned invalid or duplicate-key JSON");
    }
    const nlohmann::json& j = *parsed;

    CloudEnrollment enrollment;
    struct EnrollGuard {
        CloudEnrollment& e;
        bool commit = false;
        ~EnrollGuard() {
            if (!commit) cleanse_enrollment(e);
        }
    } eguard{enrollment};

    enrollment.gateway_origin = st.info.gateway_origin;
    enrollment.org_name = st.info.org_name;
    enrollment.outpost_id = req_str(j, "outpost_id");
    enrollment.tenant_id = req_str(j, "tenant_id");
    if (enrollment.tenant_id != st.info.tenant_id) {
        throw core::Error(core::ErrorCode::TrustTenantMismatch,
                          "pairing: /pair/collect tenant_id mismatch");
    }
    auto gen_it = j.find("enrollment_gen");
    if (gen_it == j.end() || !gen_it->is_number_integer()) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          "pairing: /pair/collect missing enrollment_gen");
    }
    enrollment.enrollment_gen = gen_it->is_number_unsigned()
                                    ? gen_it->get<uint64_t>()
                                    : (gen_it->get<int64_t>() > 0
                                           ? static_cast<uint64_t>(gen_it->get<int64_t>())
                                           : 0);
    if (enrollment.enrollment_gen == 0) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          "pairing: enrollment_gen must be > 0");
    }

    const std::string scope = make_enrollment_scope(enrollment.tenant_id, enrollment.outpost_id);
    if (replay_ledger_->is_scope_retired(scope, enrollment.enrollment_gen)) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          "pairing: enrollment_gen is permanently retired for this outpost");
    }

    enrollment.owner_sub = req_str(j, "owner_sub");
    enrollment.account_issuer = j.contains("account_issuer")
                                    ? req_str(j, "account_issuer")
                                    : st.info.gateway_origin;
    if (!core::ct_equals(enrollment.account_issuer, st.info.gateway_origin)) {
        throw core::Error(core::ErrorCode::TrustIssuerMismatch,
                          "pairing: account_issuer does not match gateway_origin");
    }
    enrollment.link_url = req_str(j, "link_url");
    auto parsed_origin = parse_url(st.info.gateway_origin);
    validate_link_url(enrollment.link_url, parsed_origin.host, cfg_);

    // Verify bootstrap trust bundle strictly against the independently authenticated root pin!
    std::string bundle_jwt = req_str(j, "trust_bundle_jwt");
    auto bundle_verifier = core::make_trust_bundle_verifier();
    const int64_t now_s = clock_->now_s();
    enrollment.trust_bundle = bundle_verifier->verify_bootstrap(
        bundle_jwt, st.info.gateway_origin, enrollment.tenant_id,
        st.pinned_root_thumbprints, now_s);

    // Verify signed enrollment_jwt (datazoo-link-enroll+jwt) using an ONLINE key from the freshly
    // root-pinned trust bundle so a TLS-intercepting proxy CANNOT swap owner_sub, outpost_id,
    // enrollment_gen, account_issuer, or link_url on /pair/collect!
    std::string enrollment_jwt = req_str(j, "enrollment_jwt");

    // When an out-of-band pairing secret is present, verify gw_collect_mac binding the exact
    // SHA-256 digests of BOTH trust_bundle_jwt and enrollment_jwt — preventing a proxy from
    // replaying an old unexpired root-signed bundle carrying a revoked online key!
    if (!st.pair_secret_raw.empty()) {
        std::string gw_collect_mac = req_str(j, "gw_collect_mac");
        std::string expected_collect_mac = core::compute_collect_response_mac(
            st.pair_secret_raw, st.info.gateway_origin, st.info.tenant_id, st.info.pairing_id,
            st.info.trust_root_thumbprint, st.pubkey_thumbprint, st.nonce_g, st.nonce_c,
            core::sha256_hex(bundle_jwt), core::sha256_hex(enrollment_jwt));
        if (!core::verify_pairing_transcript_mac(expected_collect_mac, gw_collect_mac)) {
            throw core::Error(
                core::ErrorCode::ProtocolViolation,
                "Could not confirm this trust bundle was issued live by your gateway. "
                "Pairing was stopped to protect your connection — generate a new pairing link.");
        }
    }

    auto verified_enroll = core::jws::verify_es256(
        enrollment_jwt, core::kEnrollmentTyp,
        [&](std::string_view kid) { return bundle_verifier->find_key(enrollment.trust_bundle, kid); });
    const auto& ec = verified_enroll.claims;
    static const std::set<std::string_view> kKnownEnrollClaims = {
        "iss", "tid", "pairing_id", "outpost_id", "enrollment_gen", "owner_sub",
        "account_issuer", "link_url", "outpost_pubkey_thumbprint", "nonce_g", "nonce_c",
        "iat", "exp",
    };
    for (auto it = ec.begin(); it != ec.end(); ++it) {
        if (!kKnownEnrollClaims.count(it.key()) && core::is_security_relevant_unknown_field(it.key())) {
            throw core::Error(core::ErrorCode::ProtocolViolation,
                              "pairing: enrollment token contains unsupported security-relevant claim " +
                                  it.key());
        }
    }
    int64_t e_iat = 0;
    int64_t e_exp = 0;
    if (!core::read_checked_i64(ec, "iat", e_iat) ||
        !core::read_checked_i64(ec, "exp", e_exp) ||
        e_iat <= 0 || e_exp <= e_iat || (e_exp - e_iat) > core::kMaxEnrollmentJwtLifetimeSec) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          "pairing: enrollment token has invalid lifetime");
    }
    if (e_iat > now_s + core::kEnrollmentFutureLeewaySec) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          "pairing: enrollment token " +
                              core::format_clock_skew_guidance(e_iat - now_s,
                                                               core::kEnrollmentFutureLeewaySec));
    }
    if (e_exp <= now_s - core::kEnrollmentExpiryLeewaySec) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          "pairing: enrollment token has expired. Check your system clock (NTP sync) "
                          "and start a new pairing.");
    }
    auto check_enroll_str = [&](const char* k, std::string_view expected) {
        std::string actual = req_str(ec, k);
        if (!core::ct_equals(actual, expected)) {
            throw core::Error(
                core::ErrorCode::ProtocolViolation,
                "The pairing enrollment details could not be verified — a proxy may have altered "
                "this response. Pairing was stopped to protect your connection.");
        }
    };
    check_enroll_str("iss", st.info.gateway_origin);
    check_enroll_str("tid", st.info.tenant_id);
    check_enroll_str("pairing_id", st.info.pairing_id);
    check_enroll_str("outpost_id", enrollment.outpost_id);
    check_enroll_str("owner_sub", enrollment.owner_sub);
    check_enroll_str("account_issuer", enrollment.account_issuer);
    check_enroll_str("link_url", enrollment.link_url);
    check_enroll_str("outpost_pubkey_thumbprint", st.pubkey_thumbprint);
    check_enroll_str("nonce_g", st.nonce_g);
    check_enroll_str("nonce_c", st.nonce_c);
    auto eg_it = ec.find("enrollment_gen");
    if (eg_it == ec.end() || !eg_it->is_number_integer()) {
        throw core::Error(core::ErrorCode::ProtocolViolation,
                          "pairing: enrollment token missing enrollment_gen");
    }
    uint64_t signed_gen = eg_it->is_number_unsigned()
                              ? eg_it->get<uint64_t>()
                              : (eg_it->get<int64_t>() > 0
                                     ? static_cast<uint64_t>(eg_it->get<int64_t>())
                                     : 0);
    if (signed_gen != enrollment.enrollment_gen) {
        throw core::Error(
            core::ErrorCode::ProtocolViolation,
            "The pairing enrollment generation did not match the signed token. Pairing was stopped.");
    }

    enrollment.outpost_privkey_pem = st.privkey_pem;
    enrollment.active = true;

    validate_enrollment(enrollment, true, cfg_.allow_insecure_transport);

    // Check monotonic pairing_epoch_ under lock so concurrent unpair()/reject_local()
    // can NEVER be overwritten by an in-flight collect()!
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (pairing_epoch_ != st.epoch || !pending_.has_value() ||
            pending_->info.pairing_id != st.info.pairing_id ||
            !pending_->info.local_confirmed) {
            throw core::Error(core::ErrorCode::ProtocolViolation,
                              "pairing: pending pairing was cancelled or unpaired during collect");
        }
        store_->save_atomic(enrollment);
        core::cleanse(pending_->privkey_pem);
        core::cleanse(pending_->pair_secret_raw);
        pending_.reset();
        ++pairing_epoch_;
    }

    eguard.commit = true;
    return enrollment;
}

void PairingClient::unpair() {
    std::exception_ptr first_error;
    auto capture = [&](auto&& fn) {
        try {
            fn();
        } catch (...) {
            if (!first_error) {
                first_error = std::current_exception();
            }
        }
    };

    capture([&] { reject_local(); });

    if (cfg_.on_unpair) {
        capture([&] { cfg_.on_unpair(); });
    }

    std::optional<CloudEnrollment> existing;
    capture([&] { existing = store_->load(); });

    bool retire_ok = true;
    if (existing.has_value()) {
        const std::string scope =
            make_enrollment_scope(existing->tenant_id, existing->outpost_id);
        const uint64_t gen = existing->enrollment_gen;
        cleanse_enrollment(*existing);
        if (gen > 0) {
            try {
                replay_ledger_->retire_scope(scope, gen);
            } catch (...) {
                retire_ok = false;
                if (!first_error) first_error = std::current_exception();
            }
            if (approval_ledger_) {
                try {
                    approval_ledger_->retire_scope(scope, gen);
                } catch (...) {
                    retire_ok = false;
                    if (!first_error) first_error = std::current_exception();
                }
            }
        }
    }

    if (retire_ok) {
        capture([&] { replay_ledger_->clear(); });
        if (approval_ledger_) {
            capture([&] { approval_ledger_->clear(); });
        }
    }
    capture([&] { store_->wipe_atomic(); });

    if (first_error) {
        std::rethrow_exception(first_error);
    }
}

}  // namespace datazoo::link::node
