#include "datazoo/link/core/signer.hpp"

#include <chrono>
#include <fstream>
#include <mutex>
#include <sstream>

#include "datazoo/link/core/errors.hpp"

namespace datazoo::link::core {

namespace {

class LocalPemSigner final : public ISigner {
public:
    LocalPemSigner(PKey priv, std::vector<Jwk> extra_public_keys) : priv_(std::move(priv)) {
        active_jwk_ = jwk_from_ec(priv_);
        keys_.push_back(active_jwk_);
        for (auto& k : extra_public_keys) {
            PKey p = k.ec();
            Jwk normalized = jwk_from_ec(p);
            if (normalized.kid != active_jwk_.kid) {
                keys_.push_back(std::move(normalized));
            }
        }
    }

    std::string sign_es256(std::string_view msg) override {
        return es256_sign(priv_, msg);
    }

    std::string kid() const override { return active_jwk_.kid; }
    std::vector<Jwk> public_keys() const override { return keys_; }

private:
    PKey priv_;
    Jwk active_jwk_;
    std::vector<Jwk> keys_;
};

class SingleSignerProvider final : public ISignerProvider {
public:
    explicit SingleSignerProvider(std::shared_ptr<ISigner> s) : signer_(std::move(s)) {}
    std::shared_ptr<ISigner> for_tenant(std::string_view) override { return signer_; }
    std::shared_ptr<ISigner> oauth_token_signer() override { return signer_; }

private:
    std::shared_ptr<ISigner> signer_;
};

class ByTenantSignerProvider final : public ISignerProvider {
public:
    ByTenantSignerProvider(std::map<std::string, std::shared_ptr<ISigner>, std::less<>> map,
                           std::shared_ptr<ISigner> oauth)
        : map_(std::move(map)), oauth_(std::move(oauth)) {}

    std::shared_ptr<ISigner> for_tenant(std::string_view tenant_id) override {
        auto it = map_.find(tenant_id);
        if (it == map_.end() || !it->second) {
            throw Error(ErrorCode::AuthInvalid, "no signing key for tenant");
        }
        return it->second;
    }

    std::shared_ptr<ISigner> oauth_token_signer() override {
        if (!oauth_) throw Error(ErrorCode::InternalError, "no oauth token signer configured");
        return oauth_;
    }

private:
    std::map<std::string, std::shared_ptr<ISigner>, std::less<>> map_;
    std::shared_ptr<ISigner> oauth_;
};

class LazySignerProvider final : public ISignerProvider {
public:
    LazySignerProvider(std::function<std::shared_ptr<ISigner>(std::string_view)> factory,
                       std::shared_ptr<ISigner> oauth)
        : factory_(std::move(factory)), oauth_(std::move(oauth)) {}

    std::shared_ptr<ISigner> for_tenant(std::string_view tenant_id) override {
        std::shared_ptr<Entry> entry;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = cache_.find(tenant_id);
            if (it == cache_.end()) {
                it = cache_.emplace(std::string(tenant_id), std::make_shared<Entry>()).first;
            }
            entry = it->second;
        }
        std::lock_guard<std::mutex> el(entry->mu);
        if (entry->signer) return entry->signer;
        auto now = std::chrono::steady_clock::now();
        if (now < entry->failed_until) {
            throw Error(ErrorCode::AuthInvalid, "no signing key for tenant");
        }
        try {
            auto s = factory_(tenant_id);
            if (!s) throw Error(ErrorCode::AuthInvalid, "no signing key for tenant");
            entry->signer = std::move(s);
            return entry->signer;
        } catch (...) {
            entry->failed_until = now + std::chrono::seconds(30);
            throw Error(ErrorCode::AuthInvalid, "no signing key for tenant");
        }
    }

    std::shared_ptr<ISigner> oauth_token_signer() override {
        if (!oauth_) throw Error(ErrorCode::InternalError, "no oauth token signer configured");
        return oauth_;
    }

private:
    struct Entry {
        std::mutex mu;
        std::shared_ptr<ISigner> signer;
        std::chrono::steady_clock::time_point failed_until{};
    };

    std::function<std::shared_ptr<ISigner>(std::string_view)> factory_;
    std::shared_ptr<ISigner> oauth_;
    std::mutex mu_;
    std::map<std::string, std::shared_ptr<Entry>, std::less<>> cache_;
};

}  // namespace

std::unique_ptr<ISigner> make_local_signer(const std::string& pem_path) {
    if (pem_path.empty()) {
        return std::make_unique<LocalPemSigner>(ec_generate(), std::vector<Jwk>{});
    }
    std::ifstream f(pem_path);
    if (!f) {
        throw Error(ErrorCode::IoError, "cannot read signing key file");
    }
    std::stringstream ss;
    ss << f.rdbuf();
    return make_local_signer_from_pem(ss.str());
}

std::unique_ptr<ISigner> make_local_signer_from_pem(std::string_view private_pem,
                                                    std::vector<Jwk> extra_public_keys) {
    return std::make_unique<LocalPemSigner>(ec_private_from_pem(private_pem),
                                            std::move(extra_public_keys));
}

std::unique_ptr<ISigner> make_local_signer_from_key(PKey priv_key,
                                                    std::vector<Jwk> extra_public_keys) {
    return std::make_unique<LocalPemSigner>(std::move(priv_key), std::move(extra_public_keys));
}

std::shared_ptr<ISignerProvider> make_single_signer_provider(std::shared_ptr<ISigner> signer) {
    return std::make_shared<SingleSignerProvider>(std::move(signer));
}

std::shared_ptr<ISignerProvider> make_by_tenant_signer_provider(
    std::map<std::string, std::shared_ptr<ISigner>, std::less<>> tenant_signers,
    std::shared_ptr<ISigner> oauth_signer) {
    return std::make_shared<ByTenantSignerProvider>(std::move(tenant_signers), std::move(oauth_signer));
}

std::shared_ptr<ISignerProvider> make_lazy_signer_provider(
    std::function<std::shared_ptr<ISigner>(std::string_view)> factory,
    std::shared_ptr<ISigner> oauth_signer) {
    return std::make_shared<LazySignerProvider>(std::move(factory), std::move(oauth_signer));
}

}  // namespace datazoo::link::core
