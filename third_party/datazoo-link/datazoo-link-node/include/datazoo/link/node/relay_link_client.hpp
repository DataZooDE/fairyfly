#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "datazoo/link/core/approval_v2.hpp"
#include "datazoo/link/core/assertion.hpp"
#include "datazoo/link/core/clock.hpp"
#include "datazoo/link/core/frame_codec.hpp"
#include "datazoo/link/node/proxy.hpp"
#include "datazoo/link/core/trust_bundle.hpp"
#include "datazoo/link/node/ws_transport.hpp"
#include "datazoo/link/node/enrollment_store.hpp"
#include "datazoo/link/node/trust_policy.hpp"
#include "datazoo/link/node/replay_ledger.hpp"

namespace datazoo::link::node {
namespace core = ::datazoo::link::core;

inline constexpr int64_t kMaxHeartbeatLeaseMs = 30000;      // Hard fail-closed <= 30s lease
inline constexpr int64_t kMaxPlannedReconnectSec = 3299;    // Strictly < 55m (3300s)
inline constexpr size_t kDefaultMaxActiveStreams = 64;
inline constexpr size_t kDefaultMaxConcurrentQuack = 8;
inline constexpr size_t kDefaultMaxTotalBufferedBytes = 16u << 20;
inline constexpr size_t kDefaultMaxWorkerThreads = 8;
inline constexpr size_t kDefaultMaxControlThreads = 2;
inline constexpr size_t kDefaultMaxQueuedTasks = 64;
inline constexpr size_t kDefaultMaxWriteQueueDataFrames = 256;
inline constexpr size_t kMaxWriteQueueOobFrames = 1024;
inline constexpr size_t kReservedControlDataSlots = 64;

enum class RelayLinkState {
    Disconnected,
    Connecting,
    Handshaking,
    Ready,
    Draining,
    Stopped,
};

struct RelayLinkConfig {
    std::string link_url;  // Defaults to enrollment.link_url when empty (must be wss:// by default)
    bool allow_insecure_transport = false;  // When true, permits ws:// ONLY on loopback hosts
    std::string outpost_version = "0.1.0";
    uint32_t min_gw_proto = 1;
    std::vector<std::string> caps = {
        "mcp/1", "cancel/1", "chunks/1", "approval/2", "trust-bundle/1"};

    int64_t heartbeat_interval_ms = 10000;
    int64_t heartbeat_lease_ms = kMaxHeartbeatLeaseMs;  // Clamped to <= 30000 ms

    int64_t reconnect_base_ms = 200;
    int64_t reconnect_max_ms = 30000;
    int64_t drain_grace_ms = 250;  // Bounded grace wait on goaway before abort
    int64_t receiving_timeout_ms = 30000;  // Expiration cap for stalled non-EOF uploads

    // Planned proactive reconnect strictly < 55m (default jittered 50m..54m)
    int64_t planned_reconnect_min_s = 3000;
    int64_t planned_reconnect_max_s = 3240;

    int connect_timeout_ms = 15000;
    int64_t handshake_timeout_ms = 15000;
    std::string ca_bundle_path;
    size_t initial_window_bytes = core::kDefaultInitialWindowBytes;

    // Resource & DoS limits
    size_t max_active_streams = kDefaultMaxActiveStreams;
    size_t max_concurrent_quack = kDefaultMaxConcurrentQuack;
    size_t max_total_buffered_bytes = kDefaultMaxTotalBufferedBytes;
    size_t max_worker_threads = kDefaultMaxWorkerThreads;
    size_t max_control_threads = kDefaultMaxControlThreads;
    size_t max_queued_tasks = kDefaultMaxQueuedTasks;
    size_t max_write_queue_data_frames = kDefaultMaxWriteQueueDataFrames;

    // Optional deterministic jitter selector in [0, span] for tests.
    std::function<int64_t(int64_t span_s)> planned_jitter_s;

    // Optional callback supplying expected ApprovalV2VerifyContext for an incoming approval req_id.
    // Returning nullopt fails closed!
    std::function<std::optional<core::ApprovalV2VerifyContext>(const core::Frame& approval_frame)>
        approval_context_provider;

    // Optional callback extracting MCP request metadata.
    using McpCallMeta = ::datazoo::link::node::McpCallMeta;
    std::function<McpCallMeta(const core::Frame& req_frame, std::string_view full_body)>
        mcp_meta_extractor;
    std::string expected_res;  // Optional: when set, assertions MUST carry matching signed `res`
};

// Outbound WSS datazoo-link/1 state machine running inside erpl-outpost.
// Note on proxy_resolver_: make_httplib_ws_transport() receives the same IProxyResolver
// for actual TCP/CONNECT dialing; RelayLinkClient also records resolved routes for diagnostics.
class RelayLinkClient {
public:
    RelayLinkClient(std::shared_ptr<IWsTransport> ws_transport,
                    std::shared_ptr<IProxyResolver> proxy_resolver,
                    std::shared_ptr<IEnrollmentStore> enrollment_store,
                    std::shared_ptr<IReplayLedger> replay_ledger,
                    std::shared_ptr<ILoopbackDispatcher> dispatcher,
                    std::shared_ptr<INodeTrustPolicy> trust_policy,
                    RelayLinkConfig link_cfg = {},
                    std::shared_ptr<core::ITrustBundleVerifier> bundle_verifier = nullptr,
                    std::shared_ptr<core::IClock> clock = nullptr);

    // Must be destroyed externally (never from an owned callback/worker thread).
    ~RelayLinkClient();

    // Thread-safe lifecycle; request_stop() is non-blocking (safe from callbacks/unpair).
    void start();
    void request_stop();
    void stop();

    bool push_catalog();
    bool send_ping();
    bool check_heartbeat_lease();
    bool check_planned_reconnect();
    void request_drain(std::string_view reason = "drain");

    RelayLinkState state() const noexcept { return state_.load(); }
    std::string link_session_id() const;
    uint64_t reconnect_count() const noexcept { return reconnect_count_.load(); }
    uint64_t current_bundle_version() const;
    int64_t planned_reconnect_at_ms() const noexcept { return planned_reconnect_at_ms_.load(); }
    int64_t effective_heartbeat_lease_ms() const noexcept { return effective_lease_ms_; }
    std::vector<ProxyRoute> last_resolved_routes() const;

private:
    enum class StreamPhase { Receiving, Dispatched, Closed };

    struct StreamState {
        uint64_t stream_id = 0;
        uint64_t stream_gen = 0;
        int64_t upload_started_ms = 0;
        core::Frame req_frame;
        StreamPhase phase = StreamPhase::Receiving;
        std::string body_accum;
        size_t buffered_bytes = 0;
        std::shared_ptr<core::StreamFlowWindow> send_window;
        std::shared_ptr<core::StreamFlowWindow> recv_window;
        std::mutex cv_mu;
        std::condition_variable cv;
        std::atomic<bool> cancelled{false};
        std::atomic<bool> closed{false};
        std::atomic<bool> headers_sent{false};
        std::atomic<bool> terminal_sent{false};
        std::atomic<uint32_t> next_out_seq{0};
    };

    void run_loop();
    void run_one_session(const CloudEnrollment& enrollment, bool& out_reached_ready);
    bool perform_handshake(IWsSession& session,
                           const CloudEnrollment& enrollment,
                           std::string& out_session_id,
                           int64_t& out_reconnect_before_s);

    void handle_frame(const CloudEnrollment& enrollment, const core::Frame& f);
    void handle_req(const CloudEnrollment& enrollment, const core::Frame& f);
    void handle_chunk(const CloudEnrollment& enrollment, const core::Frame& f);
    void handle_window(const core::Frame& f);
    void handle_cancel(const core::Frame& f);
    void handle_approval(const CloudEnrollment& enrollment, const core::Frame& f);
    void handle_trust_update(const CloudEnrollment& enrollment, const core::Frame& f);
    void handle_goaway(const core::Frame& f);

    void verify_and_dispatch(const CloudEnrollment& enrollment,
                             std::shared_ptr<StreamState> st,
                             std::string finalized_body);
    bool enqueue_frame(core::Frame f,
                       bool reserve_control_slot = false,
                       bool allow_during_stop = false);
    bool send_with_flow_control(std::shared_ptr<StreamState> st, core::Frame f);
    void send_error_res(uint64_t stream_id,
                        int http_status,
                        std::string_view code,
                        std::string_view message = {},
                        std::shared_ptr<StreamState> existing = nullptr,
                        bool lookup_existing = true);
    void send_required_control(core::Frame f);
    void writer_loop(IWsSession* session);
    void heartbeat_loop(IWsSession* session);
    void abort_active_session();
    void clear_streams();
    void cleanup_stream(uint64_t stream_id, const StreamState* expected = nullptr);
    void sweep_expired_receiving();
    bool try_seal_drain(bool force_expired);
    void register_owned_thread(std::thread::id id);
    void unregister_owned_thread(std::thread::id id);
    bool is_owned_thread(std::thread::id id) const;
    bool submit_task(std::function<void()> fn);
    bool submit_control_task(std::function<void()> fn);
    core::OutOfBandFrameQueue make_write_queue() const noexcept;
    void start_workers();
    void stop_workers();
    void start_control_workers();
    void stop_control_workers();
    void begin_drain(std::string_view reason, bool send_goaway_frame);

    std::shared_ptr<IWsTransport> ws_transport_;
    std::shared_ptr<IProxyResolver> proxy_resolver_;
    std::shared_ptr<IEnrollmentStore> enrollment_store_;
    std::shared_ptr<IReplayLedger> replay_ledger_;
    std::shared_ptr<ILoopbackDispatcher> dispatcher_;
    std::shared_ptr<INodeTrustPolicy> trust_policy_;
    RelayLinkConfig cfg_;
    std::shared_ptr<core::ITrustBundleVerifier> bundle_verifier_;
    std::shared_ptr<core::IClock> clock_;

    int64_t effective_lease_ms_ = kMaxHeartbeatLeaseMs;

    std::mutex lifecycle_mu_;
    std::condition_variable lifecycle_cv_;
    bool stopping_ = false;
    mutable std::mutex owned_threads_mu_;
    std::set<std::thread::id> owned_thread_ids_;
    std::atomic<bool> stop_requested_{false};
    std::atomic<RelayLinkState> state_{RelayLinkState::Stopped};
    std::atomic<uint64_t> reconnect_count_{0};
    std::atomic<int64_t> last_inbound_ms_{0};
    std::atomic<int64_t> planned_reconnect_at_ms_{0};
    std::atomic<int64_t> drain_deadline_ms_{0};
    std::atomic<int64_t> drain_retry_after_ms_{0};
    std::atomic<bool> session_abort_flag_{false};
    std::atomic<uint64_t> next_op_stream_id_{2};
    std::atomic<uint64_t> next_stream_gen_{1};

    mutable std::mutex state_mu_;
    std::string link_session_id_;
    uint64_t bundle_version_ = 0;
    std::vector<ProxyRoute> last_routes_;
    std::shared_ptr<core::AssertionVerifier> assertion_verifier_;
    std::shared_ptr<core::ApprovalV2Verifier> approval_verifier_;
    core::TrustBundle current_bundle_;

    std::mutex session_mu_;
    std::shared_ptr<IWsSession> active_session_;

    std::mutex write_mu_;
    std::condition_variable write_cv_;
    std::condition_variable write_space_cv_;
    core::OutOfBandFrameQueue write_queue_;
    bool writer_busy_ = false;
    bool writer_stop_ = false;
    bool shutdown_goaway_pending_ = false;

    std::mutex hb_mu_;
    std::condition_variable hb_cv_;
    bool hb_stop_ = false;

    std::mutex stream_mu_;
    core::StreamSequenceTracker inbound_seq_;
    std::map<uint64_t, std::shared_ptr<StreamState>> streams_;
    size_t total_buffered_bytes_ = 0;
    size_t active_quack_count_ = 0;

    std::mutex worker_pool_mu_;
    std::condition_variable worker_pool_cv_;
    std::deque<std::function<void()>> worker_tasks_;
    std::vector<std::thread> worker_threads_;
    bool worker_pool_stop_ = false;

    std::mutex control_pool_mu_;
    std::condition_variable control_pool_cv_;
    std::deque<std::function<void()>> control_tasks_;
    std::vector<std::thread> control_threads_;
    std::atomic<size_t> in_flight_control_tasks_{0};
    bool control_pool_stop_ = false;
    bool session_accepting_work_ = false;

    std::mutex trust_update_mu_;
    std::mutex stop_mu_;
    std::condition_variable stop_cv_;

    std::thread worker_;
};

}  // namespace datazoo::link::node
