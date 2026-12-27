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
inline constexpr size_t kMaxTrackedStreams = 1024;
inline constexpr uint64_t kControlEventStreamId = 2;
inline constexpr const char* kTypeCancelAck = "cancel_ack";

// Fairyfly tools are simple identifiers (e.g. "gui_screen_read", "gui_element_fill", "gui_batch").
datazoo::link::core::ToolGrammar tool_grammar() noexcept;

// Capabilities advertised by Fairyfly over datazoo-link/1.
std::vector<std::string> default_caps();

// Bidirectional map between string request IDs ("inst.<hex>") and odd datazoo-link/1 stream IDs.
class StreamIdMap {
public:
    uint64_t get_or_assign_odd(const std::string& req_id);
    // Explicitly binds an inbound (req_id, stream_id) pair so replies always echo the exact stream_id.
    void bind(const std::string& req_id, uint64_t stream_id);
    std::optional<uint64_t> find_stream(const std::string& req_id) const;
    std::optional<std::string> find_req_id(uint64_t stream_id) const;
    void erase_req(const std::string& req_id);
    void erase_stream(uint64_t stream_id);
    size_t size() const;

private:
    mutable std::mutex mu_;
    uint64_t next_odd_ = 1;
    std::map<std::string, uint64_t> id_to_stream_;
    std::map<uint64_t, std::string> stream_to_id_;
};

// Encodes an ffy::proto::Frame into one or more datazoo-link/1 frames (chunking large Req/Res/TShot
// payloads into <= 160 KiB raw slices without double-base64-encoding screenshots).
std::vector<datazoo::link::core::Frame> to_datazoo_frames(
    const proto::Frame& f, StreamIdMap& streams);

// Reassembles decoded datazoo-link/1 frames (chunked Req/Res) and streams ffy_shot slices directly
// back into ffy::proto::Frames with strict JSON validation, ToolGrammar enforcement, bounded
// memory (<= 8 MiB), and automatic StreamIdMap cleanup on completion/cancel.
class Reassembler {
public:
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
    };

    struct PendingShot {
        uint32_t next_seq = 0;
        size_t total_bytes = 0;
    };

    void drop_stream(uint64_t key);
    void drop_shots_for(const std::string& req_id);

    size_t total_bytes_ = 0;
    std::map<uint64_t, PendingStream> pending_;
    std::map<std::string, PendingShot> shot_state_;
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
