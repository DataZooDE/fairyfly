#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace datazoo::link::core {

inline constexpr std::string_view kProtoVersion = "datazoo-link/1";
inline constexpr std::string_view kSubprotocol = "datazoo-link.v1";
inline constexpr size_t kMaxFrameRawBytes = 256u << 10;            // 256 KiB payload per chunk
inline constexpr size_t kDefaultInitialWindowBytes = 512u << 10;   // 512 KiB per stream credit
inline constexpr size_t kDefaultMaxWindowBytes = 16u << 20;        // 16 MiB hard window cap
inline constexpr size_t kDefaultMaxOobQueueSize = 1024;            // Bounded OOB control queue
inline constexpr size_t kDefaultMaxDataQueueSize = 256;            // Bounded data queue
inline constexpr size_t kMaxStreamTrackerEntries = 4096;           // Bounded active stream tracker
inline constexpr size_t kMaxRequestTotalBytes = 4u << 20;          // 4 MiB request cap
inline constexpr size_t kMaxResponseTotalBytes = 64u << 20;        // 64 MiB streamed response cap

enum class FrameType {
    Hello,
    Challenge,
    Proof,
    Ready,
    Catalog,
    Req,
    Chunk,
    Window,
    Event,
    Res,
    Cancel,
    CancelAck,
    Approval,
    TrustUpdate,
    Ping,
    Pong,
    Goaway
};

std::string_view frame_type_to_string(FrameType type) noexcept;
std::optional<FrameType> frame_type_from_string(std::string_view name) noexcept;
bool is_control_frame(FrameType type) noexcept;
bool is_out_of_band_priority(FrameType type) noexcept;

struct Frame {
    FrameType type = FrameType::Ping;
    uint64_t stream_id = 0;     // 0 = link control; odd = GW-opened; even = OP-opened
    uint32_t seq = 0;           // Per-stream strictly monotonic sequence number
    bool eof = false;
    uint32_t credit_bytes = 0;  // Window / Req initial_window

    // Control & handshake fields
    std::string id;
    std::string proto;
    std::string outpost_id;
    std::string tenant_id;
    std::string outpost_version;
    std::string link_session_id;
    std::string gw_version;
    std::string shard_id;
    uint32_t min_gw_proto = 0;
    int64_t max_conn_s = 0;
    int64_t heartbeat_s = 0;
    int64_t reconnect_before_s = 0;
    uint64_t enrollment_gen = 0;
    uint64_t bundle_version = 0;
    std::string nonce_c;
    std::string nonce_g;
    std::string sig;
    std::string reason;
    std::string token;       // datazoo-link-approval+jwt
    std::string bundle_jwt;  // datazoo-link-trust+jwt
    std::vector<std::string> caps;
    int64_t deadline_ms = 0;
    int64_t retry_after_ms = 0;
    int64_t ts_ms = 0;

    // Stream request/response fields
    std::string channel;  // "mcp" | "quack"
    std::string method;
    std::string path;
    std::map<std::string, std::string> headers;
    int http_status = 0;
    std::string assertion;     // datazoo-link+jwt
    std::string payload_b64;   // Chunk / inline body (decoded <= kMaxFrameRawBytes)
    std::string event_kind;    // "sse" | "progress" | "task_state"
    std::string cancel_state;  // "cancelled" | "in_flight_rfc" | "already_done"
    std::string catalog_hash;
    std::string policy_fp;
    std::string sap_sid;
    std::string sap_client;
    nlohmann::json catalog;    // Per-outpost versioned catalog
    nlohmann::json meta;       // Allowlist metadata ONLY: {gw_code, error_code, row_count, duration_ms}
};

class FrameCodec {
public:
    // Encodes a Frame to wire JSON text. Throws Error on invariant violation / oversized payload.
    static std::string encode(const Frame& f);
    // Strict parser: rejects unknown types, oversized payloads (>256 KiB raw), invalid base64,
    // and invalid stream_id / seq / credit invariants.
    static std::optional<Frame> decode(std::string_view wire_text);
};

// Tracks per-stream strictly monotonic sequence numbers (first seq must be 0, then +1),
// bounded by max_entries to prevent unbounded memory growth under stream-ID floods.
class StreamSequenceTracker {
public:
    explicit StreamSequenceTracker(size_t max_entries = kMaxStreamTrackerEntries) noexcept
        : max_entries_(max_entries) {}

    bool accept(uint64_t stream_id, uint32_t seq);
    void erase(uint64_t stream_id);
    void clear() noexcept { next_seq_.clear(); }
    size_t size() const noexcept { return next_seq_.size(); }
    std::optional<uint32_t> expected_next(uint64_t stream_id) const;

private:
    size_t max_entries_;
    std::map<uint64_t, uint32_t> next_seq_;
};

// Credit-based flow-control window for one stream direction, capped at max_window_bytes.
class StreamFlowWindow {
public:
    explicit StreamFlowWindow(size_t initial_bytes = kDefaultInitialWindowBytes,
                              size_t max_window_bytes = kDefaultMaxWindowBytes) noexcept
        : max_window_(max_window_bytes > 0 ? max_window_bytes : kDefaultMaxWindowBytes),
          remaining_(initial_bytes <= max_window_ ? initial_bytes : max_window_) {}

    bool can_send(size_t payload_bytes) const noexcept { return payload_bytes <= remaining_; }
    bool consume(size_t payload_bytes) noexcept;
    void grant(size_t credit_bytes) noexcept;
    size_t remaining() const noexcept { return remaining_; }
    size_t max_window() const noexcept { return max_window_; }

private:
    size_t max_window_;
    size_t remaining_;
};

// Bounded dual-lane frame queue guaranteeing out-of-band control frames (cancel, cancel_ack,
// ping, pong, goaway) ALWAYS overtake queued data/chunk frames without unbounded growth.
class OutOfBandFrameQueue {
public:
    explicit OutOfBandFrameQueue(size_t max_oob = kDefaultMaxOobQueueSize,
                                 size_t max_data = kDefaultMaxDataQueueSize) noexcept
        : max_oob_(max_oob), max_data_(max_data) {}

    // Returns false (dropping frame) if the target lane is at capacity.
    bool push(Frame f);
    std::optional<Frame> pop();
    void clear() noexcept {
        oob_.clear();
        data_.clear();
    }
    bool empty() const noexcept { return oob_.empty() && data_.empty(); }
    size_t size() const noexcept { return oob_.size() + data_.size(); }
    size_t oob_size() const noexcept { return oob_.size(); }
    size_t data_size() const noexcept { return data_.size(); }

private:
    size_t max_oob_;
    size_t max_data_;
    std::deque<Frame> oob_;
    std::deque<Frame> data_;
};

}  // namespace datazoo::link::core
