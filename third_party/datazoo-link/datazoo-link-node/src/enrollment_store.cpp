#include "datazoo/link/node/enrollment_store.hpp"

#include <cerrno>
#include <filesystem>
#include <limits>
#include <sstream>

#include "datazoo/link/core/canonical_json.hpp"
#include "datazoo/link/core/crypto.hpp"
#include "datazoo/link/core/errors.hpp"

#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <windows.h>
#include <sddl.h>
#endif

namespace datazoo::link::node {
namespace core = ::datazoo::link::core;

namespace {

inline constexpr size_t kMaxEnrollmentFileBytes = 1u << 20;  // 1 MiB cap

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

std::string require_string(const nlohmann::json& j, const char* key, bool allow_empty = false) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_string()) {
        throw core::Error(core::ErrorCode::MalformedInput,
                          std::string("enrollment: missing/invalid string field ") + key);
    }
    std::string val = it->get<std::string>();
    if (!allow_empty && val.empty()) {
        throw core::Error(core::ErrorCode::MalformedInput,
                          std::string("enrollment: empty field ") + key);
    }
    return val;
}

uint64_t require_u64(const nlohmann::json& j, const char* key) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) {
        throw core::Error(core::ErrorCode::MalformedInput,
                          std::string("enrollment: missing/invalid integer field ") + key);
    }
    if (it->is_number_unsigned()) {
        return it->get<uint64_t>();
    }
    int64_t v = it->get<int64_t>();
    if (v < 0) {
        throw core::Error(core::ErrorCode::MalformedInput,
                          std::string("enrollment: negative integer field ") + key);
    }
    return static_cast<uint64_t>(v);
}

int64_t require_i64(const nlohmann::json& j, const char* key) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) {
        throw core::Error(core::ErrorCode::MalformedInput,
                          std::string("enrollment: missing/invalid integer field ") + key);
    }
    if (it->is_number_unsigned()) {
        uint64_t u = it->get<uint64_t>();
        if (u > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            throw core::Error(core::ErrorCode::MalformedInput,
                              std::string("enrollment: integer overflow in field ") + key);
        }
        return static_cast<int64_t>(u);
    }
    return it->get<int64_t>();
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
    int get() const noexcept { return fd; }
    int close_checked() noexcept {
        if (fd < 0) return 0;
        int rc = ::close(fd);
        fd = -1;
        return rc;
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
                          "enrollment_store: failed to open parent dir for fsync");
    }
    if (::fsync(dfd.get()) != 0) {
        throw core::Error(core::ErrorCode::IoError,
                          "enrollment_store: parent dir fsync failed");
    }
}

struct EnrollmentLockGuard {
    FdGuard fd;
    explicit EnrollmentLockGuard(const std::string& lock_path) {
        namespace fs = std::filesystem;
        fs::path lp(lock_path);
        if (lp.has_parent_path() && !lp.parent_path().empty()) {
            std::error_code ec;
            fs::create_directories(lp.parent_path(), ec);
        }
        int raw = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
        if (raw < 0) {
            throw core::Error(core::ErrorCode::IoError,
                              "enrollment_store: failed to open lock file");
        }
        fd.fd = raw;
        struct stat st {};
        if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode)) {
            throw core::Error(core::ErrorCode::IoError,
                              "enrollment_store: lock file must be regular");
        }
        while (::flock(fd.get(), LOCK_EX) != 0) {
            if (errno != EINTR) {
                throw core::Error(core::ErrorCode::IoError,
                                  "enrollment_store: failed to acquire file lock");
            }
        }
    }
    ~EnrollmentLockGuard() {
        if (fd.get() >= 0) (void)::flock(fd.get(), LOCK_UN);
    }
};
#else
struct EnrollmentLockGuard {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit EnrollmentLockGuard(const std::string& lock_path) {
        namespace fs = std::filesystem;
        fs::path lp(lock_path);
        if (lp.has_parent_path() && !lp.parent_path().empty()) {
            std::error_code ec;
            fs::create_directories(lp.parent_path(), ec);
        }
        h = ::CreateFileA(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                          OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            throw core::Error(core::ErrorCode::IoError,
                              "enrollment_store: failed to open lock file");
        }
        OVERLAPPED ov{};
        if (!::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &ov)) {
            ::CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
            throw core::Error(core::ErrorCode::IoError,
                              "enrollment_store: failed to acquire file lock");
        }
    }
    ~EnrollmentLockGuard() {
        if (h != INVALID_HANDLE_VALUE) {
            OVERLAPPED ov{};
            (void)::UnlockFileEx(h, 0, 1, 0, &ov);
            ::CloseHandle(h);
        }
    }
};
#endif

void write_secret_file_atomic(const std::string& path, const std::string& bytes) {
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
                              "enrollment_store: failed to create temp file");
        }
        size_t written = 0;
        while (written < bytes.size()) {
            ssize_t n = ::write(fd.get(), bytes.data() + written, bytes.size() - written);
            if (n < 0) {
                if (errno == EINTR) continue;
                ::unlink(tmp.c_str());
                throw core::Error(core::ErrorCode::IoError, "enrollment_store: write failed");
            }
            written += static_cast<size_t>(n);
        }
        if (::fsync(fd.get()) != 0) {
            ::unlink(tmp.c_str());
            throw core::Error(core::ErrorCode::IoError, "enrollment_store: fsync failed");
        }
        if (fd.close_checked() != 0) {
            ::unlink(tmp.c_str());
            throw core::Error(core::ErrorCode::IoError, "enrollment_store: close failed");
        }
    }
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        throw core::Error(core::ErrorCode::IoError, "enrollment_store: atomic rename failed");
    }
    fsync_parent_dir(target);
#else
    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    // Protected DACL granting full access ONLY to Owner and LocalSystem.
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorA(
            "D:P(A;;GA;;;OW)(A;;GA;;;SY)", SDDL_REVISION_1, &sd, nullptr)) {
        throw core::Error(core::ErrorCode::IoError,
                          "enrollment_store: failed to build owner-only DACL");
    }
    sa.lpSecurityDescriptor = sd;
    HANDLE h = ::CreateFileA(tmp.c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    ::LocalFree(sd);
    if (h == INVALID_HANDLE_VALUE) {
        throw core::Error(core::ErrorCode::IoError, "enrollment_store: failed to create temp file");
    }
    DWORD written = 0;
    BOOL ok = ::WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
              written == bytes.size() && ::FlushFileBuffers(h);
    ::CloseHandle(h);
    if (!ok) {
        ::DeleteFileA(tmp.c_str());
        throw core::Error(core::ErrorCode::IoError, "enrollment_store: write/flush failed");
    }
    if (!::MoveFileExA(tmp.c_str(), path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ::DeleteFileA(tmp.c_str());
        throw core::Error(core::ErrorCode::IoError, "enrollment_store: atomic rename failed");
    }
#endif
}

std::string read_secret_file(const std::string& path, bool& exists) {
    exists = false;
#ifndef _WIN32
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
        if (errno == ENOENT) return {};
        throw core::Error(core::ErrorCode::IoError, "enrollment_store: stat failed");
    }
    if (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
        throw core::Error(core::ErrorCode::IoError,
                          "enrollment_store: refusing non-regular or symlink file");
    }
    FdGuard fd(::open(path.c_str(), O_RDONLY | O_NOFOLLOW));
    if (fd.get() < 0) {
        if (errno == ENOENT) return {};
        throw core::Error(core::ErrorCode::IoError, "enrollment_store: open failed");
    }
    struct stat fst {};
    if (::fstat(fd.get(), &fst) != 0 || !S_ISREG(fst.st_mode)) {
        throw core::Error(core::ErrorCode::IoError,
                          "enrollment_store: opened descriptor is not a regular file");
    }
    if (static_cast<uint64_t>(fst.st_size) > kMaxEnrollmentFileBytes) {
        throw core::Error(core::ErrorCode::PayloadTooLarge,
                          "enrollment_store: file exceeds max size cap");
    }
    exists = true;
    std::string out;
    char buf[8192];
    for (;;) {
        ssize_t n = ::read(fd.get(), buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            core::cleanse(out);
            throw core::Error(core::ErrorCode::IoError, "enrollment_store: read failed");
        }
        if (n == 0) break;
        if (out.size() + static_cast<size_t>(n) > kMaxEnrollmentFileBytes) {
            core::cleanse(out);
            throw core::Error(core::ErrorCode::PayloadTooLarge,
                              "enrollment_store: file exceeds max size cap");
        }
        out.append(buf, static_cast<size_t>(n));
    }
    return out;
#else
    DWORD attrs = ::GetFileAttributesA(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD err = ::GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return {};
        throw core::Error(core::ErrorCode::IoError, "enrollment_store: stat failed");
    }
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        throw core::Error(core::ErrorCode::IoError,
                          "enrollment_store: refusing reparse point file");
    }
    HANDLE h = ::CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = ::GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return {};
        throw core::Error(core::ErrorCode::IoError, "enrollment_store: open failed");
    }
    struct WinHandleGuard {
        HANDLE handle;
        ~WinHandleGuard() { ::CloseHandle(handle); }
    } hguard{h};
    LARGE_INTEGER fsz{};
    if (::GetFileSizeEx(h, &fsz) && fsz.QuadPart > static_cast<LONGLONG>(kMaxEnrollmentFileBytes)) {
        throw core::Error(core::ErrorCode::PayloadTooLarge,
                          "enrollment_store: file exceeds max size cap");
    }
    exists = true;
    std::string out;
    char buf[8192];
    DWORD n = 0;
    for (;;) {
        if (!::ReadFile(h, buf, sizeof(buf), &n, nullptr)) {
            core::cleanse(out);
            throw core::Error(core::ErrorCode::IoError, "enrollment_store: ReadFile failed");
        }
        if (n == 0) break;
        if (out.size() + n > kMaxEnrollmentFileBytes) {
            core::cleanse(out);
            throw core::Error(core::ErrorCode::PayloadTooLarge,
                              "enrollment_store: file exceeds max size cap");
        }
        out.append(buf, n);
    }
    return out;
#endif
}

void wipe_file_strict(const std::string& path) {
#ifndef _WIN32
    struct stat st {};
    if (::lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
        FdGuard fd(::open(path.c_str(), O_WRONLY | O_NOFOLLOW));
        if (fd.get() >= 0) {
            std::string zeros(static_cast<size_t>(std::min<off_t>(st.st_size, 65536)), '\0');
            off_t remaining = st.st_size;
            while (remaining > 0) {
                size_t chunk =
                    static_cast<size_t>(std::min<off_t>(remaining, static_cast<off_t>(zeros.size())));
                ssize_t n = ::write(fd.get(), zeros.data(), chunk);
                if (n <= 0) break;
                remaining -= n;
            }
            (void)::fsync(fd.get());
        }
    }
    if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
        throw core::Error(core::ErrorCode::IoError,
                          "enrollment_store: failed to remove enrollment file on wipe");
    }
    std::filesystem::path target(path);
    std::filesystem::path dir = target.has_parent_path() && !target.parent_path().empty()
                                    ? target.parent_path()
                                    : std::filesystem::path(".");
    struct stat dst {};
    if (::stat(dir.c_str(), &dst) == 0) {
        fsync_parent_dir(target);
    }
#else
    if (!::DeleteFileA(path.c_str())) {
        DWORD err = ::GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
            throw core::Error(core::ErrorCode::IoError,
                              "enrollment_store: failed to remove enrollment file on wipe");
        }
    }
#endif
}

}  // namespace

void validate_enrollment(const CloudEnrollment& enrollment,
                         bool require_private_key,
                         bool allow_insecure_transport) {
    if (enrollment.gateway_origin.empty()) {
        throw core::Error(core::ErrorCode::InvalidArgument, "enrollment: missing gateway_origin");
    }
    auto origin = core::parse_url(enrollment.gateway_origin);
    if (origin.scheme != "https") {
        if (!(allow_insecure_transport && origin.scheme == "http" && is_loopback_host(origin.host))) {
            throw core::Error(core::ErrorCode::InvalidArgument,
                              "enrollment: gateway_origin must use https://");
        }
    }
    if (!enrollment.link_url.empty()) {
        auto parsed_link = core::parse_url(enrollment.link_url);
        if (parsed_link.scheme != "wss") {
            if (!(allow_insecure_transport && parsed_link.scheme == "ws" &&
                  is_loopback_host(parsed_link.host))) {
                throw core::Error(core::ErrorCode::InvalidArgument,
                                  "enrollment: link_url must use wss://");
            }
        }
    }
    if (enrollment.tenant_id.empty()) {
        throw core::Error(core::ErrorCode::InvalidArgument, "enrollment: missing tenant_id");
    }
    if (enrollment.outpost_id.empty()) {
        throw core::Error(core::ErrorCode::InvalidArgument, "enrollment: missing outpost_id");
    }
    if (enrollment.enrollment_gen == 0) {
        throw core::Error(core::ErrorCode::InvalidArgument,
                          "enrollment: enrollment_gen must be > 0");
    }
    if (enrollment.owner_sub.empty()) {
        throw core::Error(core::ErrorCode::InvalidArgument, "enrollment: missing owner_sub");
    }
    if (require_private_key) {
        if (enrollment.outpost_privkey_pem.empty()) {
            throw core::Error(core::ErrorCode::InvalidArgument,
                              "enrollment: missing outpost_privkey_pem");
        }
        (void)core::ec_private_from_pem(enrollment.outpost_privkey_pem);
    }
    auto validated = core::validate_pinned_trust_bundle(enrollment.trust_bundle);
    if (validated.tenant_id != enrollment.tenant_id) {
        throw core::Error(core::ErrorCode::TrustTenantMismatch,
                          "enrollment: trust_bundle tenant_id does not match enrollment");
    }
}

void cleanse_enrollment(CloudEnrollment& enrollment) noexcept {
    core::cleanse(enrollment.outpost_privkey_pem);
    enrollment.owner_sub.clear();
    enrollment.active = false;
}

nlohmann::json trust_bundle_to_json(const core::TrustBundle& bundle) {
    nlohmann::json root_keys = nlohmann::json::array();
    for (const auto& k : bundle.root_keys) {
        root_keys.push_back(k.to_json());
    }
    nlohmann::json keys = nlohmann::json::array();
    for (const auto& k : bundle.keys) {
        keys.push_back(k.to_json());
    }
    return {
        {"issuer", bundle.issuer},
        {"tenant_id", bundle.tenant_id},
        {"bundle_version", bundle.bundle_version},
        {"issued_at", bundle.issued_at},
        {"not_after", bundle.not_after},
        {"root_keys", std::move(root_keys)},
        {"keys", std::move(keys)},
        {"revoked_kids", bundle.revoked_kids},
    };
}

core::TrustBundle trust_bundle_from_json(const nlohmann::json& j) {
    if (!j.is_object()) {
        throw core::Error(core::ErrorCode::MalformedInput, "trust_bundle: expected JSON object");
    }
    core::TrustBundle b;
    b.issuer = require_string(j, "issuer");
    b.tenant_id = require_string(j, "tenant_id");
    b.bundle_version = require_u64(j, "bundle_version");
    b.issued_at = require_i64(j, "issued_at");
    b.not_after = require_i64(j, "not_after");
    if (auto root_it = j.find("root_keys"); root_it != j.end()) {
        if (!root_it->is_array()) {
            throw core::Error(core::ErrorCode::MalformedInput,
                              "trust_bundle: root_keys must be array");
        }
        for (const auto& rk : *root_it) {
            b.root_keys.push_back(core::Jwk::from_json(rk));
        }
    }
    auto keys_it = j.find("keys");
    if (keys_it == j.end() || !keys_it->is_array()) {
        throw core::Error(core::ErrorCode::MalformedInput, "trust_bundle: missing keys array");
    }
    for (const auto& jk : *keys_it) {
        b.keys.push_back(core::Jwk::from_json(jk));
    }
    if (auto rev_it = j.find("revoked_kids"); rev_it != j.end()) {
        if (!rev_it->is_array()) {
            throw core::Error(core::ErrorCode::MalformedInput,
                              "trust_bundle: revoked_kids must be array");
        }
        for (const auto& rk : *rev_it) {
            if (!rk.is_string() || rk.get_ref<const std::string&>().empty()) {
                throw core::Error(core::ErrorCode::MalformedInput,
                                  "trust_bundle: invalid revoked_kids entry");
            }
            b.revoked_kids.push_back(rk.get<std::string>());
        }
    }
    return core::validate_pinned_trust_bundle(b);
}

nlohmann::json enrollment_to_json(const CloudEnrollment& enrollment,
                                  bool include_private_key,
                                  bool allow_insecure_transport) {
    validate_enrollment(enrollment, include_private_key, allow_insecure_transport);
    nlohmann::json j = {
        {"version", 1},
        {"gateway_origin", enrollment.gateway_origin},
        {"link_url", enrollment.link_url},
        {"tenant_id", enrollment.tenant_id},
        {"org_name", enrollment.org_name},
        {"outpost_id", enrollment.outpost_id},
        {"enrollment_gen", enrollment.enrollment_gen},
        {"account_issuer", enrollment.account_issuer},
        {"owner_sub", enrollment.owner_sub},
        {"trust_bundle", trust_bundle_to_json(enrollment.trust_bundle)},
        {"active", enrollment.active},
    };
    if (include_private_key) {
        j["outpost_privkey_pem"] = enrollment.outpost_privkey_pem;
    }
    return j;
}

CloudEnrollment enrollment_from_json(const nlohmann::json& j,
                                     bool require_private_key,
                                     bool allow_insecure_transport) {
    if (!j.is_object()) {
        throw core::Error(core::ErrorCode::MalformedInput, "enrollment: expected JSON object");
    }
    CloudEnrollment e;
    try {
        e.gateway_origin = require_string(j, "gateway_origin");
        e.link_url = j.contains("link_url") ? require_string(j, "link_url", true) : std::string();
        e.tenant_id = require_string(j, "tenant_id");
        e.org_name = j.contains("org_name") ? require_string(j, "org_name", true) : std::string();
        e.outpost_id = require_string(j, "outpost_id");
        e.enrollment_gen = require_u64(j, "enrollment_gen");
        e.account_issuer =
            j.contains("account_issuer") ? require_string(j, "account_issuer", true) : std::string();
        e.owner_sub = require_string(j, "owner_sub");
        if (auto it = j.find("outpost_privkey_pem"); it != j.end() && it->is_string()) {
            e.outpost_privkey_pem = it->get<std::string>();
        }
        auto tb_it = j.find("trust_bundle");
        if (tb_it == j.end()) {
            throw core::Error(core::ErrorCode::MalformedInput, "enrollment: missing trust_bundle");
        }
        e.trust_bundle = trust_bundle_from_json(*tb_it);
        if (auto it = j.find("active"); it != j.end() && it->is_boolean()) {
            e.active = it->get<bool>();
        }
        validate_enrollment(e, require_private_key, allow_insecure_transport);
        return e;
    } catch (...) {
        cleanse_enrollment(e);
        throw;
    }
}

nlohmann::json enrollment_to_redacted_json(const CloudEnrollment& enrollment) {
    std::string pub_kid;
    if (!enrollment.outpost_privkey_pem.empty()) {
        try {
            auto k = core::ec_private_from_pem(enrollment.outpost_privkey_pem);
            pub_kid = core::thumbprint(k);
        } catch (const core::Error&) {
            pub_kid = "<invalid-key>";
        }
    }
    return {
        {"gateway_origin", core::safe_url_for_error(enrollment.gateway_origin)},
        {"link_url", core::safe_url_for_error(enrollment.link_url)},
        {"tenant_id", enrollment.tenant_id},
        {"org_name", enrollment.org_name},
        {"outpost_id", enrollment.outpost_id},
        {"enrollment_gen", enrollment.enrollment_gen},
        {"account_issuer", enrollment.account_issuer},
        {"owner_sub", enrollment.owner_sub},
        {"has_private_key", !enrollment.outpost_privkey_pem.empty()},
        {"outpost_pubkey_kid", pub_kid},
        {"trust_bundle_version", enrollment.trust_bundle.bundle_version},
        {"trust_bundle_key_count", enrollment.trust_bundle.keys.size()},
        {"active", enrollment.active},
    };
}

std::string redact_enrollment_summary(const CloudEnrollment& enrollment) {
    std::ostringstream oss;
    oss << "outpost_id=" << enrollment.outpost_id
        << " tenant_id=" << enrollment.tenant_id
        << " gen=" << enrollment.enrollment_gen
        << " active=" << (enrollment.active ? "true" : "false")
        << " bundle_v=" << enrollment.trust_bundle.bundle_version
        << " origin=" << core::safe_url_for_error(enrollment.gateway_origin);
    return oss.str();
}

// ---- InMemoryEnrollmentStore -----------------------------------------------

std::optional<CloudEnrollment> InMemoryEnrollmentStore::load() const {
    std::lock_guard<std::mutex> lk(mu_);
    return current_;
}

void InMemoryEnrollmentStore::save_atomic(const CloudEnrollment& enrollment) {
    validate_enrollment(enrollment, true, allow_insecure_);
    CloudEnrollment copy = enrollment;
    copy.trust_bundle = core::validate_pinned_trust_bundle(enrollment.trust_bundle);
    std::lock_guard<std::mutex> lk(mu_);
    if (current_.has_value()) {
        cleanse_enrollment(*current_);
    }
    current_ = std::move(copy);
}

void InMemoryEnrollmentStore::update_trust_bundle_atomic(const core::TrustBundle& bundle) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!current_.has_value()) {
        throw core::Error(core::ErrorCode::TrustInvalid,
                          "enrollment_store: cannot rotate trust bundle without enrollment");
    }
    current_->trust_bundle = core::validate_pinned_trust_bundle(bundle, &current_->trust_bundle);
}

void InMemoryEnrollmentStore::wipe_atomic() {
    std::lock_guard<std::mutex> lk(mu_);
    if (current_.has_value()) {
        cleanse_enrollment(*current_);
        current_.reset();
    }
}

// ---- FileEnrollmentStore ---------------------------------------------------

FileEnrollmentStore::FileEnrollmentStore(std::string file_path, bool allow_insecure_transport)
    : path_(std::move(file_path)), allow_insecure_(allow_insecure_transport) {
    if (path_.empty()) {
        throw core::Error(core::ErrorCode::InvalidArgument,
                          "enrollment_store: file path must not be empty");
    }
}

std::optional<CloudEnrollment> FileEnrollmentStore::load() const {
    std::lock_guard<std::mutex> lk(mu_);
    EnrollmentLockGuard flk(path_ + ".lock");
    bool exists = false;
    std::string raw = read_secret_file(path_, exists);
    SecretGuard guard(raw);
    if (!exists) {
        return std::nullopt;
    }
    auto parsed = core::parse_strict_json(raw);
    if (!parsed.has_value()) {
        throw core::Error(core::ErrorCode::MalformedInput,
                          "enrollment_store: corrupt or duplicate-key persisted JSON");
    }
    nlohmann::json j = std::move(*parsed);
    struct JsonSecretGuard {
        nlohmann::json& obj;
        ~JsonSecretGuard() {
            if (obj.is_object()) {
                if (auto it = obj.find("outpost_privkey_pem");
                    it != obj.end() && it->is_string()) {
                    core::cleanse(it->get_ref<std::string&>());
                }
            }
        }
    } jguard{j};
    return enrollment_from_json(j, true, allow_insecure_);
}

void FileEnrollmentStore::write_atomic_locked(const CloudEnrollment& enrollment) const {
    auto j = enrollment_to_json(enrollment, true, allow_insecure_);
    struct JsonSecretGuard {
        nlohmann::json& obj;
        ~JsonSecretGuard() {
            if (obj.is_object()) {
                if (auto it = obj.find("outpost_privkey_pem");
                    it != obj.end() && it->is_string()) {
                    core::cleanse(it->get_ref<std::string&>());
                }
            }
        }
    } jguard{j};
    std::string serialized = j.dump();
    SecretGuard guard(serialized);
    if (serialized.size() > kMaxEnrollmentFileBytes) {
        throw core::Error(core::ErrorCode::PayloadTooLarge,
                          "enrollment_store: serialized enrollment exceeds max size cap");
    }
    write_secret_file_atomic(path_, serialized);
}

void FileEnrollmentStore::save_atomic(const CloudEnrollment& enrollment) {
    validate_enrollment(enrollment, true, allow_insecure_);
    std::lock_guard<std::mutex> lk(mu_);
    EnrollmentLockGuard flk(path_ + ".lock");
    write_atomic_locked(enrollment);
}

void FileEnrollmentStore::update_trust_bundle_atomic(const core::TrustBundle& bundle) {
    std::lock_guard<std::mutex> lk(mu_);
    EnrollmentLockGuard flk(path_ + ".lock");
    bool exists = false;
    std::string raw = read_secret_file(path_, exists);
    SecretGuard guard(raw);
    if (!exists) {
        throw core::Error(core::ErrorCode::TrustInvalid,
                          "enrollment_store: cannot rotate trust bundle without enrollment");
    }
    auto parsed = core::parse_strict_json(raw);
    if (!parsed.has_value()) {
        throw core::Error(core::ErrorCode::MalformedInput,
                          "enrollment_store: corrupt or duplicate-key persisted JSON");
    }
    nlohmann::json j = std::move(*parsed);
    struct JsonSecretGuard {
        nlohmann::json& obj;
        ~JsonSecretGuard() {
            if (obj.is_object()) {
                if (auto it = obj.find("outpost_privkey_pem");
                    it != obj.end() && it->is_string()) {
                    core::cleanse(it->get_ref<std::string&>());
                }
            }
        }
    } jguard{j};
    CloudEnrollment cur = enrollment_from_json(j, true, allow_insecure_);
    try {
        cur.trust_bundle = core::validate_pinned_trust_bundle(bundle, &cur.trust_bundle);
        write_atomic_locked(cur);
    } catch (...) {
        cleanse_enrollment(cur);
        throw;
    }
    cleanse_enrollment(cur);
}

void FileEnrollmentStore::wipe_atomic() {
    std::lock_guard<std::mutex> lk(mu_);
    EnrollmentLockGuard flk(path_ + ".lock");
    wipe_file_strict(path_);
    // Best-effort cleanup of any stale temp files matching <path>.tmp.*
    namespace fs = std::filesystem;
    fs::path target(path_);
    fs::path dir = target.has_parent_path() && !target.parent_path().empty()
                       ? target.parent_path()
                       : fs::path(".");
    const std::string prefix = target.filename().string() + ".tmp.";
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        const std::string name = entry.path().filename().string();
        if (name.rfind(prefix, 0) == 0 && entry.is_regular_file(ec)) {
            wipe_file_strict(entry.path().string());
        }
    }
}

}  // namespace datazoo::link::node
