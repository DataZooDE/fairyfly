// Device enrolment: Google sign-in (OAuth code flow + PKCE on a loopback port) and registration of the device key.
#pragma once
#include <functional>
#include <string>

#include "link_state.hpp"

namespace ffy::link {

// Registers a fresh (or pre-generated, for OIDC nonce binding) device key at <gateway_base>/enrol. Does not save.
State enrol(const std::string& gateway_base, const std::string& id_token, const std::string& host, const std::string& version,
            const TrustConfig& trust = {}, const PKey& existing_key = {});

// Opens the browser (open_url), waits for the loopback redirect, exchanges the code, returns the ID token.
// When nonce is non-empty, it is included in the OIDC authorization request (e.g. device key thumbprint).
std::string google_login(const std::string& client_id, const std::string& client_secret, const std::function<void(const std::string&)>& open_url,
                         const std::string& auth_endpoint = "https://accounts.google.com/o/oauth2/v2/auth",
                         const std::string& token_endpoint = "https://oauth2.googleapis.com/token",
                         const std::string& nonce = {});

// Returns true only for https:// URLs or loopback http:// (127.0.0.1, localhost, [::1]) without control characters.
bool is_allowed_browser_url(const std::string& url);
void open_browser(const std::string& url);  // argv-safe (no shell); throws Error on disallowed URL scheme

}  // namespace ffy::link
