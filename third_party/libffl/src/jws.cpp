#include "jws.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <set>
#include <vector>

#include "crypto.hpp"
#include "util.hpp"

namespace ffy::jws {

namespace {

using json = nlohmann::json;

// Single-pass SAX parser rejecting duplicate object keys at every depth and bounding nesting depth.
class StrictSax : public json::json_sax_t {
public:
    explicit StrictSax(size_t max_depth) : max_depth_(max_depth) {}

    bool null() override { return emit(json(nullptr)); }
    bool boolean(bool v) override { return emit(json(v)); }
    bool number_integer(json::number_integer_t v) override { return emit(json(v)); }
    bool number_unsigned(json::number_unsigned_t v) override { return emit(json(v)); }
    bool number_float(json::number_float_t v, const std::string&) override { return emit(json(v)); }
    bool string(std::string& v) override { return emit(json(std::move(v))); }
    bool binary(json::binary_t& v) override { return emit(json(std::move(v))); }

    bool start_object(std::size_t) override {
        if (stack_.size() >= max_depth_) return fail("JSON nesting depth exceeded");
        stack_.push_back(Frame{true, json::object(), {}, {}, false});
        return true;
    }

    bool key(std::string& v) override {
        if (stack_.empty() || !stack_.back().is_object) return fail("unexpected JSON key");
        auto& frame = stack_.back();
        if (!frame.keys.insert(v).second) return fail("duplicate JSON key: " + v);
        frame.pending_key = std::move(v);
        frame.has_key = true;
        return true;
    }

    bool end_object() override {
        if (stack_.empty() || !stack_.back().is_object) return fail("unmatched object end");
        json obj = std::move(stack_.back().value);
        stack_.pop_back();
        return emit(std::move(obj));
    }

    bool start_array(std::size_t) override {
        if (stack_.size() >= max_depth_) return fail("JSON nesting depth exceeded");
        stack_.push_back(Frame{false, json::array(), {}, {}, false});
        return true;
    }

    bool end_array() override {
        if (stack_.empty() || stack_.back().is_object) return fail("unmatched array end");
        json arr = std::move(stack_.back().value);
        stack_.pop_back();
        return emit(std::move(arr));
    }

    bool parse_error(std::size_t, const std::string&, const json::exception& ex) override {
        if (error_.empty()) error_ = ex.what();
        return false;
    }

    bool ok() const { return error_.empty() && has_root_ && stack_.empty(); }
    const std::string& error() const { return error_; }
    json take_root() { return std::move(root_); }

private:
    struct Frame {
        bool is_object = false;
        json value;
        std::set<std::string> keys;
        std::string pending_key;
        bool has_key = false;
    };

    bool fail(std::string msg) {
        error_ = std::move(msg);
        return false;
    }

    bool emit(json v) {
        if (stack_.empty()) {
            if (has_root_) return fail("trailing JSON value");
            root_ = std::move(v);
            has_root_ = true;
            return true;
        }
        auto& top = stack_.back();
        if (top.is_object) {
            if (!top.has_key) return fail("missing JSON object key");
            top.value[top.pending_key] = std::move(v);
            top.pending_key.clear();
            top.has_key = false;
        } else {
            top.value.push_back(std::move(v));
        }
        return true;
    }

    size_t max_depth_;
    std::vector<Frame> stack_;
    json root_;
    bool has_root_ = false;
    std::string error_;
};

// Decode next UTF-8 code point starting at pos; advances pos. Throws Error on invalid UTF-8.
uint32_t next_codepoint(std::string_view s, size_t& pos) {
    unsigned char c0 = static_cast<unsigned char>(s[pos++]);
    if (c0 < 0x80) return c0;
    if ((c0 & 0xE0) == 0xC0) {
        if (pos >= s.size()) throw Error("invalid UTF-8");
        unsigned char c1 = static_cast<unsigned char>(s[pos++]);
        if ((c1 & 0xC0) != 0x80) throw Error("invalid UTF-8");
        uint32_t cp = ((c0 & 0x1Fu) << 6) | (c1 & 0x3Fu);
        if (cp < 0x80) throw Error("invalid UTF-8");
        return cp;
    }
    if ((c0 & 0xF0) == 0xE0) {
        if (pos + 1 >= s.size()) throw Error("invalid UTF-8");
        unsigned char c1 = static_cast<unsigned char>(s[pos++]);
        unsigned char c2 = static_cast<unsigned char>(s[pos++]);
        if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80) throw Error("invalid UTF-8");
        uint32_t cp = ((c0 & 0x0Fu) << 12) | ((c1 & 0x3Fu) << 6) | (c2 & 0x3Fu);
        if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) throw Error("invalid UTF-8");
        return cp;
    }
    if ((c0 & 0xF8) == 0xF0) {
        if (pos + 2 >= s.size()) throw Error("invalid UTF-8");
        unsigned char c1 = static_cast<unsigned char>(s[pos++]);
        unsigned char c2 = static_cast<unsigned char>(s[pos++]);
        unsigned char c3 = static_cast<unsigned char>(s[pos++]);
        if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) throw Error("invalid UTF-8");
        uint32_t cp = ((c0 & 0x07u) << 18) | ((c1 & 0x3Fu) << 12) | ((c2 & 0x3Fu) << 6) | (c3 & 0x3Fu);
        if (cp < 0x10000 || cp > 0x10FFFF) throw Error("invalid UTF-8");
        return cp;
    }
    throw Error("invalid UTF-8");
}

std::vector<uint16_t> to_utf16(std::string_view s) {
    std::vector<uint16_t> out;
    out.reserve(s.size());
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = next_codepoint(s, pos);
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

void append_jcs_string(std::string& out, std::string_view s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
}

void append_jcs_number(std::string& out, double v) {
    if (!std::isfinite(v)) throw Error("JCS: non-finite number");
    if (v == 0.0) {
        out.push_back('0');
        return;
    }
    const double av = std::abs(v);
    char buf[64];
    if (av >= 1e-6 && av < 1e21) {
        // Use scientific shortest round-trip (matches ECMAScript Number.prototype.toString / RFC 8785 §3.2.2.3).
        auto gr = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::scientific);
        if (gr.ec != std::errc{}) throw Error("JCS: number format failed");
        std::string gs(buf, gr.ptr);
        // Strip trailing fractional zeros in mantissa before expanding to fixed decimal.
        size_t start = gs[0] == '-' ? 1 : 0;
        size_t ep = gs.find_first_of("eE", start);
        std::string mant = gs.substr(start, ep - start);
        if (auto dot = mant.find('.'); dot != std::string::npos) {
            while (!mant.empty() && mant.back() == '0') mant.pop_back();
            if (!mant.empty() && mant.back() == '.') mant.pop_back();
        }
        int exp = std::stoi(gs.substr(ep + 1));
        std::string digits;
        int frac_len = 0;
        auto dp = mant.find('.');
        if (dp == std::string::npos) {
            digits = mant;
        } else {
            digits = mant.substr(0, dp) + mant.substr(dp + 1);
            frac_len = int(mant.size() - dp - 1);
        }
        int point = int(digits.size()) - frac_len + exp;
        if (start) out.push_back('-');
        if (point <= 0) {
            out += "0.";
            out.append(size_t(-point), '0');
            out += digits;
        } else if (point >= int(digits.size())) {
            out += digits;
            out.append(size_t(point) - digits.size(), '0');
        } else {
            out += digits.substr(0, size_t(point));
            out.push_back('.');
            out += digits.substr(size_t(point));
        }
        return;
    }
    auto res = std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::scientific);
    if (res.ec != std::errc{}) throw Error("JCS: number format failed");
    std::string s(buf, res.ptr);
    auto ep = s.find('e');
    std::string mant = s.substr(0, ep);
    if (auto dot = mant.find('.'); dot != std::string::npos) {
        while (!mant.empty() && mant.back() == '0') mant.pop_back();
        if (!mant.empty() && mant.back() == '.') mant.pop_back();
    }
    int exp = std::stoi(s.substr(ep + 1));
    out += mant;
    out.push_back('e');
    out.push_back(exp >= 0 ? '+' : '-');
    out += std::to_string(exp >= 0 ? exp : -exp);
}

void write_jcs(std::string& out, const json& v) {
    if (v.is_null()) {
        out += "null";
    } else if (v.is_boolean()) {
        out += v.get<bool>() ? "true" : "false";
    } else if (v.is_number_unsigned()) {
        const uint64_t u = v.get<uint64_t>();
        if (u > (1ULL << 53)) throw Error("JCS: integer exceeds IEEE 754 safe range (2^53)");
        out += std::to_string(u);
    } else if (v.is_number_integer()) {
        const int64_t iv = v.get<int64_t>();
        if (iv > (1LL << 53) || iv < -(1LL << 53)) throw Error("JCS: integer exceeds IEEE 754 safe range (+/-2^53)");
        out += std::to_string(iv);
    } else if (v.is_number_float()) {
        append_jcs_number(out, v.get<double>());
    } else if (v.is_string()) {
        append_jcs_string(out, v.get_ref<const std::string&>());
    } else if (v.is_array()) {
        out.push_back('[');
        for (size_t i = 0; i < v.size(); i++) {
            if (i > 0) out.push_back(',');
            write_jcs(out, v[i]);
        }
        out.push_back(']');
    } else if (v.is_object()) {
        struct Entry {
            std::vector<uint16_t> key16;
            const std::string* key;
            const json* val;
        };
        std::vector<Entry> entries;
        entries.reserve(v.size());
        for (auto it = v.begin(); it != v.end(); ++it) {
            entries.push_back({to_utf16(it.key()), &it.key(), &it.value()});
        }
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.key16 < b.key16; });
        out.push_back('{');
        for (size_t i = 0; i < entries.size(); i++) {
            if (i > 0) out.push_back(',');
            append_jcs_string(out, *entries[i].key);
            out.push_back(':');
            write_jcs(out, *entries[i].val);
        }
        out.push_back('}');
    } else {
        throw Error("JCS: unsupported JSON type");
    }
}

}  // namespace

std::string Token::str(const char* k) const {
    return header.contains(k) && header[k].is_string() ? header[k].get<std::string>() : std::string();
}

nlohmann::json parse_strict(std::string_view text, size_t max_depth) {
    // Reject raw NUL bytes because nlohmann::json::sax_parse treats '\0' as EOF.
    if (text.find('\0') != std::string_view::npos) throw Error("raw NUL byte in JSON");
    StrictSax sax(max_depth);
    bool parsed = json::sax_parse(text.begin(), text.end(), &sax);
    if (!parsed || !sax.ok()) throw Error(sax.error().empty() ? "malformed JSON" : sax.error());
    return sax.take_root();
}

std::optional<nlohmann::json> parse_strict_nothrow(std::string_view text, size_t max_depth) {
    try {
        return parse_strict(text, max_depth);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::string jcs_canonical(const nlohmann::json& value) {
    std::string out;
    write_jcs(out, value);
    return out;
}

std::string args_sha256(const nlohmann::json& args) {
    return b64url_encode(sha256(jcs_canonical(args.is_null() ? json::object() : args)));
}

Token parse(const std::string& s) {
    auto d1 = s.find('.');
    auto d2 = d1 == std::string::npos ? d1 : s.find('.', d1 + 1);
    if (d2 == std::string::npos || s.find('.', d2 + 1) != std::string::npos) throw Error("not a compact JWS");
    Token t;
    t.header = parse_strict(b64url_decode(s.substr(0, d1)));
    t.payload = b64url_decode(s.substr(d1 + 1, d2 - d1 - 1));
    t.sig = b64url_decode(s.substr(d2 + 1));
    if (!t.header.is_object()) throw Error("malformed JWS header");
    // Reject dangerous RFC 7515 / RFC 7797 header parameters that redirect key lookup, compression, or raw payload.
    for (const char* forbidden : {"crit", "jku", "jwk", "x5u", "x5c", "zip"}) {
        if (t.header.contains(forbidden)) throw Error(std::string("disallowed JWS header: ") + forbidden);
    }
    if (t.header.contains("b64") && (!t.header["b64"].is_boolean() || !t.header["b64"].get<bool>()))
        throw Error("disallowed JWS header: b64");
    t.input = s.substr(0, d2);
    return t;
}

std::string encode(const nlohmann::json& header, const nlohmann::json& claims, const std::function<std::string(const std::string&)>& sign) {
    std::string input = b64url_encode(header.dump()) + "." + b64url_encode(claims.dump());
    return input + "." + b64url_encode(sign(input));
}

}  // namespace ffy::jws
