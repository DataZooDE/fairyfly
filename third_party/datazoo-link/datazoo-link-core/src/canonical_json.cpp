#include "datazoo/link/core/canonical_json.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "datazoo/link/core/crypto.hpp"
#include "datazoo/link/core/errors.hpp"

namespace datazoo::link::core {

bool json_within_depth(std::string_view raw, size_t max_depth) noexcept {
    size_t depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (char c : raw) {
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        if (c == '"') {
            in_string = true;
        } else if (c == '{' || c == '[') {
            if (++depth > max_depth) return false;
        } else if (c == '}' || c == ']') {
            if (depth == 0) return false;
            --depth;
        }
    }
    return !in_string && depth == 0;
}

bool json_value_within_depth(const nlohmann::json& value, size_t max_depth) {
    struct Frame {
        const nlohmann::json* node;
        size_t depth;
    };
    if (!value.is_structured()) return true;
    if (max_depth == 0) return false;
    std::vector<Frame> stack;
    stack.push_back(Frame{&value, 1});  // Match json_within_depth(): root container has depth 1.
    while (!stack.empty()) {
        Frame cur = stack.back();
        stack.pop_back();
        if (cur.depth > max_depth) return false;
        if (cur.node->is_array()) {
            for (const auto& el : *cur.node) {
                if (el.is_structured()) {
                    if (cur.depth + 1 > max_depth) return false;
                    stack.push_back(Frame{&el, cur.depth + 1});
                }
            }
        } else if (cur.node->is_object()) {
            for (auto it = cur.node->begin(); it != cur.node->end(); ++it) {
                if (it.value().is_structured()) {
                    if (cur.depth + 1 > max_depth) return false;
                    stack.push_back(Frame{&it.value(), cur.depth + 1});
                }
            }
        }
    }
    return true;
}

namespace {

class StrictJsonDomSax final : public nlohmann::json::json_sax_t {
public:
    explicit StrictJsonDomSax(size_t max_depth) : max_depth_(max_depth) {}

    bool ok() const noexcept { return ok_ && has_root_ && stack_.empty(); }
    nlohmann::json take_root() { return std::move(root_); }

    bool null() override { return emit(nlohmann::json(nullptr)); }
    bool boolean(bool val) override { return emit(nlohmann::json(val)); }
    bool number_integer(number_integer_t val) override { return emit(nlohmann::json(val)); }
    bool number_unsigned(number_unsigned_t val) override { return emit(nlohmann::json(val)); }
    bool number_float(number_float_t val, const string_t&) override { return emit(nlohmann::json(val)); }
    bool string(string_t& val) override { return emit(nlohmann::json(std::move(val))); }
    bool binary(binary_t& val) override { return emit(nlohmann::json(std::move(val))); }

    bool start_object(std::size_t) override {
        return push_container(nlohmann::json::object());
    }

    bool key(string_t& val) override {
        if (!ok_ || stack_.empty() || !stack_.back()->is_object()) {
            return fail();
        }
        auto& obj = *stack_.back();
        if (obj.contains(val)) {
            return fail();  // Duplicate object key rejected!
        }
        pending_keys_.back() = std::move(val);
        has_pending_key_.back() = true;
        return true;
    }

    bool end_object() override {
        if (!ok_ || stack_.empty() || !stack_.back()->is_object() || has_pending_key_.back()) {
            return fail();
        }
        stack_.pop_back();
        pending_keys_.pop_back();
        has_pending_key_.pop_back();
        return true;
    }

    bool start_array(std::size_t) override {
        return push_container(nlohmann::json::array());
    }

    bool end_array() override {
        if (!ok_ || stack_.empty() || !stack_.back()->is_array()) {
            return fail();
        }
        stack_.pop_back();
        pending_keys_.pop_back();
        has_pending_key_.pop_back();
        return true;
    }

    bool parse_error(std::size_t, const std::string&, const nlohmann::json::exception&) override {
        return fail();
    }

private:
    bool fail() noexcept {
        ok_ = false;
        return false;
    }

    nlohmann::json* attach_slot(nlohmann::json&& val) {
        if (stack_.empty()) {
            if (has_root_) return nullptr;
            root_ = std::move(val);
            has_root_ = true;
            return &root_;
        }
        auto& parent = *stack_.back();
        if (parent.is_object()) {
            if (!has_pending_key_.back()) return nullptr;
            auto [it, inserted] = parent.emplace(std::move(pending_keys_.back()), std::move(val));
            has_pending_key_.back() = false;
            pending_keys_.back().clear();
            if (!inserted) return nullptr;
            return &it.value();
        }
        if (parent.is_array()) {
            parent.push_back(std::move(val));
            return &parent.back();
        }
        return nullptr;
    }

    bool emit(nlohmann::json&& val) {
        if (!ok_) return false;
        return attach_slot(std::move(val)) != nullptr ? true : fail();
    }

    bool push_container(nlohmann::json&& container) {
        if (!ok_) return false;
        if (stack_.size() + 1 > max_depth_) return fail();
        nlohmann::json* slot = attach_slot(std::move(container));
        if (!slot) return fail();
        stack_.push_back(slot);
        pending_keys_.emplace_back();
        has_pending_key_.push_back(false);
        return true;
    }

    size_t max_depth_;
    bool ok_ = true;
    bool has_root_ = false;
    nlohmann::json root_;
    std::vector<nlohmann::json*> stack_;
    std::vector<std::string> pending_keys_;
    std::vector<bool> has_pending_key_;
};

}  // namespace

std::optional<nlohmann::json> parse_strict_json(std::string_view raw, size_t max_depth) {
    if (raw.empty() || raw.find('\0') != std::string_view::npos ||
        !json_within_depth(raw, max_depth)) {
        return std::nullopt;
    }
    StrictJsonDomSax sax(max_depth);
    if (!nlohmann::json::sax_parse(raw, &sax) || !sax.ok()) {
        return std::nullopt;
    }
    return sax.take_root();
}

bool read_checked_i64(const nlohmann::json& obj, const char* key, int64_t& out) noexcept {
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_number_integer()) return false;
    if (it->is_number_unsigned()) {
        uint64_t u = it->get<uint64_t>();
        if (u > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return false;
        out = static_cast<int64_t>(u);
        return true;
    }
    out = it->get<int64_t>();
    return true;
}

bool is_security_relevant_unknown_field(std::string_view key) noexcept {
    std::string low;
    low.reserve(key.size());
    for (unsigned char c : key) {
        low.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : static_cast<char>(c));
    }
    constexpr std::string_view kExactSecurityFields[] = {
        "crit", "cnf", "act", "jku", "jwk", "x5u", "x5c", "x5t", "x5t#s256",
        "zip", "enc", "b64", "is_admin", "admin", "role", "roles", "scope",
        "scopes", "trust_root", "root_keys", "root_key", "key_role", "bypass",
        "override", "authz", "permissions", "privileges", "res",
        "nbf", "azp", "amr", "acr", "act_iss", "act_sub",
        "workspace", "workspace_id", "device_id", "policy", "approval", "confirm",
        "exp", "aud",
    };
    for (std::string_view f : kExactSecurityFields) {
        if (low == f) return true;
    }
    constexpr std::string_view kSecurityPrefixes[] = {
        "auth_", "trust_", "sig_", "root_", "admin_", "sec_", "bypass_", "crit_", "key_",
    };
    for (std::string_view p : kSecurityPrefixes) {
        if (low.size() >= p.size() && low.substr(0, p.size()) == p) return true;
    }
    return false;
}

namespace {

// Strictly decodes UTF-8 code point per RFC 3629 (rejects overlongs, surrogates, > U+10FFFF).
uint32_t next_utf8_cp(const std::string& s, size_t& i) {
    const size_t n = s.size();
    uint8_t b0 = static_cast<uint8_t>(s[i]);
    if (b0 < 0x80) {
        i += 1;
        return b0;
    }
    auto is_cont = [](uint8_t b) { return (b & 0xC0) == 0x80; };
    if ((b0 & 0xE0) == 0xC0) {
        if (i + 1 >= n) throw Error(ErrorCode::InvalidArgument, "JCS: truncated UTF-8");
        uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
        if (!is_cont(b1)) throw Error(ErrorCode::InvalidArgument, "JCS: invalid UTF-8 continuation");
        uint32_t cp = ((b0 & 0x1F) << 6) | (b1 & 0x3F);
        if (cp < 0x80) throw Error(ErrorCode::InvalidArgument, "JCS: overlong UTF-8");
        i += 2;
        return cp;
    }
    if ((b0 & 0xF0) == 0xE0) {
        if (i + 2 >= n) throw Error(ErrorCode::InvalidArgument, "JCS: truncated UTF-8");
        uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
        uint8_t b2 = static_cast<uint8_t>(s[i + 2]);
        if (!is_cont(b1) || !is_cont(b2)) {
            throw Error(ErrorCode::InvalidArgument, "JCS: invalid UTF-8 continuation");
        }
        uint32_t cp = ((b0 & 0x0F) << 12) | ((b1 & 0x3F) << 6) | (b2 & 0x3F);
        if (cp < 0x800) throw Error(ErrorCode::InvalidArgument, "JCS: overlong UTF-8");
        if (cp >= 0xD800 && cp <= 0xDFFF) throw Error(ErrorCode::InvalidArgument, "JCS: UTF-8 surrogate rejected");
        i += 3;
        return cp;
    }
    if ((b0 & 0xF8) == 0xF0) {
        if (i + 3 >= n) throw Error(ErrorCode::InvalidArgument, "JCS: truncated UTF-8");
        uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
        uint8_t b2 = static_cast<uint8_t>(s[i + 2]);
        uint8_t b3 = static_cast<uint8_t>(s[i + 3]);
        if (!is_cont(b1) || !is_cont(b2) || !is_cont(b3)) {
            throw Error(ErrorCode::InvalidArgument, "JCS: invalid UTF-8 continuation");
        }
        uint32_t cp = ((b0 & 0x07) << 18) | ((b1 & 0x3F) << 12) | ((b2 & 0x3F) << 6) | (b3 & 0x3F);
        if (cp < 0x10000 || cp > 0x10FFFF) {
            throw Error(ErrorCode::InvalidArgument, "JCS: invalid UTF-8 code point");
        }
        i += 4;
        return cp;
    }
    throw Error(ErrorCode::InvalidArgument, "JCS: invalid UTF-8 leading byte");
}

void validate_utf8(const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        (void)next_utf8_cp(s, i);
    }
}

std::vector<uint16_t> to_utf16_units(const std::string& s) {
    std::vector<uint16_t> out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        uint32_t cp = next_utf8_cp(s, i);
        if (cp <= 0xFFFF) {
            out.push_back(static_cast<uint16_t>(cp));
        } else {
            cp -= 0x10000;
            out.push_back(static_cast<uint16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<uint16_t>(0xDC00 + (cp & 0x3FF)));
        }
    }
    return out;
}

void write_jcs_string(const std::string& s, std::string& out) {
    validate_utf8(s);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                if (c < 0x20) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out.append(buf);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

// Formats IEEE 754 double according to ECMAScript Number.prototype.toString(10) (RFC 8785 §3.2.2.3).
void write_jcs_double(double d, std::string& out) {
    if (!std::isfinite(d)) {
        throw Error(ErrorCode::InvalidArgument, "JCS: non-finite number (NaN/Infinity) is forbidden");
    }
    if (d == 0.0) {
        out.push_back('0');  // normalizes -0.0 to "0"
        return;
    }
    char buf[64];
    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), d, std::chars_format::scientific);
    if (ec != std::errc{}) {
        throw Error(ErrorCode::InternalError, "JCS: number formatting failed");
    }
    std::string raw(buf, ptr);
    auto epos = raw.find_first_of("eE");
    if (epos == std::string::npos) {
        out.append(raw);
        return;
    }
    std::string mant = raw.substr(0, epos);
    int exp = std::stoi(raw.substr(epos + 1));
    bool neg = (!mant.empty() && mant[0] == '-');
    if (neg) mant.erase(0, 1);

    std::string digits;
    int dot = -1;
    for (char c : mant) {
        if (c == '.') dot = static_cast<int>(digits.size());
        else digits.push_back(c);
    }
    while (digits.size() > 1 && digits.back() == '0') {
        digits.pop_back();
    }
    int k = static_cast<int>(digits.size());
    int n = (dot == -1 ? k : dot) + exp;

    if (neg) out.push_back('-');
    if (k <= n && n <= 21) {
        out.append(digits);
        out.append(static_cast<size_t>(n - k), '0');
    } else if (0 < n && n <= 21) {
        out.append(digits.substr(0, static_cast<size_t>(n)));
        out.push_back('.');
        out.append(digits.substr(static_cast<size_t>(n)));
    } else if (-6 < n && n <= 0) {
        out.append("0.");
        out.append(static_cast<size_t>(-n), '0');
        out.append(digits);
    } else {
        out.push_back(digits[0]);
        if (k > 1) {
            out.push_back('.');
            out.append(digits.substr(1));
        }
        out.push_back('e');
        int ex = n - 1;
        out.push_back(ex >= 0 ? '+' : '-');
        out.append(std::to_string(ex >= 0 ? ex : -ex));
    }
}

void write_jcs(const nlohmann::json& v, std::string& out, size_t depth) {
    if (depth > kMaxJsonNestingDepth) {
        throw Error(ErrorCode::InvalidArgument, "JCS: maximum nesting depth exceeded");
    }
    if (v.is_null()) {
        out.append("null");
    } else if (v.is_boolean()) {
        out.append(v.get<bool>() ? "true" : "false");
    } else if (v.is_number_unsigned()) {
        uint64_t u = v.get<uint64_t>();
        double d = static_cast<double>(u);
        // 2^64 is exact in binary64; reject values that round or overflow uint64_t cast.
        if (!(d >= 0.0 && d < 18446744073709551616.0) || static_cast<uint64_t>(d) != u) {
            throw Error(ErrorCode::InvalidArgument, "JCS: integer is not exact in IEEE 754 binary64");
        }
        write_jcs_double(d, out);
    } else if (v.is_number_integer()) {
        int64_t i = v.get<int64_t>();
        double d = static_cast<double>(i);
        // -2^63 and 2^63 are exact in binary64; guard cast against UB.
        if (!(d >= -9223372036854775808.0 && d < 9223372036854775808.0) ||
            static_cast<int64_t>(d) != i) {
            throw Error(ErrorCode::InvalidArgument, "JCS: integer is not exact in IEEE 754 binary64");
        }
        write_jcs_double(d, out);
    } else if (v.is_number_float()) {
        write_jcs_double(v.get<double>(), out);
    } else if (v.is_string()) {
        write_jcs_string(v.get_ref<const std::string&>(), out);
    } else if (v.is_array()) {
        out.push_back('[');
        bool first = true;
        for (const auto& el : v) {
            if (!first) out.push_back(',');
            first = false;
            write_jcs(el, out, depth + 1);
        }
        out.push_back(']');
    } else if (v.is_object()) {
        struct Entry {
            std::vector<uint16_t> utf16_key;
            const std::string* key;
            const nlohmann::json* val;
        };
        std::vector<Entry> entries;
        entries.reserve(v.size());
        for (auto it = v.begin(); it != v.end(); ++it) {
            entries.push_back(Entry{to_utf16_units(it.key()), &it.key(), &it.value()});
        }
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
            return a.utf16_key < b.utf16_key;
        });
        out.push_back('{');
        bool first = true;
        for (const auto& e : entries) {
            if (!first) out.push_back(',');
            first = false;
            write_jcs_string(*e.key, out);
            out.push_back(':');
            write_jcs(*e.val, out, depth + 1);
        }
        out.push_back('}');
    } else {
        throw Error(ErrorCode::InvalidArgument, "JCS: unsupported JSON value type");
    }
}

}  // namespace

std::string canonicalize_json(const nlohmann::json& value) {
    if (!json_value_within_depth(value, kMaxJsonNestingDepth)) {
        throw Error(ErrorCode::InvalidArgument, "JCS: maximum nesting depth exceeded");
    }
    std::string out;
    write_jcs(value, out, 0);
    return out;
}

std::string jcs_sha256_hex(const nlohmann::json& value) {
    return sha256_hex(canonicalize_json(value));
}

}  // namespace datazoo::link::core
