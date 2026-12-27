#pragma once

#include <cstdint>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "datazoo/link/core/trust_bundle.hpp"

namespace datazoo::link::node {
namespace core = ::datazoo::link::core;

struct CloudEnrollment {
    std::string gateway_origin;
    std::string link_url;
    std::string tenant_id;
    std::string org_name;
    std::string outpost_id;
    uint64_t enrollment_gen = 0;
    std::string account_issuer;
    std::string owner_sub;            // Immutable cloud user ID (NEVER email!)
    std::string outpost_privkey_pem;  // Secret P-256 private key PEM; never logged!
    core::TrustBundle trust_bundle;
    bool active = false;
};

// Strictly validates enrollment fields & trust bundle.
// Requires https:// for gateway_origin and wss:// for link_url by default;
// allow_insecure_transport=true permits http:// / ws:// ONLY for loopback hosts.
void validate_enrollment(const CloudEnrollment& enrollment,
                         bool require_private_key = true,
                         bool allow_insecure_transport = false);

// Overwrites private key PEM and clears sensitive fields.
void cleanse_enrollment(CloudEnrollment& enrollment) noexcept;

// Full serialization (for encrypted/protected persistent stores such as state.duckdb).
nlohmann::json enrollment_to_json(const CloudEnrollment& enrollment,
                                  bool include_private_key = true,
                                  bool allow_insecure_transport = false);
CloudEnrollment enrollment_from_json(const nlohmann::json& j,
                                     bool require_private_key = true,
                                     bool allow_insecure_transport = false);

// TrustBundle JSON serialization helpers.
nlohmann::json trust_bundle_to_json(const core::TrustBundle& bundle);
core::TrustBundle trust_bundle_from_json(const nlohmann::json& j);

// Redacted serialization guaranteed NEVER to include outpost_privkey_pem.
nlohmann::json enrollment_to_redacted_json(const CloudEnrollment& enrollment);

// Safe single-line summary string for logs (never contains private key material).
std::string redact_enrollment_summary(const CloudEnrollment& enrollment);

class IEnrollmentStore {
public:
    virtual ~IEnrollmentStore() = default;
    virtual std::optional<CloudEnrollment> load() const = 0;
    virtual void save_atomic(const CloudEnrollment& enrollment) = 0;
    virtual void update_trust_bundle_atomic(const core::TrustBundle& bundle) = 0;
    virtual void wipe_atomic() = 0;  // Unpair: deletes enrollment & verifies removal + dir fsync
};

// Thread-safe in-memory store for unit tests.
class InMemoryEnrollmentStore final : public IEnrollmentStore {
public:
    explicit InMemoryEnrollmentStore(bool allow_insecure_transport = false)
        : allow_insecure_(allow_insecure_transport) {}

    std::optional<CloudEnrollment> load() const override;
    void save_atomic(const CloudEnrollment& enrollment) override;
    void update_trust_bundle_atomic(const core::TrustBundle& bundle) override;
    void wipe_atomic() override;

private:
    bool allow_insecure_;
    mutable std::mutex mu_;
    std::optional<CloudEnrollment> current_;
};

// Thread-safe file-backed store using atomic temp-file write + fsync + rename
// (0600 POSIX / owner+SYSTEM DACL Windows) and parent-dir fsync on save & wipe.
class FileEnrollmentStore final : public IEnrollmentStore {
public:
    explicit FileEnrollmentStore(std::string file_path,
                                 bool allow_insecure_transport = false);

    std::optional<CloudEnrollment> load() const override;
    void save_atomic(const CloudEnrollment& enrollment) override;
    void update_trust_bundle_atomic(const core::TrustBundle& bundle) override;
    void wipe_atomic() override;

    const std::string& path() const noexcept { return path_; }

private:
    void write_atomic_locked(const CloudEnrollment& enrollment) const;

    std::string path_;
    bool allow_insecure_;
    mutable std::mutex mu_;
};

}  // namespace datazoo::link::node
