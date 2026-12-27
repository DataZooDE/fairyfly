#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "datazoo/link/core/approval_v2.hpp"
#include "datazoo/link/core/assertion.hpp"
#include "datazoo/link/core/frame_codec.hpp"
#include "datazoo/link/node/enrollment_store.hpp"
#include "datazoo/link/node/replay_ledger.hpp"

namespace datazoo::link::node {
namespace core = ::datazoo::link::core;

struct TrustDecision {
    bool allowed = false;
    std::string error_code;            // Closed product/protocol error code (e.g. GW-A005, GW-W001)
    std::string error_message;         // Safe redacted user guidance (e.g. NTP clock-skew hint)
    std::string paired_subject;        // Collision-free local loopback subject
    std::string effective_issuer;      // Mapped issuer (act_iss) or paired gateway issuer
    std::string effective_subject;     // Mapped subject (act_sub) or paired subject
    std::vector<std::string> roles;    // Never includes any admin role!
    bool is_admin = false;             // INVARIANT: ALWAYS false for relayed calls!
};

struct VerifiedTrustResult {
    TrustDecision decision;
    std::optional<core::AssertionClaims> claims;
    std::string canonical_body;        // Optional canonicalized request body to forward
    int http_status_on_error = 403;    // HTTP status to report when decision.allowed == false
};

struct ApprovalConsumeResult {
    bool allowed = false;
    std::string error_code;
    std::optional<core::ApprovalV2Claims> claims;
};

struct McpCallMeta {
    std::string method;
    std::string tool_name;
    std::optional<std::string> resource_uri;
    std::optional<std::string> sap_table_arg;
    bool is_write_tool = false;
    std::string args_sha256;     // Optional override; computed via JCS full params when empty
    std::string canonical_body;  // Re-serialized canonical JSON body to forward
};

// Context propagated from verified assertion into local dispatch.
struct DispatchContext {
    int64_t cloud_exp_s = 0;                   // Clamps loopback token exp <= cloud_exp_s when > 0
    int64_t deadline_ms = 0;                   // Derives loopback HTTP timeout when > 0
    std::atomic<bool>* cancelled = nullptr;    // Optional cooperative cancel flag
    std::string verified_res;                  // Verified workspace/resource claim (when present)
};

// Product-agnostic local trust & channel policy hook implemented by Layer 3 adapters
// (e.g., erpl-link-adapter, escurel-link-adapter, fairyfly-link-adapter).
// NOTE: Layer 2 (RelayLinkClient) ALWAYS executes cryptographic signature verification
// (AssertionVerifier / ApprovalV2Verifier) and atomic replay reservation (IReplayLedger)
// BEFORE calling these authorization hooks!
class INodeTrustPolicy {
public:
    virtual ~INodeTrustPolicy() = default;

    // Optional channel-specific args_sha256 extractor for non-MCP channels (e.g., "quack").
    // Returns false and populates error_code/http_status if channel is unsupported or malformed.
    virtual bool compute_channel_args_sha256(std::string_view /*channel*/,
                                             std::string_view /*finalized_body*/,
                                             std::string& /*out_args_sha256*/,
                                             std::string& out_error_code,
                                             int& out_http_status) const {
        out_error_code = "EPL-AUTH-CHANNEL-MISMATCH";
        out_http_status = 400;
        return false;
    }

    // Authorizes an already-verified & replay-reserved MCP request.
    virtual TrustDecision authorize_mcp(const CloudEnrollment& enrollment,
                                        const core::AssertionClaims& verified_claims,
                                        const McpCallMeta& meta) const = 0;

    // Authorizes an already-verified & replay-reserved non-MCP channel request.
    virtual TrustDecision authorize_channel(std::string_view /*channel*/,
                                            const CloudEnrollment& /*enrollment*/,
                                            const core::AssertionClaims& /*verified_claims*/,
                                            std::string_view /*finalized_body*/) const {
        TrustDecision d;
        d.allowed = false;
        d.error_code = "EPL-AUTH-CHANNEL-MISMATCH";
        return d;
    }

    // Optional product-specific extra policy check on an already-verified & replay-consumed
    // four-eyes approval. Returning a non-empty error code denies execution.
    virtual std::optional<std::string> authorize_approval(
        const CloudEnrollment& /*enrollment*/,
        const core::ApprovalV2Claims& /*verified_claims*/) const {
        return std::nullopt;
    }
};

// Implemented by node host / Layer 3 adapter to dispatch verified calls locally.
class ILoopbackDispatcher {
public:
    virtual ~ILoopbackDispatcher() = default;
    virtual void dispatch_mcp(uint64_t stream_id,
                              const TrustDecision& authz,
                              const core::Frame& req_frame,
                              std::function<void(core::Frame)> send_frame,
                              const DispatchContext& ctx = {}) = 0;
    // Generic non-MCP channel dispatch (e.g., "quack", product-specific streams).
    // Default implementation denies unsupported channels cleanly so non-Quack hosts
    // never need to stub Quack methods.
    virtual void dispatch_channel(std::string_view channel,
                                  uint64_t stream_id,
                                  const TrustDecision& authz,
                                  const core::Frame& req_frame,
                                  std::function<void(core::Frame)> send_frame,
                                  const DispatchContext& ctx = {}) {
        if (channel == "quack") {
            dispatch_quack(stream_id, authz, req_frame, std::move(send_frame), ctx);
            return;
        }
        core::Frame res;
        res.type = core::FrameType::Res;
        res.stream_id = stream_id;
        res.http_status = 400;
        res.eof = true;
        res.meta = {{"error_code", "EPL-AUTH-CHANNEL-MISMATCH"}};
        send_frame(std::move(res));
    }
    virtual void dispatch_quack(uint64_t stream_id,
                                const TrustDecision&,
                                const core::Frame&,
                                std::function<void(core::Frame)> send_frame,
                                const DispatchContext& = {}) {
        core::Frame res;
        res.type = core::FrameType::Res;
        res.stream_id = stream_id;
        res.http_status = 400;
        res.eof = true;
        res.meta = {{"error_code", "EPL-AUTH-CHANNEL-MISMATCH"}};
        send_frame(std::move(res));
    }
    virtual void prepare_stream(uint64_t, bool /*is_quack*/) {}
    virtual void release_stream(uint64_t) {}
    virtual void prepare_stream_gen(uint64_t stream_id, bool is_quack, uint64_t /*stream_gen*/) {
        prepare_stream(stream_id, is_quack);
    }
    virtual void release_stream_gen(uint64_t stream_id, uint64_t /*stream_gen*/) {
        release_stream(stream_id);
    }
    virtual core::Frame cancel_stream_gen(uint64_t stream_id,
                                          std::string_view reason,
                                          uint64_t /*stream_gen*/) {
        return cancel_stream(stream_id, reason);
    }
    virtual void abort_stream_gen(uint64_t /*stream_id*/, uint64_t /*stream_gen*/) {}
    virtual core::Frame cancel_stream_gen_with_deadline(uint64_t stream_id,
                                                        std::string_view reason,
                                                        uint64_t stream_gen,
                                                        int64_t /*abs_steady_deadline_ms*/) {
        return cancel_stream_gen(stream_id, reason, stream_gen);
    }
    virtual void abort_pending_cancels() {}
    virtual std::function<void(int64_t abs_steady_deadline_ms)> detach_stream_gen(
        uint64_t stream_id,
        uint64_t stream_gen) {
        abort_stream_gen(stream_id, stream_gen);
        return [this, stream_id, stream_gen](int64_t abs_dl) {
            (void)cancel_stream_gen_with_deadline(stream_id, "teardown", stream_gen, abs_dl);
        };
    }
    virtual core::Frame cancel_stream(uint64_t stream_id, std::string_view reason) = 0;
    virtual core::Frame apply_approval_v2(const core::ApprovalV2Claims& approval) = 0;
    virtual nlohmann::json build_catalog_snapshot() = 0;
};

}  // namespace datazoo::link::node
