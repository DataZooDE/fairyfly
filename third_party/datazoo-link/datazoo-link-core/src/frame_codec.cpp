#include "datazoo/link/core/frame_codec.hpp"

#include <limits>
#include <set>

#include "datazoo/link/core/canonical_json.hpp"
#include "datazoo/link/core/crypto.hpp"
#include "datazoo/link/core/errors.hpp"

namespace datazoo::link::core {

std::string_view frame_type_to_string(FrameType type) noexcept {
    switch (type) {
        case FrameType::Hello: return "hello";
        case FrameType::Challenge: return "challenge";
        case FrameType::Proof: return "proof";
        case FrameType::Ready: return "ready";
        case FrameType::Catalog: return "catalog";
        case FrameType::Req: return "req";
        case FrameType::Chunk: return "chunk";
        case FrameType::Window: return "window";
        case FrameType::Event: return "event";
        case FrameType::Res: return "res";
        case FrameType::Cancel: return "cancel";
        case FrameType::CancelAck: return "cancel_ack";
        case FrameType::Approval: return "approval";
        case FrameType::TrustUpdate: return "trust_update";
        case FrameType::Ping: return "ping";
        case FrameType::Pong: return "pong";
        case FrameType::Goaway: return "goaway";
    }
    return "unknown";
}

std::optional<FrameType> frame_type_from_string(std::string_view name) noexcept {
    if (name == "hello") return FrameType::Hello;
    if (name == "challenge") return FrameType::Challenge;
    if (name == "proof") return FrameType::Proof;
    if (name == "ready") return FrameType::Ready;
    if (name == "catalog") return FrameType::Catalog;
    if (name == "req") return FrameType::Req;
    if (name == "chunk") return FrameType::Chunk;
    if (name == "window") return FrameType::Window;
    if (name == "event") return FrameType::Event;
    if (name == "res") return FrameType::Res;
    if (name == "cancel") return FrameType::Cancel;
    if (name == "cancel_ack") return FrameType::CancelAck;
    if (name == "approval") return FrameType::Approval;
    if (name == "trust_update") return FrameType::TrustUpdate;
    if (name == "ping") return FrameType::Ping;
    if (name == "pong") return FrameType::Pong;
    if (name == "goaway") return FrameType::Goaway;
    return std::nullopt;
}

bool is_control_frame(FrameType type) noexcept {
    switch (type) {
        case FrameType::Hello:
        case FrameType::Challenge:
        case FrameType::Proof:
        case FrameType::Ready:
        case FrameType::Catalog:
        case FrameType::Approval:
        case FrameType::TrustUpdate:
        case FrameType::Ping:
        case FrameType::Pong:
        case FrameType::Goaway:
            return true;
        default:
            return false;
    }
}

bool is_out_of_band_priority(FrameType type) noexcept {
    switch (type) {
        case FrameType::Cancel:
        case FrameType::CancelAck:
        case FrameType::Ping:
        case FrameType::Pong:
        case FrameType::Goaway:
            return true;
        default:
            return false;
    }
}

namespace {

// Upper bound on base64-encoded string length for kMaxFrameRawBytes (256 KiB).
constexpr size_t kMaxFrameB64Len = ((kMaxFrameRawBytes + 2) / 3) * 4;
constexpr size_t kMaxWireFrameBytes = kMaxFrameB64Len + (64u << 10);

bool is_closed_code_token(std::string_view s) noexcept {
    if (s.size() > 64) return false;
    for (unsigned char c : s) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')) {
            return false;
        }
    }
    return true;
}

// Strict allowlist validation for Frame::meta: {gw_code, error_code, row_count, duration_ms}.
bool validate_meta_allowlist(const nlohmann::json& meta) noexcept {
    if (meta.is_null()) return true;
    if (!meta.is_object()) return false;
    for (auto it = meta.begin(); it != meta.end(); ++it) {
        const std::string& k = it.key();
        const auto& v = it.value();
        if (k == "gw_code" || k == "error_code") {
            if (!v.is_string() || !is_closed_code_token(v.get_ref<const std::string&>())) return false;
        } else if (k == "row_count" || k == "duration_ms") {
            if (!v.is_number_integer()) return false;
            if (v.is_number_unsigned()) {
                if (v.get<uint64_t>() > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return false;
            } else if (v.get<int64_t>() < 0) {
                return false;
            }
        } else {
            return false;  // reject any non-allowlisted metadata key!
        }
    }
    return true;
}

bool validate_invariants(const Frame& f, std::string& err) {
    if (!f.payload_b64.empty()) {
        if (f.payload_b64.size() > kMaxFrameB64Len) {
            err = "frame raw payload exceeds 256 KiB limit";
            return false;
        }
        std::string raw;
        try {
            raw = b64std_decode(f.payload_b64);
        } catch (const Error&) {
            err = "invalid payload base64";
            return false;
        }
        if (raw.size() > kMaxFrameRawBytes) {
            err = "frame raw payload exceeds 256 KiB limit";
            return false;
        }
    }
    if (!validate_meta_allowlist(f.meta)) {
        err = "meta contains disallowed key or invalid type";
        return false;
    }
    if (!f.catalog.is_null() && !json_value_within_depth(f.catalog, kMaxJsonNestingDepth - 1)) {
        err = "catalog exceeds maximum nesting depth";
        return false;
    }
    if (f.http_status != 0 && (f.http_status < 100 || f.http_status > 599)) {
        err = "http_status out of valid range 100..599";
        return false;
    }
    if (is_control_frame(f.type) && f.stream_id != 0) {
        err = "control frame must have stream_id == 0";
        return false;
    }
    switch (f.type) {
        case FrameType::Req:
            if (f.stream_id == 0 || (f.stream_id % 2) == 0) {
                err = "req stream_id must be odd and non-zero";
                return false;
            }
            if (f.seq != 0) {
                err = "req frame must have seq == 0";
                return false;
            }
            break;
        case FrameType::Chunk:
        case FrameType::Event:
        case FrameType::Res:
        case FrameType::Cancel:
        case FrameType::CancelAck:
            if (f.stream_id == 0) {
                err = "stream frame must have non-zero stream_id";
                return false;
            }
            break;
        case FrameType::Window:
            if (f.stream_id == 0) {
                err = "window frame must have non-zero stream_id";
                return false;
            }
            if (f.credit_bytes == 0) {
                err = "window frame must have credit_bytes > 0";
                return false;
            }
            break;
        default:
            break;
    }
    return true;
}

}  // namespace

std::string FrameCodec::encode(const Frame& f) {
    std::string err;
    if (!validate_invariants(f, err)) {
        throw Error(err.find("256 KiB") != std::string::npos
                        ? ErrorCode::PayloadTooLarge
                        : ErrorCode::ProtocolViolation,
                    err);
    }

    nlohmann::json j = nlohmann::json::object();
    j["t"] = std::string(frame_type_to_string(f.type));
    if (f.stream_id != 0) j["stream_id"] = f.stream_id;
    if (f.seq != 0 || f.type == FrameType::Req) j["seq"] = f.seq;
    if (f.eof) j["eof"] = true;
    if (f.credit_bytes != 0) j["credit_bytes"] = f.credit_bytes;

    auto put_s = [&](const char* k, const std::string& v) {
        if (!v.empty()) j[k] = v;
    };
    put_s("id", f.id);
    put_s("proto", f.proto);
    put_s("outpost_id", f.outpost_id);
    put_s("tenant_id", f.tenant_id);
    put_s("outpost_version", f.outpost_version);
    put_s("link_session_id", f.link_session_id);
    put_s("gw_version", f.gw_version);
    put_s("shard_id", f.shard_id);
    if (f.min_gw_proto != 0) j["min_gw_proto"] = f.min_gw_proto;
    if (f.max_conn_s != 0) j["max_conn_s"] = f.max_conn_s;
    if (f.heartbeat_s != 0) j["heartbeat_s"] = f.heartbeat_s;
    if (f.reconnect_before_s != 0) j["reconnect_before_s"] = f.reconnect_before_s;
    if (f.enrollment_gen != 0) j["enrollment_gen"] = f.enrollment_gen;
    if (f.bundle_version != 0) j["bundle_version"] = f.bundle_version;
    put_s("nonce_c", f.nonce_c);
    put_s("nonce_g", f.nonce_g);
    put_s("sig", f.sig);
    put_s("reason", f.reason);
    put_s("token", f.token);
    put_s("bundle_jwt", f.bundle_jwt);
    if (!f.caps.empty()) j["caps"] = f.caps;
    if (f.deadline_ms != 0) j["deadline_ms"] = f.deadline_ms;
    if (f.retry_after_ms != 0) j["retry_after_ms"] = f.retry_after_ms;
    if (f.ts_ms != 0) j["ts_ms"] = f.ts_ms;

    put_s("channel", f.channel);
    put_s("method", f.method);
    put_s("path", f.path);
    if (!f.headers.empty()) j["headers"] = f.headers;
    if (f.http_status != 0) j["status"] = f.http_status;
    put_s("assertion", f.assertion);
    if (!f.payload_b64.empty()) {
        j[f.type == FrameType::Chunk ? "data_b64" : "body_b64"] = f.payload_b64;
    }
    put_s("kind", f.event_kind);
    put_s("state", f.cancel_state);
    put_s("catalog_hash", f.catalog_hash);
    put_s("policy_fp", f.policy_fp);
    put_s("sap_sid", f.sap_sid);
    put_s("sap_client", f.sap_client);
    if (!f.catalog.is_null()) j["catalog"] = f.catalog;
    if (!f.meta.is_null()) j["meta"] = f.meta;
    std::string wire = j.dump();
    if (wire.size() > kMaxWireFrameBytes) {
        throw Error(ErrorCode::PayloadTooLarge, "encoded frame exceeds maximum wire size");
    }
    return wire;
}

std::optional<Frame> FrameCodec::decode(std::string_view wire_text) {
    // Reject oversized, deeply nested, or duplicate-key JSON frames in a single SAX pass.
    if (wire_text.size() > kMaxWireFrameBytes) return std::nullopt;
    auto parsed = parse_strict_json(wire_text, kMaxJsonNestingDepth);
    if (!parsed.has_value() || !parsed->is_object()) return std::nullopt;
    const nlohmann::json& j = *parsed;

    // Reject unknown security-relevant top-level fields while ignoring unknown optional fields
    // (preserves N/N-1 forward compatibility during rolling upgrades).
    static const std::set<std::string_view> kKnownFrameFields = {
        "t", "stream_id", "seq", "eof", "credit_bytes", "id", "proto", "outpost_id",
        "tenant_id", "outpost_version", "link_session_id", "gw_version", "shard_id",
        "min_gw_proto", "max_conn_s", "heartbeat_s", "reconnect_before_s", "enrollment_gen",
        "bundle_version", "nonce_c", "nonce_g", "sig", "reason", "token", "bundle_jwt",
        "caps", "deadline_ms", "retry_after_ms", "ts_ms", "channel", "method", "path",
        "headers", "status", "assertion", "data_b64", "body_b64", "kind", "state",
        "catalog_hash", "policy_fp", "sap_sid", "sap_client", "catalog", "meta",
    };
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (!kKnownFrameFields.count(it.key()) && is_security_relevant_unknown_field(it.key())) {
            return std::nullopt;
        }
    }

    auto t_it = j.find("t");
    if (t_it == j.end() || !t_it->is_string()) return std::nullopt;
    auto type = frame_type_from_string(t_it->get_ref<const std::string&>());
    if (!type) return std::nullopt;

    Frame f;
    f.type = *type;

    auto get_s = [&](const char* k, std::string& dst) -> bool {
        auto it = j.find(k);
        if (it == j.end()) return true;
        if (!it->is_string()) return false;
        dst = it->get<std::string>();
        return true;
    };
    auto get_u64 = [&](const char* k, uint64_t& dst) -> bool {
        auto it = j.find(k);
        if (it == j.end()) return true;
        if (!it->is_number_integer()) return false;
        if (it->is_number_unsigned()) {
            dst = it->get<uint64_t>();
            return true;
        }
        int64_t v = it->get<int64_t>();
        if (v < 0) return false;
        dst = static_cast<uint64_t>(v);
        return true;
    };
    auto get_u32 = [&](const char* k, uint32_t& dst) -> bool {
        uint64_t tmp = 0;
        if (!get_u64(k, tmp) || tmp > std::numeric_limits<uint32_t>::max()) return false;
        dst = static_cast<uint32_t>(tmp);
        return true;
    };
    auto get_i64 = [&](const char* k, int64_t& dst) -> bool {
        auto it = j.find(k);
        if (it == j.end()) return true;
        if (!it->is_number_integer()) return false;
        if (it->is_number_unsigned()) {
            uint64_t u = it->get<uint64_t>();
            if (u > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return false;
            dst = static_cast<int64_t>(u);
            return true;
        }
        dst = it->get<int64_t>();
        return true;
    };

    if (!get_u64("stream_id", f.stream_id)) return std::nullopt;
    if (!get_u32("seq", f.seq)) return std::nullopt;
    if (!get_u32("credit_bytes", f.credit_bytes)) return std::nullopt;
    if (auto it = j.find("eof"); it != j.end()) {
        if (!it->is_boolean()) return std::nullopt;
        f.eof = it->get<bool>();
    }

    if (!get_s("id", f.id) || !get_s("proto", f.proto) ||
        !get_s("outpost_id", f.outpost_id) || !get_s("tenant_id", f.tenant_id) ||
        !get_s("outpost_version", f.outpost_version) || !get_s("link_session_id", f.link_session_id) ||
        !get_s("gw_version", f.gw_version) || !get_s("shard_id", f.shard_id) ||
        !get_u32("min_gw_proto", f.min_gw_proto) || !get_i64("max_conn_s", f.max_conn_s) ||
        !get_i64("heartbeat_s", f.heartbeat_s) || !get_i64("reconnect_before_s", f.reconnect_before_s) ||
        !get_u64("enrollment_gen", f.enrollment_gen) || !get_u64("bundle_version", f.bundle_version) ||
        !get_s("nonce_c", f.nonce_c) || !get_s("nonce_g", f.nonce_g) ||
        !get_s("sig", f.sig) || !get_s("reason", f.reason) ||
        !get_s("token", f.token) || !get_s("bundle_jwt", f.bundle_jwt) ||
        !get_i64("deadline_ms", f.deadline_ms) || !get_i64("retry_after_ms", f.retry_after_ms) ||
        !get_i64("ts_ms", f.ts_ms) || !get_s("channel", f.channel) ||
        !get_s("method", f.method) || !get_s("path", f.path) ||
        !get_s("assertion", f.assertion) || !get_s("kind", f.event_kind) ||
        !get_s("state", f.cancel_state) || !get_s("catalog_hash", f.catalog_hash) ||
        !get_s("policy_fp", f.policy_fp) || !get_s("sap_sid", f.sap_sid) ||
        !get_s("sap_client", f.sap_client)) {
        return std::nullopt;
    }

    if (auto it = j.find("caps"); it != j.end()) {
        if (!it->is_array()) return std::nullopt;
        for (const auto& c : *it) {
            if (!c.is_string()) return std::nullopt;
            f.caps.push_back(c.get<std::string>());
        }
    }
    if (auto it = j.find("headers"); it != j.end()) {
        if (!it->is_object()) return std::nullopt;
        for (auto h = it->begin(); h != it->end(); ++h) {
            if (!h.value().is_string()) return std::nullopt;
            f.headers[h.key()] = h.value().get<std::string>();
        }
    }
    if (auto it = j.find("status"); it != j.end()) {
        int64_t status = 0;
        if (!get_i64("status", status) || status < 100 || status > 599) return std::nullopt;
        f.http_status = static_cast<int>(status);
    }

    // Enforce data_b64 for Chunk, body_b64 for all other payload-carrying frames.
    const bool has_data = j.contains("data_b64");
    const bool has_body = j.contains("body_b64");
    if (has_data && has_body) return std::nullopt;
    if (f.type == FrameType::Chunk) {
        if (has_body) return std::nullopt;
        if (has_data && !get_s("data_b64", f.payload_b64)) return std::nullopt;
    } else {
        if (has_data) return std::nullopt;
        if (has_body && !get_s("body_b64", f.payload_b64)) return std::nullopt;
    }

    if (auto it = j.find("catalog"); it != j.end()) f.catalog = *it;
    if (auto it = j.find("meta"); it != j.end()) f.meta = *it;

    std::string err;
    if (!validate_invariants(f, err)) return std::nullopt;
    return f;
}

bool StreamSequenceTracker::accept(uint64_t stream_id, uint32_t seq) {
    auto it = next_seq_.find(stream_id);
    if (it == next_seq_.end()) {
        if (seq != 0 || next_seq_.size() >= max_entries_) {
            return false;
        }
        next_seq_.emplace(stream_id, 1u);
        return true;
    }
    uint32_t expected = it->second;
    if (seq != expected || expected == std::numeric_limits<uint32_t>::max()) {
        return false;  // Prevent sequence gaps and uint32_t wraparound back to 0.
    }
    it->second = expected + 1;
    return true;
}

void StreamSequenceTracker::erase(uint64_t stream_id) {
    next_seq_.erase(stream_id);
}

std::optional<uint32_t> StreamSequenceTracker::expected_next(uint64_t stream_id) const {
    auto it = next_seq_.find(stream_id);
    if (it == next_seq_.end()) return std::nullopt;
    return it->second;
}

bool StreamFlowWindow::consume(size_t payload_bytes) noexcept {
    if (payload_bytes > remaining_) return false;
    remaining_ -= payload_bytes;
    return true;
}

void StreamFlowWindow::grant(size_t credit_bytes) noexcept {
    if (credit_bytes >= max_window_ || remaining_ > max_window_ - credit_bytes) {
        remaining_ = max_window_;
    } else {
        remaining_ += credit_bytes;
    }
}

bool OutOfBandFrameQueue::push(Frame f) {
    if (is_out_of_band_priority(f.type)) {
        if (oob_.size() >= max_oob_) return false;
        oob_.push_back(std::move(f));
        return true;
    }
    if (data_.size() >= max_data_) return false;
    data_.push_back(std::move(f));
    return true;
}

std::optional<Frame> OutOfBandFrameQueue::pop() {
    if (!oob_.empty()) {
        Frame f = std::move(oob_.front());
        oob_.pop_front();
        return f;
    }
    if (!data_.empty()) {
        Frame f = std::move(data_.front());
        data_.pop_front();
        return f;
    }
    return std::nullopt;
}

}  // namespace datazoo::link::core
