#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>

#include "datazoo/link/core/clock.hpp"
#include "datazoo/link/core/crypto.hpp"
#include "datazoo/link/node/http_client.hpp"
#include "datazoo/link/node/enrollment_store.hpp"
#include "datazoo/link/node/replay_ledger.hpp"

namespace datazoo::link::node {
namespace core = ::datazoo::link::core;

struct PairingClaimRequest {
    // Preferred out-of-band pairing link/QR (epl-pair://v2?origin=...&code=...&secret=...&root=...)
    // carrying a 128-bit single-use secret and the gateway's offline trust_root_thumbprint.
    std::string pairing_string;
    std::string gateway_origin;  // Must be https:// (http:// only with allow_insecure_transport on loopback)
    std::string code;            // e.g. "EPL-XXXX-XXXX"
    // Optional explicit out-of-band secret (raw bytes, >= 16 bytes) & trust root thumbprint
    // when not supplied via pairing_string.
    std::string pair_secret_raw;
    std::string trust_root_thumbprint;
    std::string host;
    std::string sap_sid;
    std::string sap_client;
    std::string outpost_version;
    std::string ca_bundle_path;
    int timeout_ms = 15000;
};

struct PairingClientConfig {
    // Strictly false by default! When true, permits http:// / ws:// ONLY for loopback hosts.
    bool allow_insecure_transport = false;
    // Independently authenticated offline trust root thumbprints (compiled-in SaaS pin or
    // admin-configured pin). If non-empty, any pairing_string root MUST match this set!
    std::set<std::string> pinned_root_thumbprints;
    // Optional explicit hostnames allowed for link_url beyond gateway_origin's host (e.g. shards).
    std::set<std::string> allowed_link_hosts;
    // Optional kill-switch hook invoked first during unpair() (e.g. stops active RelayLinkClient).
    std::function<void()> on_unpair;
};

// Local confirmation summary shown to operator before activation is allowed.
struct PendingPairing {
    std::string pairing_id;
    std::string gateway_origin;
    std::string tenant_id;
    std::string org_name;
    std::string admin_display;
    std::string sas;  // 6-digit deterministic pubkey + trust-root bound SAS
    std::string trust_root_thumbprint;
    std::string outpost_pubkey_kid;
    bool mutual_hmac_verified = false;
    bool local_confirmed = false;
};

// 3-step cloud pairing client with a HARD local confirmation gate:
//   1. claim()         -> POST /pair/claim, recomputes & verifies pubkey-bound 6-digit SAS
//   2. confirm_local() -> explicit local operator approval after inspecting (origin, org, admin, sas)
//   3. collect()       -> key-signed idempotent POST /pair/collect, pins bundle iss == origin, persists
//   unpair()           -> calls on_unpair hook, retires (tenant_id, outpost_id, gen), clears ledgers, wipes enrollment
class PairingClient {
public:
    PairingClient(std::shared_ptr<IHttpClient> http_client,
                  std::shared_ptr<IEnrollmentStore> enrollment_store,
                  std::shared_ptr<IReplayLedger> replay_ledger,
                  std::shared_ptr<core::IClock> clock = nullptr,
                  std::shared_ptr<IReplayLedger> approval_ledger = nullptr,
                  PairingClientConfig config = {});

    ~PairingClient();

    // Step 1: Claims pairing code, generates fresh P-256 keypair + nonce_c, verifies SAS.
    // Does NOT persist or activate enrollment!
    PendingPairing claim(const PairingClaimRequest& req);

    // Returns current pending pairing (if any).
    std::optional<PendingPairing> pending() const;

    // Step 2: Explicit local operator confirmation gate.
    // Constant-time checks expected_sas matches the computed SAS.
    void confirm_local(std::string_view pairing_id, std::string_view expected_sas);

    // Rejects/cancels any pending pairing and cleanses the ephemeral keypair.
    void reject_local();

    // Step 3: Key-signed idempotent collect.
    // REFUSES to run unless confirm_local() succeeded first!
    // Guards against concurrent unpair()/reject_local() via monotonic pairing_epoch_.
    CloudEnrollment collect(int timeout_ms = 15000);

    // Kill switch: runs on_unpair hook, attempts every wipe step independently even if
    // the enrollment file is corrupt or a ledger throws, and propagates the first error.
    void unpair();

private:
    struct PendingState {
        PendingPairing info;
        uint64_t epoch = 0;
        std::string code;
        std::string nonce_c;
        std::string nonce_g;
        std::string privkey_pem;
        std::string pair_secret_raw;
        std::string pubkey_thumbprint;
        std::set<std::string> pinned_root_thumbprints;
        std::string ca_bundle_path;
    };

    std::shared_ptr<IHttpClient> http_;
    std::shared_ptr<IEnrollmentStore> store_;
    std::shared_ptr<IReplayLedger> replay_ledger_;
    std::shared_ptr<IReplayLedger> approval_ledger_;
    std::shared_ptr<core::IClock> clock_;
    PairingClientConfig cfg_;

    mutable std::mutex mu_;
    uint64_t pairing_epoch_ = 0;
    std::optional<PendingState> pending_;
};

}  // namespace datazoo::link::node
