#include "dz_wire.hpp"

#include <algorithm>

#include "crypto.hpp"
#include "jws.hpp"

namespace ffy::dz_wire {

namespace {
namespace dz = datazoo::link::core;
using json = nlohmann::json;

std::string b64_bytes(std::string_view raw) {
    return b64std_encode(raw);
}

std::optional<std::string> decode_b64(const std::string& b64) {
    if (b64.empty()) return std::string();
    try {
        return b64std_decode(b64);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<json> parse_json_obj(std::string_view raw) {
    auto parsed = jws::parse_strict_nothrow(raw);
    if (!parsed || !parsed->is_object()) return std::nullopt;
    return parsed;
}

std::optional<proto::Frame> finish_req(const std::string& req_id,
                                       const std::string& assertion,
                                       int64_t deadline_ms,
                                       const std::string& raw_body,
                                       bool* protocol_error) {
    if (req_id.empty()) {
        if (protocol_error) *protocol_error = true;
        return std::nullopt;
    }
    auto body = parse_json_obj(raw_body);
    if (!body) {
        if (protocol_error) *protocol_error = true;
        return std::nullopt;
    }
    proto::Frame out;
    out.t = proto::TReq;
    out.id = req_id;
    out.assertion = assertion;
    out.deadline_ms = deadline_ms;
    if (body->contains("rpc")) out.rpc = (*body)["rpc"];
    if (body->contains("approval") && (*body)["approval"].is_string())
        out.approval = (*body)["approval"].get<std::string>();
    if (body->contains("trail")) out.trail = (*body)["trail"];

    // Enforce Fairyfly's ToolGrammar on incoming tools/call requests over datazoo-link/1.
    if (out.rpc.is_object() && out.rpc.contains("method") && out.rpc["method"].is_string() &&
        out.rpc["method"].get<std::string>() == "tools/call") {
        if (!out.rpc.contains("params") || !out.rpc["params"].is_object() ||
            !out.rpc["params"].contains("name") || !out.rpc["params"]["name"].is_string() ||
            !tool_grammar().is_valid(out.rpc["params"]["name"].get<std::string>())) {
            if (protocol_error) *protocol_error = true;
            return std::nullopt;
        }
    }
    return out;
}

std::optional<proto::Frame> finish_res(const std::string& req_id,
                                       const std::string& raw_body,
                                       bool* protocol_error) {
    auto body = parse_json_obj(raw_body);
    if (!body) {
        if (protocol_error) *protocol_error = true;
        return std::nullopt;
    }
    proto::Frame out;
    out.t = proto::TRes;
    out.id = req_id;
    if (body->contains("rpc")) out.rpc = (*body)["rpc"];
    if (body->contains("error") && (*body)["error"].is_object()) {
        const auto& err = (*body)["error"];
        out.error = proto::Error{err.value("code", ""), err.value("message", "")};
    }
    if (body->contains("approval") && (*body)["approval"].is_string())
        out.approval = (*body)["approval"].get<std::string>();
    return out;
}

void append_chunked(std::vector<dz::Frame>& out,
                    dz::Frame first,
                    std::string_view raw_bytes) {
    if (raw_bytes.size() <= kMaxRawSliceBytes) {
        first.seq = 0;
        first.eof = true;
        first.payload_b64 = b64_bytes(raw_bytes);
        out.push_back(std::move(first));
        return;
    }
    const uint64_t sid = first.stream_id;
    const std::string id = first.id;
    first.seq = 0;
    first.eof = false;
    first.payload_b64 = b64_bytes(raw_bytes.substr(0, kMaxRawSliceBytes));
    out.push_back(std::move(first));
    uint32_t seq = 1;
    for (size_t off = kMaxRawSliceBytes; off < raw_bytes.size(); off += kMaxRawSliceBytes, seq++) {
        dz::Frame ch;
        ch.type = dz::FrameType::Chunk;
        ch.stream_id = sid;
        ch.seq = seq;
        ch.id = id;
        ch.eof = (off + kMaxRawSliceBytes >= raw_bytes.size());
        ch.payload_b64 = b64_bytes(raw_bytes.substr(off, kMaxRawSliceBytes));
        out.push_back(std::move(ch));
    }
}
}  // namespace

dz::ToolGrammar tool_grammar() noexcept {
    return dz::ToolGrammar::simple_identifier(128);
}

std::vector<std::string> default_caps() {
    return {
        proto::kCapTrail,
        proto::kCapTrailBlur,
        proto::kCapTcodes,
        proto::kCapCancel,
        proto::kCapPopupGuard,
        proto::kCapApproval,
        proto::kCapApprovalPolicy,
        proto::kCapAssertionBind,
        proto::kCapSignedControl,
    };
}

uint64_t StreamIdMap::get_or_assign_odd(const std::string& req_id) {
    std::lock_guard<std::mutex> l(mu_);
    if (auto it = id_to_stream_.find(req_id); it != id_to_stream_.end()) return it->second;
    const uint64_t sid = next_odd_;
    next_odd_ += 2;
    id_to_stream_[req_id] = sid;
    stream_to_id_[sid] = req_id;
    return sid;
}

void StreamIdMap::bind(const std::string& req_id, uint64_t stream_id) {
    if (req_id.empty() || stream_id == 0) return;
    std::lock_guard<std::mutex> l(mu_);
    if (auto it = id_to_stream_.find(req_id); it != id_to_stream_.end() && it->second != stream_id) {
        stream_to_id_.erase(it->second);
    }
    if (auto it = stream_to_id_.find(stream_id); it != stream_to_id_.end() && it->second != req_id) {
        id_to_stream_.erase(it->second);
    }
    id_to_stream_[req_id] = stream_id;
    stream_to_id_[stream_id] = req_id;
    if ((stream_id % 2) == 1 && stream_id >= next_odd_) next_odd_ = stream_id + 2;
}

std::optional<uint64_t> StreamIdMap::find_stream(const std::string& req_id) const {
    std::lock_guard<std::mutex> l(mu_);
    auto it = id_to_stream_.find(req_id);
    if (it == id_to_stream_.end()) return std::nullopt;
    return it->second;
}

std::optional<std::string> StreamIdMap::find_req_id(uint64_t stream_id) const {
    std::lock_guard<std::mutex> l(mu_);
    auto it = stream_to_id_.find(stream_id);
    if (it == stream_to_id_.end()) return std::nullopt;
    return it->second;
}

void StreamIdMap::erase_req(const std::string& req_id) {
    std::lock_guard<std::mutex> l(mu_);
    if (auto it = id_to_stream_.find(req_id); it != id_to_stream_.end()) {
        stream_to_id_.erase(it->second);
        id_to_stream_.erase(it);
    }
}

void StreamIdMap::erase_stream(uint64_t stream_id) {
    std::lock_guard<std::mutex> l(mu_);
    if (auto it = stream_to_id_.find(stream_id); it != stream_to_id_.end()) {
        id_to_stream_.erase(it->second);
        stream_to_id_.erase(it);
    }
}

size_t StreamIdMap::size() const {
    std::lock_guard<std::mutex> l(mu_);
    return id_to_stream_.size();
}

std::vector<dz::Frame> to_datazoo_frames(const proto::Frame& f, StreamIdMap& streams) {
    std::vector<dz::Frame> frames;
    dz::Frame out;
    if (f.t == proto::THello) {
        out.type = dz::FrameType::Hello;
        out.proto = std::string(dz::kProtoVersion);
        out.outpost_id = f.device_id;
        out.tenant_id = f.tenant;
        out.outpost_version = f.agent_version;
        out.nonce_c = f.nonce_c;
        out.caps = f.caps;
        frames.push_back(std::move(out));
        return frames;
    }
    if (f.t == proto::TChallenge) {
        out.type = dz::FrameType::Challenge;
        out.nonce_g = f.nonce_g;
        frames.push_back(std::move(out));
        return frames;
    }
    if (f.t == proto::TProof) {
        out.type = dz::FrameType::Proof;
        out.sig = f.sig;
        frames.push_back(std::move(out));
        return frames;
    }
    if (f.t == proto::TReady) {
        out.type = dz::FrameType::Ready;
        out.proto = std::string(dz::kProtoVersion);
        out.link_session_id = f.session;
        out.caps = f.caps;
        json ctl = json::object();
        if (!f.trail.is_null()) ctl["trail"] = f.trail;
        if (!f.trail_sig.empty()) ctl["trail_sig"] = f.trail_sig;
        if (!f.policy.is_null()) ctl["policy"] = f.policy;
        if (!f.policy_sig.empty()) ctl["policy_sig"] = f.policy_sig;
        if (!ctl.empty()) out.payload_b64 = b64_bytes(ctl.dump());
        frames.push_back(std::move(out));
        return frames;
    }
    if (f.t == proto::TCatalog) {
        out.type = dz::FrameType::Catalog;
        out.catalog = f.tools;
        frames.push_back(std::move(out));
        return frames;
    }
    if (f.t == proto::TReq) {
        out.type = dz::FrameType::Req;
        out.stream_id = streams.get_or_assign_odd(f.id);
        out.channel = "mcp";
        out.id = f.id;
        out.assertion = f.assertion;
        out.deadline_ms = f.deadline_ms;
        json body = {{"rpc", f.rpc}};
        if (!f.approval.empty()) body["approval"] = f.approval;
        if (!f.trail.is_null()) body["trail"] = f.trail;
        append_chunked(frames, std::move(out), body.dump());
        return frames;
    }
    if (f.t == proto::TRes) {
        out.type = dz::FrameType::Res;
        out.stream_id = streams.get_or_assign_odd(f.id);
        out.id = f.id;
        json body = json::object();
        if (!f.rpc.is_null()) body["rpc"] = f.rpc;
        if (f.error) body["error"] = {{"code", f.error->code}, {"message", f.error->message}};
        if (!f.approval.empty()) body["approval"] = f.approval;
        append_chunked(frames, std::move(out), body.dump());
        return frames;
    }
    if (f.t == proto::TCancel) {
        out.type = dz::FrameType::Cancel;
        out.stream_id = streams.get_or_assign_odd(f.id);
        out.id = f.id;
        frames.push_back(std::move(out));
        return frames;
    }
    if (f.t == kTypeCancelAck) {
        out.type = dz::FrameType::CancelAck;
        out.stream_id = streams.find_stream(f.id).value_or(kControlEventStreamId);
        out.id = f.id;
        out.cancel_state = f.kind.empty() ? "cancelled" : f.kind;
        frames.push_back(std::move(out));
        return frames;
    }
    if (f.t == proto::TEvt) {
        out.type = dz::FrameType::Event;
        out.stream_id = f.id.empty() ? kControlEventStreamId : streams.get_or_assign_odd(f.id);
        out.id = f.id;
        out.event_kind = f.kind.empty() ? "progress" : f.kind;
        json body = json::object();
        if (!f.approval.empty()) body["approval"] = f.approval;
        out.payload_b64 = b64_bytes(body.dump());
        frames.push_back(std::move(out));
        return frames;
    }
    if (f.t == proto::TTrail) {
        out.type = dz::FrameType::Event;
        out.stream_id = kControlEventStreamId;
        out.event_kind = "ffy_trail";
        json body = json::object();
        if (!f.trail.is_null()) body["trail"] = f.trail;
        if (!f.trail_sig.empty()) body["trail_sig"] = f.trail_sig;
        out.payload_b64 = b64_bytes(body.dump());
        frames.push_back(std::move(out));
        return frames;
    }
    if (f.t == proto::TPolicy) {
        out.type = dz::FrameType::Event;
        out.stream_id = kControlEventStreamId;
        out.event_kind = "ffy_policy";
        json body = json::object();
        if (!f.policy.is_null()) body["policy"] = f.policy;
        if (!f.policy_sig.empty()) body["policy_sig"] = f.policy_sig;
        out.payload_b64 = b64_bytes(body.dump());
        frames.push_back(std::move(out));
        return frames;
    }
    if (f.t == proto::TStep) {
        out.type = dz::FrameType::Event;
        out.stream_id = f.id.empty() ? kControlEventStreamId : streams.get_or_assign_odd(f.id);
        out.id = f.id;
        out.event_kind = "ffy_step";
        out.payload_b64 = b64_bytes(json{{"step", f.step}}.dump());
        frames.push_back(std::move(out));
        return frames;
    }
    if (f.t == proto::TShot) {
        // Decode screenshot base64 once and slice raw bytes into <= 160 KiB frames (no double-base64 bloat!).
        std::string raw_png;
        try { raw_png = b64std_decode(f.data); } catch (const std::exception&) { return frames; }
        const uint64_t sid = f.id.empty() ? kControlEventStreamId : streams.get_or_assign_odd(f.id);
        const size_t total = raw_png.size();
        uint32_t seq = static_cast<uint32_t>(std::max(0, f.seq));
        size_t off = 0;
        do {
            const size_t n = std::min(kMaxRawSliceBytes, total - off);
            dz::Frame sh;
            sh.type = dz::FrameType::Event;
            sh.stream_id = sid;
            sh.id = f.id;
            sh.seq = seq++;
            sh.event_kind = "ffy_shot";
            sh.eof = (off + n >= total) && f.last;
            sh.reason = f.kind;  // "before" | "after"
            sh.payload_b64 = b64_bytes(std::string_view(raw_png).substr(off, n));
            frames.push_back(std::move(sh));
            off += n;
        } while (off < total);
        return frames;
    }
    if (f.t == proto::TPing) {
        out.type = dz::FrameType::Ping;
        frames.push_back(std::move(out));
        return frames;
    }
    if (f.t == proto::TPong) {
        out.type = dz::FrameType::Pong;
        frames.push_back(std::move(out));
        return frames;
    }
    if (f.t == proto::TGoaway) {
        out.type = dz::FrameType::Goaway;
        out.reason = f.kind;
        out.retry_after_ms = f.retry_after_ms;
        frames.push_back(std::move(out));
        return frames;
    }
    return frames;
}

void Reassembler::drop_stream(uint64_t key) {
    if (auto it = pending_.find(key); it != pending_.end()) {
        if (total_bytes_ >= it->second.buf.size()) total_bytes_ -= it->second.buf.size();
        else total_bytes_ = 0;
        pending_.erase(it);
    }
}

void Reassembler::drop_shots_for(const std::string& req_id) {
    if (req_id.empty()) return;
    shot_state_.erase(req_id + "\nbefore");
    shot_state_.erase(req_id + "\nafter");
}

std::optional<proto::Frame> Reassembler::ingest(const dz::Frame& dzf,
                                                StreamIdMap& streams,
                                                bool* protocol_error) {
    if (protocol_error) *protocol_error = false;
    auto fail = [&]() -> std::optional<proto::Frame> {
        if (protocol_error) *protocol_error = true;
        return std::nullopt;
    };
    proto::Frame out;
    switch (dzf.type) {
        case dz::FrameType::Hello:
            if (!dzf.proto.empty() && dzf.proto != dz::kProtoVersion) return fail();
            out.t = proto::THello;
            out.proto = proto::kVersion;
            out.device_id = dzf.outpost_id;
            out.tenant = dzf.tenant_id;
            out.agent_version = dzf.outpost_version;
            out.nonce_c = dzf.nonce_c;
            out.caps = dzf.caps;
            return out;
        case dz::FrameType::Challenge:
            out.t = proto::TChallenge;
            out.nonce_g = dzf.nonce_g;
            return out;
        case dz::FrameType::Proof:
            out.t = proto::TProof;
            out.sig = dzf.sig;
            return out;
        case dz::FrameType::Ready:
            out.t = proto::TReady;
            out.session = dzf.link_session_id;
            out.caps = dzf.caps;
            if (!dzf.payload_b64.empty()) {
                auto raw = decode_b64(dzf.payload_b64);
                auto ctl = raw ? parse_json_obj(*raw) : std::nullopt;
                if (!ctl) return fail();
                if (ctl->contains("trail")) out.trail = (*ctl)["trail"];
                if (ctl->contains("trail_sig") && (*ctl)["trail_sig"].is_string())
                    out.trail_sig = (*ctl)["trail_sig"].get<std::string>();
                if (ctl->contains("policy")) out.policy = (*ctl)["policy"];
                if (ctl->contains("policy_sig") && (*ctl)["policy_sig"].is_string())
                    out.policy_sig = (*ctl)["policy_sig"].get<std::string>();
            }
            return out;
        case dz::FrameType::Catalog:
            out.t = proto::TCatalog;
            out.tools = dzf.catalog;
            return out;
        case dz::FrameType::Req: {
            if (!dzf.channel.empty() && dzf.channel != "mcp") return fail();
            if (dzf.id.empty() || dzf.stream_id == 0 || (dzf.stream_id % 2) == 0) return fail();
            if (pending_.count(dzf.stream_id)) return fail();
            auto raw = decode_b64(dzf.payload_b64);
            if (!raw) return fail();
            streams.bind(dzf.id, dzf.stream_id);
            if (dzf.eof) return finish_req(dzf.id, dzf.assertion, dzf.deadline_ms, *raw, protocol_error);
            if (pending_.size() >= kMaxTrackedStreams || total_bytes_ + raw->size() > kMaxReassembledBytes)
                return fail();
            PendingStream ps;
            ps.type = dz::FrameType::Req;
            ps.req_id = dzf.id;
            ps.assertion = dzf.assertion;
            ps.channel = dzf.channel;
            ps.deadline_ms = dzf.deadline_ms;
            ps.next_seq = 1;
            ps.buf = std::move(*raw);
            total_bytes_ += ps.buf.size();
            pending_[dzf.stream_id] = std::move(ps);
            return std::nullopt;
        }
        case dz::FrameType::Res: {
            if (pending_.count(dzf.stream_id)) return fail();
            auto raw = decode_b64(dzf.payload_b64);
            if (!raw) return fail();
            const std::string rid = dzf.id.empty() ? streams.find_req_id(dzf.stream_id).value_or("") : dzf.id;
            if (!rid.empty() && dzf.stream_id != 0) streams.bind(rid, dzf.stream_id);
            if (dzf.eof) {
                streams.erase_req(rid);
                return finish_res(rid, *raw, protocol_error);
            }
            if (pending_.size() >= kMaxTrackedStreams || total_bytes_ + raw->size() > kMaxReassembledBytes)
                return fail();
            PendingStream ps;
            ps.type = dz::FrameType::Res;
            ps.req_id = rid;
            ps.next_seq = 1;
            ps.buf = std::move(*raw);
            total_bytes_ += ps.buf.size();
            pending_[dzf.stream_id] = std::move(ps);
            return std::nullopt;
        }
        case dz::FrameType::Chunk: {
            auto it = pending_.find(dzf.stream_id);
            if (it == pending_.end()) return fail();
            if (dzf.seq != it->second.next_seq) {
                drop_stream(dzf.stream_id);
                return fail();
            }
            auto raw = decode_b64(dzf.payload_b64);
            if (!raw || total_bytes_ + raw->size() > kMaxReassembledBytes ||
                it->second.buf.size() + raw->size() > kMaxReassembledBytes) {
                drop_stream(dzf.stream_id);
                return fail();
            }
            it->second.buf.append(*raw);
            total_bytes_ += raw->size();
            it->second.next_seq++;
            if (!dzf.eof) return std::nullopt;
            PendingStream done = std::move(it->second);
            if (total_bytes_ >= done.buf.size()) total_bytes_ -= done.buf.size();
            else total_bytes_ = 0;
            pending_.erase(it);
            if (done.type == dz::FrameType::Req)
                return finish_req(done.req_id, done.assertion, done.deadline_ms, done.buf, protocol_error);
            streams.erase_req(done.req_id);
            return finish_res(done.req_id, done.buf, protocol_error);
        }
        case dz::FrameType::Cancel: {
            out.t = proto::TCancel;
            out.id = dzf.id.empty() ? streams.find_req_id(dzf.stream_id).value_or("") : dzf.id;
            drop_stream(dzf.stream_id);
            drop_shots_for(out.id);
            return out;
        }
        case dz::FrameType::CancelAck: {
            out.t = kTypeCancelAck;
            out.id = dzf.id.empty() ? streams.find_req_id(dzf.stream_id).value_or("") : dzf.id;
            out.kind = dzf.cancel_state;
            drop_stream(dzf.stream_id);
            drop_shots_for(out.id);
            streams.erase_stream(dzf.stream_id);
            if (!out.id.empty()) streams.erase_req(out.id);
            return out;
        }
        case dz::FrameType::Event: {
            auto raw = decode_b64(dzf.payload_b64);
            if (!raw) return fail();
            if (dzf.event_kind == "ffy_shot") {
                // Stream each <= kMaxRawSliceBytes slice straight through as a proto::TShot so
                // Trail::Receiver::on() never sees a single frame larger than proto::kShotChunkBytes.
                const std::string rid = dzf.id.empty() ? streams.find_req_id(dzf.stream_id).value_or("") : dzf.id;
                const std::string skey = rid + "\n" + dzf.reason;
                auto it = shot_state_.find(skey);
                if (it == shot_state_.end()) {
                    if (shot_state_.size() >= kMaxTrackedStreams) return fail();
                    if (raw->empty() || raw->size() > kMaxRawSliceBytes || raw->size() > proto::kShotMaxBytes)
                        return fail();
                    out.t = proto::TShot;
                    out.id = rid;
                    out.kind = dzf.reason;
                    out.seq = 0;
                    out.last = dzf.eof;
                    out.data = dzf.payload_b64;
                    if (!dzf.eof) shot_state_[skey] = PendingShot{1, raw->size()};
                    return out;
                }
                if (raw->empty() || raw->size() > kMaxRawSliceBytes ||
                    it->second.total_bytes + raw->size() > proto::kShotMaxBytes) {
                    shot_state_.erase(it);
                    return fail();
                }
                out.t = proto::TShot;
                out.id = rid;
                out.kind = dzf.reason;
                out.seq = static_cast<int>(it->second.next_seq++);
                out.last = dzf.eof;
                out.data = dzf.payload_b64;
                it->second.total_bytes += raw->size();
                if (dzf.eof) shot_state_.erase(it);
                return out;
            }
            auto body = parse_json_obj(*raw);
            if (!body) return fail();
            if (dzf.event_kind == "ffy_trail") {
                out.t = proto::TTrail;
                if (body->contains("trail")) out.trail = (*body)["trail"];
                if (body->contains("trail_sig") && (*body)["trail_sig"].is_string())
                    out.trail_sig = (*body)["trail_sig"].get<std::string>();
                return out;
            }
            if (dzf.event_kind == "ffy_policy") {
                out.t = proto::TPolicy;
                if (body->contains("policy")) out.policy = (*body)["policy"];
                if (body->contains("policy_sig") && (*body)["policy_sig"].is_string())
                    out.policy_sig = (*body)["policy_sig"].get<std::string>();
                return out;
            }
            if (dzf.event_kind == "ffy_step") {
                out.t = proto::TStep;
                out.id = dzf.id.empty() ? streams.find_req_id(dzf.stream_id).value_or("") : dzf.id;
                if (body->contains("step")) out.step = (*body)["step"];
                return out;
            }
            out.t = proto::TEvt;
            out.id = dzf.id.empty() ? streams.find_req_id(dzf.stream_id).value_or("") : dzf.id;
            out.kind = dzf.event_kind;
            if (body->contains("approval") && (*body)["approval"].is_string())
                out.approval = (*body)["approval"].get<std::string>();
            return out;
        }
        case dz::FrameType::Ping:
            out.t = proto::TPing;
            return out;
        case dz::FrameType::Pong:
            out.t = proto::TPong;
            return out;
        case dz::FrameType::Goaway:
            out.t = proto::TGoaway;
            out.kind = dzf.reason;
            out.retry_after_ms = dzf.retry_after_ms;
            return out;
        default:
            return fail();
    }
}

std::optional<proto::Frame> decode_wire(const std::string& raw_wire,
                                        StreamIdMap& streams,
                                        Reassembler& reasm,
                                        bool* protocol_error) {
    if (protocol_error) *protocol_error = false;
    try {
        auto dzf = dz::FrameCodec::decode(raw_wire);
        if (!dzf) {
            if (protocol_error) *protocol_error = true;
            return std::nullopt;
        }
        return reasm.ingest(*dzf, streams, protocol_error);
    } catch (const std::exception&) {
        if (protocol_error) *protocol_error = true;
        return std::nullopt;
    }
}

std::vector<std::string> encode_wire(const proto::Frame& f, StreamIdMap& streams) {
    std::vector<std::string> out;
    auto frames = to_datazoo_frames(f, streams);
    out.reserve(frames.size());
    for (const auto& df : frames) out.push_back(dz::FrameCodec::encode(df));
    return out;
}

}  // namespace ffy::dz_wire
