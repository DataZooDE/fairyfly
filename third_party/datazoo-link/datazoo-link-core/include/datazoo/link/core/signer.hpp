#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "datazoo/link/core/crypto.hpp"

namespace datazoo::link::core {

class ISigner {
public:
    virtual ~ISigner() = default;
    // Signs msg using ES256 (P-256 + SHA-256); returns 64-byte raw r||s signature.
    virtual std::string sign_es256(std::string_view msg) = 0;
    // RFC 7638 JWK thumbprint of active public key (never trusts external kid).
    virtual std::string kid() const = 0;
    // Current + overlapping verification public keys.
    virtual std::vector<Jwk> public_keys() const = 0;
};

class ISignerProvider {
public:
    virtual ~ISignerProvider() = default;
    virtual std::shared_ptr<ISigner> for_tenant(std::string_view tenant_id) = 0;
    virtual std::shared_ptr<ISigner> oauth_token_signer() = 0;
};

// Local P-256 PEM signer (for tests, self-hosted deployments, and ephemeral keys).
// Empty pem_path generates a fresh ephemeral P-256 keypair.
std::unique_ptr<ISigner> make_local_signer(const std::string& pem_path = {});
std::unique_ptr<ISigner> make_local_signer_from_pem(std::string_view private_pem,
                                                    std::vector<Jwk> extra_public_keys = {});
std::unique_ptr<ISigner> make_local_signer_from_key(PKey priv_key,
                                                    std::vector<Jwk> extra_public_keys = {});

// ISignerProvider factories.
std::shared_ptr<ISignerProvider> make_single_signer_provider(std::shared_ptr<ISigner> signer);
std::shared_ptr<ISignerProvider> make_by_tenant_signer_provider(
    std::map<std::string, std::shared_ptr<ISigner>, std::less<>> tenant_signers,
    std::shared_ptr<ISigner> oauth_signer);
std::shared_ptr<ISignerProvider> make_lazy_signer_provider(
    std::function<std::shared_ptr<ISigner>(std::string_view)> factory,
    std::shared_ptr<ISigner> oauth_signer);

}  // namespace datazoo::link::core
