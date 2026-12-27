// Shared datazoo-link/1 wire translation for Fairyfly (desktop libffl + fairyfly-gateway).
// Depends ONLY on datazoo::link_core so it vendors cleanly into fairyfly/third_party/libffl.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "datazoo/link/core/frame_codec.hpp"
#include "datazoo/link/core/tool_grammar.hpp"
#include "proto.hpp"

namespace ffy::dz_wire {

// Conservative raw slice cap well below datazoo::link::core::kMaxFrameRawBytes (256 KiB)
// so base64 JSON envelopes always fit comfortably inside FrameCodec limits.
inline constexpr size_t kMaxRawSliceBytes = 160u << 10;
inline constexpr size_t kMaxReassembledBytes = 8u << 20;
inline constexpr size_t kMaxCatalogBytes = 512u << 10;
inline constexpr size_t kMaxTrackedStreams = 1024;
inline constexpr size_t kMaxIdBytes = 128;
inline constexpr size_t kMaxReasonBytes = 128;
inline constexpr uint64_t kControlEventStreamId = 2;
inline constexpr const char* kTypeCancelAck = "cancel_ack";

enum class Role { Any, Gateway, Desktop };

// Fairyfly tools are simple identifiers (e.g. "gui_screen_read", "gui_element_fill", "gui_batch").
datazoo::link::core::ToolGrammar tool_grammar() noexcept;

// Capabilities advertised by Fairyfly over datazoo-link/1.
std::vector<std::string> default_caps();

// Bidirectional map between string request IDs ("inst.<hex>") and odd datazoo-link/1 stream IDs.
class StreamIdMap {
public:
    uint64_t get_or_assign_odd(const std::string& req_id);
    // Explicitly binds an inbound (req_id, stream_id) pair so replies always echo the exact stream_id.
    // Returns false if req_id exceeds kMaxIdBytes or map is full (kMaxTrackedStreams).
    bool bind(const std::string& req_id, uint64_t stream_id);
    std::optional<uint64_t> find_stream(const std::string& req_id) const;
    std::optional<std::string> find_req_id(uint64_t stream_id) const;
    void erase_req(const std::string& req_id);
    void erase_stream(uint64_t stream_id);
    // Strictly monotonic wire sequence numbers for multi-slice ffy_shot uploads per (req_id, kind).
    uint32_t next_shot_seq(const std::string& req_id, const std::string& kind);
    void clear_shot_seq(const std::string& req_id, const std::string& kind);
    size_t size() const;

private:
    mutable std::mutex mu_;
    uint64_t next_odd_ = 1;
    std::map<std::string, uint64_t> id_to_stream_;
    std::map<uint64_t, std::string> stream_to_id_;
    std::map<std::string, uint32_t> shot_seqs_;
};

// Encodes an ffy::proto::Frame into one or more datazoo-link/1 frames (chunking large Req/Res/TShot/
// TCatalog payloads into <= 160 KiB raw slices without double-base64-encoding screenshots).
std::vector<datazoo::link::core::Frame> to_datazoo_frames(
    const proto::Frame& f, StreamIdMap& streams);

// Reassembles decoded datazoo-link/1 frames (chunked Req/Res/TCatalog) and streams ffy_shot slices
// directly back into ffy::proto::Frames with role enforcement, strict JSON validation, ToolGrammar
// enforcement, bounded memory (<= 8 MiB including metadata/keys), and strict wire seq validation.
class Reassembler {
public:
    explicit Reassembler(Role role = Role::Any) : role_(role) {}

    // Returns std::nullopt when waiting for more chunks OR on invalid/rejected frame.
    // Sets *protocol_error = true when the frame was malformed/disallowed (caller should fail closed).
    std::optional<proto::Frame> ingest(const datazoo::link::core::Frame& dzf,
                                       StreamIdMap& streams,
                                       bool* protocol_error = nullptr);

private:
    struct PendingStream {
        datazoo::link::core::FrameType type = datazoo::link::core::FrameType::Req;
        std::string req_id;
        std::string assertion;
        std::string channel;
        int64_t deadline_ms = 0;
        uint32_t next_seq = 0;
        std::string buf;

        size_t accounted() const noexcept {
            return req_id.size() + assertion.size() + channel.size() + buf.size();
        }
    };

    struct PendingShot {
        uint32_t next_seq = 0;
        size_t total_bytes = 0;
        size_t key_bytes = 0;
    };

    struct PendingCatalog {
        uint32_t next_seq = 0;
        std::string buf;
    };

    void release_bytes(size_t n) noexcept;
    void drop_stream(uint64_t key);
    void drop_catalog(const std::string& key);
    bool has_active_shots(const std::string& req_id) const;

    Role role_ = Role::Any;
    size_t total_bytes_ = 0;
    std::map<uint64_t, PendingStream> pending_;
    std::map<std::string, PendingShot> shot_state_;
    std::map<std::string, PendingCatalog> pending_catalogs_;
};

// Convenience: decodes a raw wire JSON text with FrameCodec::decode and runs Reassembler::ingest.
// Never throws on malformed/oversized input.
std::optional<proto::Frame> decode_wire(const std::string& raw_wire,
                                        StreamIdMap& streams,
                                        Reassembler& reasm,
                                        bool* protocol_error = nullptr);

// Convenience: encodes an ffy::proto::Frame into serialized datazoo-link/1 JSON wire texts.
std::vector<std::string> encode_wire(const proto::Frame& f, StreamIdMap& streams);

}  // namespace ffy::dz_wire
