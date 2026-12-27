#include "datazoo/link/node/replay_ledger.hpp"

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <limits>
#include <nlohmann/json.hpp>
#include <string>

#include "datazoo/link/core/canonical_json.hpp"
#include "datazoo/link/core/crypto.hpp"
#include "datazoo/link/core/errors.hpp"

#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <io.h>
#include <windows.h>
#endif

namespace datazoo::link::node {
namespace core = ::datazoo::link::core;

namespace {

bool valid_key(std::string_view issuer, uint64_t enrollment_gen, std::string_view jti) noexcept {
    return !issuer.empty() && enrollment_gen > 0 && !jti.empty();
}

bool read_checked_i64(const nlohmann::json& j, const char* key, int64_t& out) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) return false;
    if (it->is_number_unsigned()) {
        uint64_t u = it->get<uint64_t>();
        if (u > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return false;
        out = static_cast<int64_t>(u);
        return true;
    }
    out = it->get<int64_t>();
    return true;
}

bool read_checked_u64(const nlohmann::json& j, const char* key, uint64_t& out) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) return false;
    if (it->is_number_unsigned()) {
        out = it->get<uint64_t>();
        return true;
    }
    int64_t v = it->get<int64_t>();
    if (v < 0) return false;
    out = static_cast<uint64_t>(v);
    return true;
}

#ifndef _WIN32
struct FdGuard {
    int fd = -1;
    explicit FdGuard(int f = -1) : fd(f) {}
    ~FdGuard() {
        if (fd >= 0) ::close(fd);
    }
    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;
    int release() noexcept {
        int r = fd;
        fd = -1;
        return r;
    }
    int get() const noexcept { return fd; }
    int close_checked() noexcept {
        if (fd < 0) return 0;
        int rc = ::close(fd);
        fd = -1;
        return rc;
    }
};

struct FileLockGuard {
    FdGuard fd;
    explicit FileLockGuard(const std::string& lock_path) {
        namespace fs = std::filesystem;
        fs::path lp(lock_path);
        if (lp.has_parent_path() && !lp.parent_path().empty()) {
            std::error_code ec;
            fs::create_directories(lp.parent_path(), ec);
        }
        int raw = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
        if (raw < 0) {
            throw core::Error(core::ErrorCode::IoError,
                              "replay_ledger: failed to open lock file");
        }
        fd.fd = raw;
        struct stat st {};
        if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode)) {
            throw core::Error(core::ErrorCode::IoError,
                              "replay_ledger: lock file must be a regular file");
        }
        while (::flock(fd.get(), LOCK_EX) != 0) {
            if (errno != EINTR) {
                throw core::Error(core::ErrorCode::IoError,
                                  "replay_ledger: failed to acquire file lock");
            }
        }
    }
    ~FileLockGuard() {
        if (fd.get() >= 0) {
            (void)::flock(fd.get(), LOCK_UN);
        }
    }
};

void fsync_parent_dir(const std::filesystem::path& target) {
    namespace fs = std::filesystem;
    fs::path dir = target.has_parent_path() && !target.parent_path().empty()
                       ? target.parent_path()
                       : fs::path(".");
    FdGuard dfd(::open(dir.c_str(), O_RDONLY | O_DIRECTORY));
    if (dfd.get() < 0) {
        throw core::Error(core::ErrorCode::IoError,
                          "replay_ledger: failed to open parent dir for fsync");
    }
    if (::fsync(dfd.get()) != 0) {
        throw core::Error(core::ErrorCode::IoError,
                          "replay_ledger: parent dir fsync failed");
    }
}
#else
struct HandleGuard {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit HandleGuard(HANDLE handle = INVALID_HANDLE_VALUE) : h(handle) {}
    ~HandleGuard() {
        if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
    }
    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;
    HANDLE get() const noexcept { return h; }
    void close() noexcept {
        if (h != INVALID_HANDLE_VALUE) {
            ::CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
        }
    }
};

struct FileLockGuard {
    HandleGuard h;
    explicit FileLockGuard(const std::string& lock_path) {
        namespace fs = std::filesystem;
        fs::path lp(lock_path);
        if (lp.has_parent_path() && !lp.parent_path().empty()) {
            std::error_code ec;
            fs::create_directories(lp.parent_path(), ec);
        }
        HANDLE raw = ::CreateFileA(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (raw == INVALID_HANDLE_VALUE) {
            throw core::Error(core::ErrorCode::IoError,
                              "replay_ledger: failed to open lock file");
        }
        h.h = raw;
        OVERLAPPED ov{};
        if (!::LockFileEx(h.get(), LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &ov)) {
            throw core::Error(core::ErrorCode::IoError,
                              "replay_ledger: failed to acquire file lock");
        }
    }
    ~FileLockGuard() {
        if (h.get() != INVALID_HANDLE_VALUE) {
            OVERLAPPED ov{};
            (void)::UnlockFileEx(h.get(), 0, 1, 0, &ov);
        }
    }
};
#endif

void write_atomic_file_0600(const std::string& path, const std::string& bytes) {
    namespace fs = std::filesystem;
    fs::path target(path);
    if (target.has_parent_path() && !target.parent_path().empty()) {
        std::error_code ec;
        fs::create_directories(target.parent_path(), ec);
    }
    const std::string tmp = path + ".tmp." + core::rand_hex(8);

#ifndef _WIN32
    {
        FdGuard fd(::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600));
        if (fd.get() < 0) {
            throw core::Error(core::ErrorCode::IoError,
                              "replay_ledger: failed to create temp file");
        }
        size_t written = 0;
        while (written < bytes.size()) {
            ssize_t n = ::write(fd.get(), bytes.data() + written, bytes.size() - written);
            if (n < 0) {
                if (errno == EINTR) continue;
                ::unlink(tmp.c_str());
                throw core::Error(core::ErrorCode::IoError,
                                  "replay_ledger: failed to write temp file");
            }
            written += static_cast<size_t>(n);
        }
        if (::fsync(fd.get()) != 0) {
            ::unlink(tmp.c_str());
            throw core::Error(core::ErrorCode::IoError, "replay_ledger: fsync failed");
        }
        if (fd.close_checked() != 0) {
            ::unlink(tmp.c_str());
            throw core::Error(core::ErrorCode::IoError, "replay_ledger: close failed");
        }
    }
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        throw core::Error(core::ErrorCode::IoError, "replay_ledger: atomic rename failed");
    }
    fsync_parent_dir(target);
#else
    {
        HandleGuard h(::CreateFileA(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                    FILE_ATTRIBUTE_NORMAL, nullptr));
        if (h.get() == INVALID_HANDLE_VALUE) {
            throw core::Error(core::ErrorCode::IoError,
                              "replay_ledger: failed to create temp file");
        }
        DWORD written = 0;
        if (!::WriteFile(h.get(), bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) ||
            written != bytes.size()) {
            ::DeleteFileA(tmp.c_str());
            throw core::Error(core::ErrorCode::IoError,
                              "replay_ledger: failed to write temp file");
        }
        if (!::FlushFileBuffers(h.get())) {
            ::DeleteFileA(tmp.c_str());
            throw core::Error(core::ErrorCode::IoError, "replay_ledger: flush failed");
        }
        h.close();
    }
    if (!::MoveFileExA(tmp.c_str(), path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ::DeleteFileA(tmp.c_str());
        throw core::Error(core::ErrorCode::IoError, "replay_ledger: atomic rename failed");
    }
#endif
}

std::string read_regular_file_if_exists(const std::string& path, bool& exists) {
    exists = false;
#ifndef _WIN32
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
        if (errno == ENOENT) return {};
        throw core::Error(core::ErrorCode::IoError, "replay_ledger: stat failed");
    }
    if (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
        throw core::Error(core::ErrorCode::IoError,
                          "replay_ledger: refusing non-regular or symlink file");
    }
    if (static_cast<uint64_t>(st.st_size) > kMaxReplayFileBytes) {
        throw core::Error(core::ErrorCode::PayloadTooLarge,
                          "replay_ledger: persisted file exceeds size cap");
    }
    FdGuard fd(::open(path.c_str(), O_RDONLY | O_NOFOLLOW));
    if (fd.get() < 0) {
        if (errno == ENOENT) return {};
        throw core::Error(core::ErrorCode::IoError, "replay_ledger: open failed");
    }
    exists = true;
    std::string out;
    char buf[8192];
    for (;;) {
        ssize_t n = ::read(fd.get(), buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            throw core::Error(core::ErrorCode::IoError, "replay_ledger: read failed");
        }
        if (n == 0) break;
        if (out.size() + static_cast<size_t>(n) > kMaxReplayFileBytes) {
            throw core::Error(core::ErrorCode::PayloadTooLarge,
                              "replay_ledger: persisted file exceeds size cap");
        }
        out.append(buf, static_cast<size_t>(n));
    }
    return out;
#else
    DWORD attrs = ::GetFileAttributesA(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD err = ::GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            return {};
        }
        throw core::Error(core::ErrorCode::IoError, "replay_ledger: stat failed");
    }
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        throw core::Error(core::ErrorCode::IoError,
                          "replay_ledger: refusing reparse point file");
    }
    HandleGuard h(::CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (h.get() == INVALID_HANDLE_VALUE) {
        DWORD err = ::GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            return {};
        }
        throw core::Error(core::ErrorCode::IoError, "replay_ledger: open failed");
    }
    exists = true;
    std::string out;
    char buf[8192];
    DWORD n = 0;
    while (::ReadFile(h.get(), buf, sizeof(buf), &n, nullptr) && n > 0) {
        if (out.size() + n > kMaxReplayFileBytes) {
            throw core::Error(core::ErrorCode::PayloadTooLarge,
                              "replay_ledger: persisted file exceeds size cap");
        }
        out.append(buf, n);
    }
    return out;
#endif
}

}  // namespace

std::string make_enrollment_scope(std::string_view tenant_id, std::string_view outpost_id) {
    return std::to_string(tenant_id.size()) + ":" + std::string(tenant_id) + "|" +
           std::to_string(outpost_id.size()) + ":" + std::string(outpost_id);
}

size_t IReplayLedger::prune_past_skew(int64_t now_ms, int64_t skew_ms) {
    if (skew_ms < 0) skew_ms = 0;
    int64_t cutoff = (now_ms < std::numeric_limits<int64_t>::min() + skew_ms)
                         ? std::numeric_limits<int64_t>::min()
                         : (now_ms - skew_ms);
    return prune_expired(cutoff);
}

// ---- InMemoryReplayLedger --------------------------------------------------

bool InMemoryReplayLedger::reserve(std::string_view issuer,
                                   uint64_t enrollment_gen,
                                   std::string_view jti,
                                   int64_t expires_at_ms) {
    return reserve_for_scope({}, issuer, enrollment_gen, jti, expires_at_ms);
}

bool InMemoryReplayLedger::reserve_for_scope(std::string_view scope,
                                             std::string_view issuer,
                                             uint64_t enrollment_gen,
                                             std::string_view jti,
                                             int64_t expires_at_ms) {
    if (!valid_key(issuer, enrollment_gen, jti)) {
        return false;
    }
    std::lock_guard<std::mutex> lk(mu_);
    if (enrollment_gen <= retired_through_gen_) {
        return false;
    }
    if (!scope.empty()) {
        if (auto it = retired_by_scope_.find(std::string(scope)); it != retired_by_scope_.end()) {
            if (enrollment_gen <= it->second) return false;
        }
    }
    Key key(std::string(issuer), enrollment_gen, std::string(jti));
    if (entries_.find(key) != entries_.end()) {
        return false;
    }
    if (entries_.size() >= max_entries_) {
        const int64_t now_ms = clock_->now_ms();
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->second <= now_ms) {
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
        if (entries_.size() >= max_entries_) {
            return false;  // Fail closed when replay ledger is genuinely full!
        }
    }
    return entries_.emplace(std::move(key), expires_at_ms).second;
}

void InMemoryReplayLedger::retire_generation(uint64_t enrollment_gen) {
    std::lock_guard<std::mutex> lk(mu_);
    if (enrollment_gen > retired_through_gen_) {
        retired_through_gen_ = enrollment_gen;
    }
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (std::get<1>(it->first) <= retired_through_gen_) {
            it = entries_.erase(it);
        } else {
            ++it;
        }
    }
}

void InMemoryReplayLedger::retire_scope(std::string_view scope, uint64_t enrollment_gen) {
    if (scope.empty()) {
        retire_generation(enrollment_gen);
        return;
    }
    std::lock_guard<std::mutex> lk(mu_);
    auto& wm = retired_by_scope_[std::string(scope)];
    if (enrollment_gen > wm) {
        wm = enrollment_gen;
    }
}

bool InMemoryReplayLedger::is_generation_retired(uint64_t enrollment_gen) const {
    std::lock_guard<std::mutex> lk(mu_);
    return enrollment_gen == 0 || enrollment_gen <= retired_through_gen_;
}

bool InMemoryReplayLedger::is_scope_retired(std::string_view scope, uint64_t enrollment_gen) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (enrollment_gen == 0 || enrollment_gen <= retired_through_gen_) {
        return true;
    }
    if (!scope.empty()) {
        if (auto it = retired_by_scope_.find(std::string(scope)); it != retired_by_scope_.end()) {
            return enrollment_gen <= it->second;
        }
    }
    return false;
}

size_t InMemoryReplayLedger::prune_expired(int64_t cutoff_ms) {
    std::lock_guard<std::mutex> lk(mu_);
    size_t removed = 0;
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->second <= cutoff_ms) {
            it = entries_.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    return removed;
}

void InMemoryReplayLedger::clear() {
    std::lock_guard<std::mutex> lk(mu_);
    entries_.clear();
}

size_t InMemoryReplayLedger::size() const {
    std::lock_guard<std::mutex> lk(mu_);
    return entries_.size();
}

// ---- FileReplayLedger ------------------------------------------------------

FileReplayLedger::FileReplayLedger(std::string file_path,
                                   size_t max_entries,
                                   std::shared_ptr<core::IClock> clock)
    : path_(std::move(file_path)),
      lock_path_(path_ + ".lock"),
      max_entries_(max_entries),
      clock_(clock ? std::move(clock) : core::make_system_clock()) {
    if (path_.empty()) {
        throw core::Error(core::ErrorCode::InvalidArgument,
                          "replay_ledger: file path must not be empty");
    }
    std::lock_guard<std::mutex> lk(mu_);
    FileLockGuard flock(lock_path_);
    load_locked();
}

bool FileReplayLedger::is_scope_retired_unlocked(std::string_view scope,
                                                 uint64_t enrollment_gen) const {
    if (enrollment_gen == 0 || enrollment_gen <= retired_through_gen_) {
        return true;
    }
    if (!scope.empty()) {
        if (auto it = retired_by_scope_.find(std::string(scope)); it != retired_by_scope_.end()) {
            return enrollment_gen <= it->second;
        }
    }
    return false;
}

void FileReplayLedger::load_locked() {
    entries_.clear();
    retired_by_scope_.clear();
    retired_through_gen_ = 0;

    bool exists = false;
    std::string raw = read_regular_file_if_exists(path_, exists);
    if (!exists) {
        return;
    }
    if (raw.empty()) {
        throw core::Error(core::ErrorCode::MalformedInput,
                          "replay_ledger: existing persisted file is empty/corrupt");
    }
    auto parsed = core::parse_strict_json(raw);
    if (!parsed.has_value() || !parsed->is_object()) {
        throw core::Error(core::ErrorCode::MalformedInput,
                          "replay_ledger: corrupt, oversized-depth, or duplicate-key persisted JSON");
    }
    nlohmann::json j = std::move(*parsed);
    if (j.contains("retired_through_gen") &&
        !read_checked_u64(j, "retired_through_gen", retired_through_gen_)) {
        throw core::Error(core::ErrorCode::MalformedInput,
                          "replay_ledger: invalid retired_through_gen");
    }
    if (auto it = j.find("retired_by_scope"); it != j.end()) {
        if (!it->is_object()) {
            throw core::Error(core::ErrorCode::MalformedInput,
                              "replay_ledger: retired_by_scope must be object");
        }
        for (auto sit = it->begin(); sit != it->end(); ++sit) {
            if (sit.key().empty() || !sit.value().is_number_unsigned()) {
                throw core::Error(core::ErrorCode::MalformedInput,
                                  "replay_ledger: invalid retired_by_scope entry");
            }
            retired_by_scope_[sit.key()] = sit.value().get<uint64_t>();
        }
    }
    if (auto it = j.find("entries"); it != j.end()) {
        if (!it->is_array()) {
            throw core::Error(core::ErrorCode::MalformedInput,
                              "replay_ledger: entries must be array");
        }
        for (const auto& item : *it) {
            uint64_t gen = 0;
            int64_t exp_ms = 0;
            if (!item.is_object() ||
                !item.contains("iss") || !item["iss"].is_string() ||
                !read_checked_u64(item, "gen", gen) ||
                !item.contains("jti") || !item["jti"].is_string() ||
                !read_checked_i64(item, "exp_ms", exp_ms)) {
                throw core::Error(core::ErrorCode::MalformedInput,
                                  "replay_ledger: malformed entry in persisted file");
            }
            std::string iss = item["iss"].get<std::string>();
            std::string jti = item["jti"].get<std::string>();
            if (!valid_key(iss, gen, jti)) {
                throw core::Error(core::ErrorCode::MalformedInput,
                                  "replay_ledger: invalid key in persisted file");
            }
            entries_.emplace(Key(std::move(iss), gen, std::move(jti)), exp_ms);
        }
    }
}

void FileReplayLedger::persist_locked() const {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& [k, exp_ms] : entries_) {
        arr.push_back({
            {"iss", std::get<0>(k)},
            {"gen", std::get<1>(k)},
            {"jti", std::get<2>(k)},
            {"exp_ms", exp_ms},
        });
    }
    nlohmann::json scopes = nlohmann::json::object();
    for (const auto& [sc, wm] : retired_by_scope_) {
        scopes[sc] = wm;
    }
    nlohmann::json root = {
        {"version", 1},
        {"retired_through_gen", retired_through_gen_},
        {"retired_by_scope", std::move(scopes)},
        {"entries", std::move(arr)},
    };
    std::string serialized = root.dump();
    if (serialized.size() > kMaxReplayFileBytes) {
        throw core::Error(core::ErrorCode::PayloadTooLarge,
                          "replay_ledger: serialized file exceeds kMaxReplayFileBytes cap");
    }
    write_atomic_file_0600(path_, serialized);
}

bool FileReplayLedger::reserve(std::string_view issuer,
                               uint64_t enrollment_gen,
                               std::string_view jti,
                               int64_t expires_at_ms) {
    return reserve_for_scope({}, issuer, enrollment_gen, jti, expires_at_ms);
}

bool FileReplayLedger::reserve_for_scope(std::string_view scope,
                                         std::string_view issuer,
                                         uint64_t enrollment_gen,
                                         std::string_view jti,
                                         int64_t expires_at_ms) {
    if (!valid_key(issuer, enrollment_gen, jti)) {
        return false;
    }
    std::lock_guard<std::mutex> lk(mu_);
    FileLockGuard flock(lock_path_);
    load_locked();
    if (is_scope_retired_unlocked(scope, enrollment_gen)) {
        return false;
    }
    Key key(std::string(issuer), enrollment_gen, std::string(jti));
    if (entries_.find(key) != entries_.end()) {
        return false;
    }
    if (entries_.size() >= max_entries_) {
        const int64_t now_ms = clock_->now_ms();
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->second <= now_ms) {
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
        if (entries_.size() >= max_entries_) {
            return false;  // Fail closed when replay ledger is genuinely full!
        }
    }
    auto [it, inserted] = entries_.emplace(key, expires_at_ms);
    if (!inserted) return false;
    try {
        persist_locked();
    } catch (const core::Error& e) {
        if (e.code() == core::ErrorCode::PayloadTooLarge) {
            // Prune expired entries and retry once before failing closed.
            const int64_t now_ms = clock_->now_ms();
            for (auto pit = entries_.begin(); pit != entries_.end();) {
                if (pit->second <= now_ms) {
                    pit = entries_.erase(pit);
                } else {
                    ++pit;
                }
            }
            try {
                persist_locked();
                return true;
            } catch (const core::Error& e2) {
                if (e2.code() == core::ErrorCode::PayloadTooLarge) {
                    entries_.erase(key);
                    return false;
                }
                entries_.erase(key);
                throw;
            }
        }
        entries_.erase(it);
        throw;
    } catch (...) {
        entries_.erase(it);
        throw;
    }
    return true;
}

void FileReplayLedger::retire_generation(uint64_t enrollment_gen) {
    std::lock_guard<std::mutex> lk(mu_);
    FileLockGuard flock(lock_path_);
    load_locked();
    if (enrollment_gen > retired_through_gen_) {
        retired_through_gen_ = enrollment_gen;
    }
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (std::get<1>(it->first) <= retired_through_gen_) {
            it = entries_.erase(it);
        } else {
            ++it;
        }
    }
    persist_locked();
}

void FileReplayLedger::retire_scope(std::string_view scope, uint64_t enrollment_gen) {
    if (scope.empty()) {
        retire_generation(enrollment_gen);
        return;
    }
    std::lock_guard<std::mutex> lk(mu_);
    FileLockGuard flock(lock_path_);
    load_locked();
    auto& wm = retired_by_scope_[std::string(scope)];
    if (enrollment_gen > wm) {
        wm = enrollment_gen;
    }
    persist_locked();
}

bool FileReplayLedger::is_generation_retired(uint64_t enrollment_gen) const {
    std::lock_guard<std::mutex> lk(mu_);
    FileLockGuard flock(lock_path_);
    const_cast<FileReplayLedger*>(this)->load_locked();
    return enrollment_gen == 0 || enrollment_gen <= retired_through_gen_;
}

bool FileReplayLedger::is_scope_retired(std::string_view scope, uint64_t enrollment_gen) const {
    std::lock_guard<std::mutex> lk(mu_);
    FileLockGuard flock(lock_path_);
    const_cast<FileReplayLedger*>(this)->load_locked();
    return is_scope_retired_unlocked(scope, enrollment_gen);
}

size_t FileReplayLedger::prune_expired(int64_t cutoff_ms) {
    std::lock_guard<std::mutex> lk(mu_);
    FileLockGuard flock(lock_path_);
    load_locked();
    size_t removed = 0;
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->second <= cutoff_ms) {
            it = entries_.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    if (removed > 0) {
        persist_locked();
    }
    return removed;
}

void FileReplayLedger::clear() {
    std::lock_guard<std::mutex> lk(mu_);
    FileLockGuard flock(lock_path_);
    load_locked();
    entries_.clear();
    persist_locked();
}

size_t FileReplayLedger::size() const {
    std::lock_guard<std::mutex> lk(mu_);
    FileLockGuard flock(lock_path_);
    const_cast<FileReplayLedger*>(this)->load_locked();
    return entries_.size();
}

}  // namespace datazoo::link::node
