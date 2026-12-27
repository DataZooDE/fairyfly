#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <tuple>

#include "datazoo/link/core/clock.hpp"

namespace datazoo::link::node {
namespace core = ::datazoo::link::core;

inline constexpr size_t kDefaultMaxReplayEntries = 100000;
inline constexpr size_t kMaxReplayFileBytes = 16u << 20;  // 16 MiB safety cap

// Builds an unambiguous length-prefixed scope key for (tenant_id, outpost_id).
std::string make_enrollment_scope(std::string_view tenant_id, std::string_view outpost_id);

// Durable replay-protection ledger for datazoo-link+jwt assertions and datazoo-link-approval+jwt v2 nonces.
// Concrete backends include InMemoryReplayLedger (unit tests), FileReplayLedger (standalone
// restart-safe durability with inter-process file locking), and Outpost's state.duckdb adapter.
class IReplayLedger {
public:
    virtual ~IReplayLedger() = default;

    // Atomic insert-if-absent BEFORE dispatch.
    // Returns false on duplicate (issuer, enrollment_gen, jti), empty issuer/jti,
    // enrollment_gen == 0, ledger capacity exceeded, or retired enrollment_gen.
    virtual bool reserve(std::string_view issuer,
                         uint64_t enrollment_gen,
                         std::string_view jti,
                         int64_t expires_at_ms) = 0;

    // Scoped reserve checking retired watermark for (tenant_id, outpost_id) scope as well.
    virtual bool reserve_for_scope(std::string_view scope,
                                   std::string_view issuer,
                                   uint64_t enrollment_gen,
                                   std::string_view jti,
                                   int64_t expires_at_ms) = 0;

    // Permanently retires all enrollment generations <= enrollment_gen globally (legacy).
    virtual void retire_generation(uint64_t enrollment_gen) = 0;

    // Permanently retires generations <= enrollment_gen ONLY for the given (tenant_id, outpost_id)
    // scope so re-pairing with a fresh outpost_id at gen=1 is never bricked.
    virtual void retire_scope(std::string_view scope, uint64_t enrollment_gen) = 0;

    // Returns true if enrollment_gen has been retired globally.
    virtual bool is_generation_retired(uint64_t enrollment_gen) const = 0;

    // Returns true if enrollment_gen has been retired for the given scope (or globally).
    virtual bool is_scope_retired(std::string_view scope, uint64_t enrollment_gen) const = 0;

    // Removes entries with expires_at_ms <= cutoff_ms. Returns count removed.
    virtual size_t prune_expired(int64_t cutoff_ms) = 0;

    // Wipes all stored jti entries (preserves retired generation watermarks).
    virtual void clear() = 0;

    // Number of active stored entries.
    virtual size_t size() const = 0;

    // Alias matching try_reserve() call sites.
    bool try_reserve(std::string_view issuer,
                     uint64_t enrollment_gen,
                     std::string_view jti,
                     int64_t expires_at_ms) {
        return reserve(issuer, enrollment_gen, jti, expires_at_ms);
    }

    // Prunes entries strictly past exp + skew grace (expires_at_ms <= now_ms - skew_ms).
    size_t prune_past_skew(int64_t now_ms, int64_t skew_ms);
};

// Thread-safe in-memory IReplayLedger for fast unit tests.
class InMemoryReplayLedger final : public IReplayLedger {
public:
    explicit InMemoryReplayLedger(size_t max_entries = kDefaultMaxReplayEntries,
                                  std::shared_ptr<core::IClock> clock = nullptr)
        : max_entries_(max_entries),
          clock_(clock ? std::move(clock) : core::make_system_clock()) {}

    bool reserve(std::string_view issuer,
                 uint64_t enrollment_gen,
                 std::string_view jti,
                 int64_t expires_at_ms) override;

    bool reserve_for_scope(std::string_view scope,
                           std::string_view issuer,
                           uint64_t enrollment_gen,
                           std::string_view jti,
                           int64_t expires_at_ms) override;

    void retire_generation(uint64_t enrollment_gen) override;
    void retire_scope(std::string_view scope, uint64_t enrollment_gen) override;
    bool is_generation_retired(uint64_t enrollment_gen) const override;
    bool is_scope_retired(std::string_view scope, uint64_t enrollment_gen) const override;
    size_t prune_expired(int64_t cutoff_ms) override;
    void clear() override;
    size_t size() const override;

private:
    using Key = std::tuple<std::string, uint64_t, std::string>;
    size_t max_entries_;
    std::shared_ptr<core::IClock> clock_;
    mutable std::mutex mu_;
    std::map<Key, int64_t> entries_;
    std::map<std::string, uint64_t> retired_by_scope_;
    uint64_t retired_through_gen_ = 0;
};

// Thread-safe AND inter-process-safe file-backed durable IReplayLedger using zero external
// dependencies (flock/LockFileEx + reload-under-lock + atomic 0600 temp-file write + fsync +
// rename + parent-dir fsync). Survives process close/reopen to block replay across restarts.
class FileReplayLedger final : public IReplayLedger {
public:
    explicit FileReplayLedger(std::string file_path,
                              size_t max_entries = kDefaultMaxReplayEntries,
                              std::shared_ptr<core::IClock> clock = nullptr);

    bool reserve(std::string_view issuer,
                 uint64_t enrollment_gen,
                 std::string_view jti,
                 int64_t expires_at_ms) override;

    bool reserve_for_scope(std::string_view scope,
                           std::string_view issuer,
                           uint64_t enrollment_gen,
                           std::string_view jti,
                           int64_t expires_at_ms) override;

    void retire_generation(uint64_t enrollment_gen) override;
    void retire_scope(std::string_view scope, uint64_t enrollment_gen) override;
    bool is_generation_retired(uint64_t enrollment_gen) const override;
    bool is_scope_retired(std::string_view scope, uint64_t enrollment_gen) const override;
    size_t prune_expired(int64_t cutoff_ms) override;
    void clear() override;
    size_t size() const override;

    const std::string& path() const noexcept { return path_; }

private:
    using Key = std::tuple<std::string, uint64_t, std::string>;

    void load_locked();
    void persist_locked() const;
    bool is_scope_retired_unlocked(std::string_view scope, uint64_t enrollment_gen) const;

    std::string path_;
    std::string lock_path_;
    size_t max_entries_;
    std::shared_ptr<core::IClock> clock_;
    mutable std::mutex mu_;
    std::map<Key, int64_t> entries_;
    std::map<std::string, uint64_t> retired_by_scope_;
    uint64_t retired_through_gen_ = 0;
};

}  // namespace datazoo::link::node
