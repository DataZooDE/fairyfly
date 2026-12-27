#include "datazoo/link/core/errors.hpp"

#include <string>

namespace datazoo::link::core {

std::string_view error_code_string(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok: return "EPL-OK";
        case ErrorCode::InvalidArgument: return "EPL-INVALID-ARGUMENT";
        case ErrorCode::MalformedInput: return "EPL-MALFORMED-INPUT";
        case ErrorCode::PayloadTooLarge: return "EPL-PAYLOAD-TOO-LARGE";
        case ErrorCode::ProtocolViolation: return "EPL-PROTOCOL-VIOLATION";
        case ErrorCode::IoError: return "EPL-IO-ERROR";
        case ErrorCode::InternalError: return "EPL-INTERNAL-ERROR";

        case ErrorCode::CryptoFailure: return "EPL-CRYPTO-FAILURE";
        case ErrorCode::JwsMalformed: return "EPL-JWS-MALFORMED";
        case ErrorCode::JwsBadAlg: return "EPL-JWS-BAD-ALG";
        case ErrorCode::JwsBadTyp: return "EPL-JWS-BAD-TYP";
        case ErrorCode::JwsBadSignature: return "EPL-JWS-BAD-SIGNATURE";
        case ErrorCode::JwsUnknownKid: return "EPL-JWS-UNKNOWN-KID";

        case ErrorCode::TrustInvalid: return "EPL-TRUST-INVALID";
        case ErrorCode::TrustRollback: return "EPL-TRUST-ROLLBACK";
        case ErrorCode::TrustExpired: return "EPL-TRUST-EXPIRED";
        case ErrorCode::TrustTenantMismatch: return "EPL-TRUST-TENANT-MISMATCH";
        case ErrorCode::TrustIssuerMismatch: return "EPL-TRUST-ISSUER-MISMATCH";
        case ErrorCode::TrustEmptyKeys: return "EPL-TRUST-EMPTY-KEYS";

        case ErrorCode::AuthInvalid: return "EPL-AUTH-INVALID";
        case ErrorCode::AuthWrongIssuer: return "EPL-AUTH-WRONG-ISSUER";
        case ErrorCode::AuthWrongTenant: return "EPL-AUTH-WRONG-TENANT";
        case ErrorCode::AuthWrongAudience: return "EPL-AUTH-WRONG-AUDIENCE";
        case ErrorCode::AuthBadLifetime: return "EPL-AUTH-BAD-LIFETIME";
        case ErrorCode::AuthClockSkew: return "EPL-AUTH-CLOCK-SKEW";
        case ErrorCode::AuthExpired: return "EPL-AUTH-EXPIRED";
        case ErrorCode::AuthMissingJti: return "EPL-AUTH-MISSING-JTI";
        case ErrorCode::AuthReplay: return "EPL-AUTH-REPLAY";
        case ErrorCode::AuthArgsMismatch: return "EPL-AUTH-ARGS-MISMATCH";
        case ErrorCode::AuthMissingSub: return "EPL-AUTH-MISSING-SUB";
        case ErrorCode::AuthChannelMismatch: return "EPL-AUTH-CHANNEL-MISMATCH";

        case ErrorCode::ApprovalInvalid: return "EPL-APPROVAL-INVALID";
        case ErrorCode::ApprovalSelfApproved: return "GW-R003";
        case ErrorCode::ApprovalExpired: return "EPL-APPROVAL-EXPIRED";
        case ErrorCode::ApprovalBadLifetime: return "EPL-APPROVAL-BAD-LIFETIME";
        case ErrorCode::ApprovalArgsMismatch: return "EPL-APPROVAL-ARGS-MISMATCH";
        case ErrorCode::ApprovalPolicyMismatch: return "EPL-APPROVAL-POLICY-MISMATCH";
        case ErrorCode::ApprovalWrongAudience: return "EPL-APPROVAL-WRONG-AUDIENCE";
        case ErrorCode::ApprovalWrongSite: return "EPL-APPROVAL-WRONG-SITE";
        case ErrorCode::ApprovalWrongTool: return "EPL-APPROVAL-WRONG-TOOL";
        case ErrorCode::ApprovalReplay: return "GW-R002";

        case ErrorCode::ProxyInvalid: return "EPL-PROXY-INVALID";
        case ErrorCode::ProxyConnectFailed: return "EPL-PROXY-CONNECT-FAILED";
        case ErrorCode::ProxyAuthRefused: return "EPL-PROXY-AUTH-REFUSED";
        case ErrorCode::ProxyWpadDenied: return "EPL-PROXY-WPAD-DENIED";
        case ErrorCode::ProxyTimeout: return "EPL-PROXY-TIMEOUT";
        case ErrorCode::HttpTransport: return "EPL-HTTP-TRANSPORT";
        case ErrorCode::WsConnectFailed: return "EPL-WS-CONNECT-FAILED";
        case ErrorCode::WsClosed: return "EPL-WS-CLOSED";

        case ErrorCode::QuackMalformed: return "EPL-QUACK-MALFORMED";
        case ErrorCode::QuackWriteRefused: return "EPL-QUACK-WRITE-REFUSED";
        case ErrorCode::QuackExpired: return "EPL-QUACK-EXPIRED";
        case ErrorCode::QuackCapExceeded: return "EPL-QUACK-CAP-EXCEEDED";
    }
    return "EPL-INTERNAL-ERROR";
}

std::string safe_url_for_error(std::string_view url) {
    auto scheme_end = url.find("://");
    if (scheme_end == std::string_view::npos) {
        return "<invalid-url>";
    }
    std::string_view scheme = url.substr(0, scheme_end);
    std::string_view rest = url.substr(scheme_end + 3);
    auto cut = rest.find_first_of("?#");
    if (cut != std::string_view::npos) {
        rest = rest.substr(0, cut);
    }
    auto slash = rest.find('/');
    std::string_view authority = slash == std::string_view::npos ? rest : rest.substr(0, slash);
    std::string_view path = slash == std::string_view::npos ? std::string_view{} : rest.substr(slash);
    if (auto at = authority.rfind('@'); at != std::string_view::npos) {
        authority = authority.substr(at + 1);
    }
    std::string out;
    out.reserve(scheme.size() + 3 + authority.size() + path.size());
    out.append(scheme);
    out.append("://");
    out.append(authority);
    out.append(path);
    return out;
}

}  // namespace datazoo::link::core
