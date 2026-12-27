#include "jws.hpp"

#include "crypto.hpp"
#include "datazoo/link/core/canonical_json.hpp"
#include "datazoo/link/core/errors.hpp"
#include "datazoo/link/core/jws.hpp"

namespace ffy::jws {

namespace {
namespace dz = datazoo::link::core;
using json = nlohmann::json;

// Preserve Fairyfly's ±2^53 safe-integer check so upgraded gateways never sign arguments
// (e.g., 2^53+2) that N-1 ffl.v1 desktops reject during RFC 8785 JCS verification.
void check_jcs_safe_integers(const json& v) {
    constexpr int64_t kMaxSafeInt = int64_t(1) << 53;
    constexpr uint64_t kMaxSafeUint = uint64_t(1) << 53;
    if (v.is_number_unsigned()) {
        if (v.get<uint64_t>() > kMaxSafeUint)
            throw Error("jcs: integer outside IEEE 754 binary64 safe range");
    } else if (v.is_number_integer()) {
        const int64_t n = v.get<int64_t>();
        if (n < -kMaxSafeInt || n > kMaxSafeInt)
            throw Error("jcs: integer outside IEEE 754 binary64 safe range");
    } else if (v.is_array()) {
        for (const auto& el : v) check_jcs_safe_integers(el);
    } else if (v.is_object()) {
        for (auto it = v.begin(); it != v.end(); ++it) check_jcs_safe_integers(it.value());
    }
}
}  // namespace

std::string Token::str(const char* header_key) const {
    auto it = header.find(header_key);
    return (it != header.end() && it->is_string()) ? it->get<std::string>() : std::string();
}

nlohmann::json parse_strict(std::string_view text, size_t max_depth) {
    auto parsed = dz::parse_strict_json(text, max_depth);
    if (!parsed.has_value())
        throw Error("malformed JSON, duplicate key, raw NUL, or nesting depth exceeded");
    return std::move(*parsed);
}

std::optional<nlohmann::json> parse_strict_nothrow(std::string_view text, size_t max_depth) {
    return dz::parse_strict_json(text, max_depth);
}

std::string jcs_canonical(const nlohmann::json& value) {
    check_jcs_safe_integers(value);
    try {
        return dz::canonicalize_json(value);
    } catch (const dz::Error& e) {
        throw Error(e.what());
    }
}

std::string args_sha256(const nlohmann::json& args) {
    return b64url_encode(sha256(jcs_canonical(args.is_null() ? json::object() : args)));
}

Token parse(const std::string& s) {
    try {
        auto dt = dz::jws::parse(s);
        // Reject forbidden JWS headers uniformly (datazoo-link-core already rejects unknown security headers + b64:false).
        for (const char* forbidden : {"crit", "jku", "jwk", "x5u", "x5c", "zip"}) {
            if (dt.header.contains(forbidden)) throw Error(std::string("disallowed JWS header: ") + forbidden);
        }
        return Token{std::move(dt.header), std::move(dt.payload), std::move(dt.input), std::move(dt.sig)};
    } catch (const dz::Error& e) {
        throw Error(e.what());
    }
}

std::string encode(const nlohmann::json& header, const nlohmann::json& claims, const std::function<std::string(const std::string&)>& sign) {
    return dz::jws::encode(header, claims, [&](std::string_view in) { return sign(std::string(in)); });
}

}  // namespace ffy::jws
