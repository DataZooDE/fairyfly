#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace datazoo::link::core {

// Closed enum of EPL-* and GW-* error codes emitted by epl-core.
// Error messages MUST NEVER echo credentials, tokens, secrets, or SAP payloads.
enum class ErrorCode {
    Ok = 0,

    // General / protocol
    InvalidArgument,
    MalformedInput,
    PayloadTooLarge,
    ProtocolViolation,
    IoError,
    InternalError,

    // Crypto & JWS
    CryptoFailure,
    JwsMalformed,
    JwsBadAlg,
    JwsBadTyp,
    JwsBadSignature,
    JwsUnknownKid,

    // Trust bundle rotation
    TrustInvalid,
    TrustRollback,
    TrustExpired,
    TrustTenantMismatch,
    TrustIssuerMismatch,
    TrustEmptyKeys,

    // Call assertions (datazoo-link+jwt)
    AuthInvalid,
    AuthWrongIssuer,
    AuthWrongTenant,
    AuthWrongAudience,
    AuthBadLifetime,
    AuthClockSkew,
    AuthExpired,
    AuthMissingJti,
    AuthReplay,
    AuthArgsMismatch,
    AuthMissingSub,
    AuthChannelMismatch,

    // Four-eyes approvals (datazoo-link-approval+jwt v2)
    ApprovalInvalid,
    ApprovalSelfApproved,
    ApprovalExpired,
    ApprovalBadLifetime,
    ApprovalArgsMismatch,
    ApprovalPolicyMismatch,
    ApprovalWrongAudience,
    ApprovalWrongSite,
    ApprovalWrongTool,
    ApprovalReplay,

    // Proxy & transport
    ProxyInvalid,
    ProxyConnectFailed,
    ProxyAuthRefused,
    ProxyWpadDenied,
    ProxyTimeout,
    HttpTransport,
    WsConnectFailed,
    WsClosed,

    // Quack wire
    QuackMalformed,
    QuackWriteRefused,
    QuackExpired,
    QuackCapExceeded,
};

// Closed, constant string code (e.g. "EPL-AUTH-CLOCK-SKEW", "GW-R003").
std::string_view error_code_string(ErrorCode code) noexcept;

class Error : public std::runtime_error {
public:
    explicit Error(std::string message)
        : std::runtime_error(std::move(message)), code_(ErrorCode::InternalError) {}

    Error(ErrorCode code, std::string message)
        : std::runtime_error(std::move(message)), code_(code) {}

    ErrorCode code() const noexcept { return code_; }
    std::string_view code_str() const noexcept { return error_code_string(code_); }

private:
    ErrorCode code_;
};

// Assertion is cryptographically authentic, but the local clock disagrees with
// the gateway's by more than kFutureLeewaySec.
// offset_s = iat - local_now (> 0 means local clock is behind gateway).
class ClockSkewError : public Error {
public:
    ClockSkewError(int64_t offset_s, std::string message)
        : Error(ErrorCode::AuthClockSkew, std::move(message)), offset_s_(offset_s) {}

    int64_t offset_s() const noexcept { return offset_s_; }

private:
    int64_t offset_s_;
};

// Assertion is cryptographically authentic, but expired past expiry leeway.
class ExpiredError : public Error {
public:
    ExpiredError(int64_t late_s, int64_t offset_s, std::string message)
        : Error(ErrorCode::AuthExpired, std::move(message)), late_s_(late_s), offset_s_(offset_s) {}

    int64_t late_s() const noexcept { return late_s_; }
    int64_t offset_s() const noexcept { return offset_s_; }

private:
    int64_t late_s_;
    int64_t offset_s_;
};

// Transport-level HTTP failure (DNS, TCP connect, TLS, timeout, body cap).
class HttpTransportError : public Error {
public:
    explicit HttpTransportError(std::string message)
        : Error(ErrorCode::HttpTransport, std::move(message)) {}
    HttpTransportError(ErrorCode code, std::string message)
        : Error(code, std::move(message)) {}
};

// Strips userinfo, query string, and fragment from a URL for safe error messages.
std::string safe_url_for_error(std::string_view url);

}  // namespace datazoo::link::core
