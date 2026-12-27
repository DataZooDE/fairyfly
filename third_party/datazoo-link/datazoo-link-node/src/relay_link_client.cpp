#include "datazoo/link/node/relay_link_client.hpp"

#include <algorithm>
#include <chrono>
#include <random>
#include <set>

#include "datazoo/link/core/canonical_json.hpp"
#include "datazoo/link/core/crypto.hpp"
#include "datazoo/link/core/errors.hpp"
#include "datazoo/link/core/sas.hpp"

namespace datazoo::link::node {
namespace core = ::datazoo::link::core;

namespace {

constexpr size_t kMaxWireReadBytes = core::kMaxFrameRawBytes * 2;

int64_t steady_now_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool is_loopback_host(std::string_view host) noexcept {
    std::string h = core::lower(std::string(host));
    return h == "127.0.0.1" || h == "localhost" || h == "::1" || h == "[::1]";
}

bool is_allowed_ws_url(std::string_view url, bool allow_insecure_transport) {
    try {
        auto u = parse_url(url);
        if (u.scheme == "wss") return true;
        return allow_insecure_transport && u.scheme == "ws" && is_loopback_host(u.host);
    } catch (const core::Error&) {
        return false;
    }
}

int64_t compute_planned_delay_s(const RelayLinkConfig& cfg, int64_t server_reconnect_before_s) {
    int64_t lo = std::max<int64_t>(1, std::min(cfg.planned_reconnect_min_s, kMaxPlannedReconnectSec));
    int64_t hi = std::max<int64_t>(lo, std::min(cfg.planned_reconnect_max_s, kMaxPlannedReconnectSec));
    int64_t span = hi - lo;
    int64_t offset = 0;
    if (span > 0) {
        if (cfg.planned_jitter_s) {
            offset = std::clamp<int64_t>(cfg.planned_jitter_s(span), 0, span);
        } else {
            thread_local std::mt19937_64 rng{std::random_device{}()};
            std::uniform_int_distribution<int64_t> dist(0, span);
            offset = dist(rng);
        }
    }
    int64_t chosen = lo + offset;
    if (server_reconnect_before_s > 0 && server_reconnect_before_s < chosen) {
        chosen = server_reconnect_before_s;
    }
    return std::min<int64_t>(chosen, kMaxPlannedReconnectSec);
}

core::Frame make_catalog_frame(const nlohmann::json& snap) {
    core::Frame f;
    f.type = core::FrameType::Catalog;
    f.stream_id = 0;
    f.catalog = snap;
    if (snap.is_object()) {
        if (auto it = snap.find("catalog_hash"); it != snap.end() && it->is_string()) {
            f.catalog_hash = it->get<std::string>();
        }
        if (auto it = snap.find("policy_fp"); it != snap.end() && it->is_string()) {
            f.policy_fp = it->get<std::string>();
        }
        if (auto it = snap.find("sap_sid"); it != snap.end() && it->is_string()) {
            f.sap_sid = it->get<std::string>();
        }
        if (auto it = snap.find("sap_client"); it != snap.end() && it->is_string()) {
            f.sap_client = it->get<std::string>();
        }
    }
    return f;
}

bool parse_strict_mcp_meta(const core::Frame& req_frame,
                           std::string_view full_body,
                           RelayLinkConfig::McpCallMeta& out) {
    if (full_body.empty()) {
        if (req_frame.method == "GET") {
            out.method = "ping";
            out.args_sha256 =
                core::compute_mcp_args_sha256(req_frame.method, req_frame.path, nlohmann::json::object());
            return true;
        }
        return false;
    }
    auto parsed = core::parse_strict_json(full_body);
    if (!parsed.has_value() || !parsed->is_object()) {
        return false;
    }
    const nlohmann::json& j = *parsed;
    auto meth_it = j.find("method");
    if (meth_it == j.end() || !meth_it->is_string() || meth_it->get_ref<const std::string&>().empty()) {
        return false;
    }
    out.method = meth_it->get<std::string>();

    nlohmann::json params = nlohmann::json::object();
    if (auto pit = j.find("params"); pit != j.end()) {
        if (!pit->is_object()) {
            return false;
        }
        params = *pit;
    }

    std::string name_or_uri;
    if (out.method == "tools/call") {
        auto nit = params.find("name");
        if (nit == params.end() || !nit->is_string() || nit->get_ref<const std::string&>().empty()) {
            return false;
        }
        out.tool_name = nit->get<std::string>();
        name_or_uri = out.tool_name;
        if (auto ait = params.find("arguments"); ait != params.end() && ait->is_object()) {
            if (auto tbl_it = ait->find("table"); tbl_it != ait->end() && tbl_it->is_string()) {
                out.sap_table_arg = tbl_it->get<std::string>();
            }
        }
    } else if (out.method == "resources/read") {
        auto uit = params.find("uri");
        if (uit == params.end() || !uit->is_string() || uit->get_ref<const std::string&>().empty()) {
            return false;
        }
        out.resource_uri = uit->get<std::string>();
        name_or_uri = *out.resource_uri;
    }

    out.args_sha256 = core::compute_mcp_args_sha256(out.method, name_or_uri, params);
    out.canonical_body = core::canonicalize_json(j);
    return true;
}

class AbortWatchdog {
public:
    AbortWatchdog(int64_t timeout_ms, std::function<void()> on_timeout)
        : on_timeout_(std::move(on_timeout)) {
        if (timeout_ms <= 0 || !on_timeout_) return;
        thread_ = std::thread([this, timeout_ms] {
            std::unique_lock<std::mutex> lk(mu_);
            if (!cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                              [&] { return disarmed_; })) {
                try {
                    on_timeout_();
                } catch (...) {
                }
            }
        });
    }

    ~AbortWatchdog() { disarm(); }

    void disarm() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            disarmed_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    std::function<void()> on_timeout_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool disarmed_ = false;
    std::thread thread_;
};

}  // namespace

RelayLinkClient::RelayLinkClient(std::shared_ptr<IWsTransport> ws_transport,
                                 std::shared_ptr<IProxyResolver> proxy_resolver,
                                 std::shared_ptr<IEnrollmentStore> enrollment_store,
                                 std::shared_ptr<IReplayLedger> replay_ledger,
                                 std::shared_ptr<ILoopbackDispatcher> dispatcher,
                                 std::shared_ptr<INodeTrustPolicy> trust_policy,
                                 RelayLinkConfig link_cfg,
                                 std::shared_ptr<core::ITrustBundleVerifier> bundle_verifier,
                                 std::shared_ptr<core::IClock> clock)
    : ws_transport_(std::move(ws_transport)),
      proxy_resolver_(std::move(proxy_resolver)),
      enrollment_store_(std::move(enrollment_store)),
      replay_ledger_(std::move(replay_ledger)),
      dispatcher_(std::move(dispatcher)),
      trust_policy_(std::move(trust_policy)),
      cfg_(std::move(link_cfg)),
      bundle_verifier_(bundle_verifier ? std::move(bundle_verifier)
                                       : std::shared_ptr<core::ITrustBundleVerifier>(
                                             core::make_trust_bundle_verifier())),
      clock_(clock ? std::move(clock) : core::make_system_clock()),
      write_queue_(make_write_queue()) {
    if (!ws_transport_ || !enrollment_store_ || !replay_ledger_ || !dispatcher_ || !trust_policy_) {
        throw core::Error(core::ErrorCode::InvalidArgument,
                          "relay_link: transport, enrollment_store, replay_ledger, dispatcher, trust_policy required");
    }
    effective_lease_ms_ = std::min<int64_t>(
        std::max<int64_t>(1, cfg_.heartbeat_lease_ms), kMaxHeartbeatLeaseMs);
}

RelayLinkClient::~RelayLinkClient() {
    stop();
}

void RelayLinkClient::register_owned_thread(std::thread::id id) {
    std::lock_guard<std::mutex> lk(owned_threads_mu_);
    owned_thread_ids_.insert(id);
}

void RelayLinkClient::unregister_owned_thread(std::thread::id id) {
    std::lock_guard<std::mutex> lk(owned_threads_mu_);
    owned_thread_ids_.erase(id);
}

bool RelayLinkClient::is_owned_thread(std::thread::id id) const {
    std::lock_guard<std::mutex> lk(owned_threads_mu_);
    return owned_thread_ids_.count(id) > 0;
}

void RelayLinkClient::start() {
    if (is_owned_thread(std::this_thread::get_id())) {
        return;  // Avoid deadlock if an owned callback calls start() during external stop().
    }
    std::unique_lock<std::mutex> lck(lifecycle_mu_);
    lifecycle_cv_.wait(lck, [&] { return !stopping_; });
    if (worker_.joinable()) {
        return;
    }
    stop_requested_.store(false);
    state_.store(RelayLinkState::Disconnected);
    worker_ = std::thread([this] {
        register_owned_thread(std::this_thread::get_id());
        try {
            run_loop();
        } catch (...) {
            state_.store(RelayLinkState::Disconnected);
        }
        unregister_owned_thread(std::this_thread::get_id());
    });
}

// Strictly non-blocking: safe from callbacks and PairingClient::unpair() (NOT async-signal-safe).
// Never calls s->send_text() directly (ALL writes go through writer_loop!) and never calls
// slow backend cancel HTTP synchronously on the caller's thread.
void RelayLinkClient::request_stop() {
    const bool was_ready = (state_.load() == RelayLinkState::Ready);
    bool keep_goaway_flush = false;
    {
        // Serialize shutdown Goaway enqueue + flags under write_mu_ BEFORE setting stop_requested_
        // so Goaway cannot be lost on a busy link, heartbeat race, or back-to-back request_stop()/stop()!
        std::lock_guard<std::mutex> wlk(write_mu_);
        if (shutdown_goaway_pending_) {
            keep_goaway_flush = true;
        } else if (was_ready && !writer_stop_ && !session_abort_flag_.load()) {
            core::Frame g;
            g.type = core::FrameType::Goaway;
            g.reason = "shutdown";
            g.retry_after_ms = 0;
            if (write_queue_.push(std::move(g))) {
                shutdown_goaway_pending_ = true;
                keep_goaway_flush = true;
            }
        }
        stop_requested_.store(true);
        writer_stop_ = true;
        if (!keep_goaway_flush) {
            session_abort_flag_.store(true);
        }
        write_cv_.notify_all();
        write_space_cv_.notify_all();
    }
    {
        std::lock_guard<std::mutex> lk(stop_mu_);
        stop_cv_.notify_all();
    }
    {
        std::lock_guard<std::mutex> lk(hb_mu_);
        hb_stop_ = true;
        hb_cv_.notify_all();
    }
    if (!keep_goaway_flush) {
        abort_active_session();
    }
}

void RelayLinkClient::stop() {
    if (is_owned_thread(std::this_thread::get_id())) {
        request_stop();
        return;
    }
    std::thread to_join;
    {
        std::unique_lock<std::mutex> lck(lifecycle_mu_);
        lifecycle_cv_.wait(lck, [&] { return !stopping_; });
        if (!worker_.joinable()) {
            state_.store(RelayLinkState::Stopped);
            return;
        }
        stopping_ = true;
        request_stop();
        to_join = std::move(worker_);
    }
    if (to_join.joinable()) {
        to_join.join();
    }
    {
        std::lock_guard<std::mutex> lck(lifecycle_mu_);
        stopping_ = false;
        state_.store(RelayLinkState::Stopped);
    }
    lifecycle_cv_.notify_all();
}

bool RelayLinkClient::push_catalog() {
    if (state_.load() != RelayLinkState::Ready) return false;
    try {
        core::Frame frame = make_catalog_frame(dispatcher_->build_catalog_snapshot());
        // Pre-encode so oversized/invalid catalogs fail deterministically before enqueue.
        (void)core::FrameCodec::encode(frame);
        return enqueue_frame(std::move(frame), /*reserve_control_slot=*/true);
    } catch (...) {
        return false;
    }
}

bool RelayLinkClient::send_ping() {
    if (state_.load() != RelayLinkState::Ready) return false;
    core::Frame p;
    p.type = core::FrameType::Ping;
    p.ts_ms = clock_->now_ms();
    return enqueue_frame(std::move(p));
}

bool RelayLinkClient::check_heartbeat_lease() {
    if (state_.load() != RelayLinkState::Ready) return false;
    int64_t last = last_inbound_ms_.load();
    int64_t now = clock_->now_ms();
    if (last > 0 && now - last > effective_lease_ms_) {
        session_abort_flag_.store(true);
        state_.store(RelayLinkState::Disconnected);
        abort_active_session();
        return true;
    }
    return false;
}

bool RelayLinkClient::check_planned_reconnect() {
    if (state_.load() != RelayLinkState::Ready) return false;
    int64_t deadline = planned_reconnect_at_ms_.load();
    if (deadline > 0 && clock_->now_ms() >= deadline) {
        begin_drain("ttl_refresh", true);
        return true;
    }
    return false;
}

bool RelayLinkClient::try_seal_drain(bool force_expired) {
    // Strictly acyclic lock order: control_pool_mu_ -> stream_mu_ -> write_mu_
    std::lock_guard<std::mutex> clk(control_pool_mu_);
    std::lock_guard<std::mutex> slk(stream_mu_);
    std::lock_guard<std::mutex> wlk(write_mu_);
    const bool idle = (in_flight_control_tasks_.load() == 0 &&
                       streams_.empty() &&
                       write_queue_.empty() &&
                       !writer_busy_);
    if (!force_expired && !idle) {
        return false;
    }
    session_accepting_work_ = false;
    session_abort_flag_.store(true);
    return true;
}

void RelayLinkClient::begin_drain(std::string_view reason, bool send_goaway_frame) {
    auto expected = RelayLinkState::Ready;
    if (!state_.compare_exchange_strong(expected, RelayLinkState::Draining)) {
        return;
    }
    // Enqueue goaway BEFORE arming drain_deadline_ms_ so drain waits for goaway transmission too!
    if (send_goaway_frame) {
        core::Frame g;
        g.type = core::FrameType::Goaway;
        g.reason = std::string(reason);
        g.retry_after_ms = 0;
        (void)enqueue_frame(std::move(g));
    }
    const int64_t grace = std::max<int64_t>(0, cfg_.drain_grace_ms);
    drain_deadline_ms_.store(steady_now_ms() + grace);
    {
        std::lock_guard<std::mutex> lk(hb_mu_);
        hb_cv_.notify_all();
    }
}

void RelayLinkClient::request_drain(std::string_view reason) {
    begin_drain(reason, true);
}

std::string RelayLinkClient::link_session_id() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return link_session_id_;
}

uint64_t RelayLinkClient::current_bundle_version() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return bundle_version_;
}

std::vector<ProxyRoute> RelayLinkClient::last_resolved_routes() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return last_routes_;
}

void RelayLinkClient::abort_active_session() {
    {
        std::lock_guard<std::mutex> lk(write_mu_);
        write_space_cv_.notify_all();
    }
    std::shared_ptr<IWsSession> s;
    {
        std::lock_guard<std::mutex> lk(session_mu_);
        s = active_session_;
    }
    if (s) {
        try {
            s->abort();
        } catch (...) {
        }
    }
}

void RelayLinkClient::clear_streams() {
    std::map<uint64_t, std::shared_ptr<StreamState>> copy;
    {
        std::lock_guard<std::mutex> lk(stream_mu_);
        copy.swap(streams_);
        inbound_seq_ = core::StreamSequenceTracker{};
        total_buffered_bytes_ = 0;
        active_quack_count_ = 0;
    }
    // Pass 1 (unconditional, zero budget): snapshot cancel metadata + abort local sockets FIRST
    // (before setting st->cancelled so polling workers cannot unwind and erase active_ first!).
    std::vector<std::function<void(int64_t)>> deferred_cancels;
    deferred_cancels.reserve(copy.size());
    for (auto& [id, st] : copy) {
        try {
            auto fn = dispatcher_->detach_stream_gen(id, st->stream_gen);
            if (fn) deferred_cancels.push_back(std::move(fn));
        } catch (...) {
        }
        {
            std::lock_guard<std::mutex> cv_lk(st->cv_mu);
            st->closed.store(true);
            st->cancelled.store(true);
        }
        st->cv.notify_all();
    }
    // Pass 2 (bounded shared 3000ms budget): execute deferred cancels concurrently so one stalled
    // cancel cannot starve the rest, and join all helper threads before returning.
    const int64_t teardown_deadline_ms = steady_now_ms() + 3000;
    if (deferred_cancels.size() == 1) {
        if (steady_now_ms() < teardown_deadline_ms) {
            try {
                deferred_cancels[0](teardown_deadline_ms);
            } catch (...) {
            }
        }
    } else if (deferred_cancels.size() > 1) {
        const size_t worker_count = std::min<size_t>(deferred_cancels.size(), 16);
        std::atomic<size_t> next_idx{0};
        auto run_work = [&] {
            for (;;) {
                const size_t i = next_idx.fetch_add(1);
                if (i >= deferred_cancels.size()) break;
                if (steady_now_ms() >= teardown_deadline_ms) break;
                try {
                    deferred_cancels[i](teardown_deadline_ms);
                } catch (...) {
                }
            }
        };
        auto helper_main = [this, &run_work] {
            const auto tid = std::this_thread::get_id();
            struct OwnedGuard {
                RelayLinkClient* self;
                std::thread::id id;
                ~OwnedGuard() { self->unregister_owned_thread(id); }
            };
            try {
                register_owned_thread(tid);
            } catch (...) {
                return;
            }
            OwnedGuard owned_guard{this, tid};
            run_work();
        };
        std::vector<std::thread> helpers;
        helpers.reserve(worker_count);
        struct JoinAll {
            std::vector<std::thread>& threads;
            ~JoinAll() {
                for (auto& t : threads) {
                    if (t.joinable()) t.join();
                }
            }
        } join_all{helpers};
        for (size_t w = 0; w < worker_count; ++w) {
            try {
                helpers.emplace_back(helper_main);
            } catch (...) {
                run_work();
                break;
            }
        }
    }
}

void RelayLinkClient::cleanup_stream(uint64_t stream_id, const StreamState* expected) {
    std::shared_ptr<StreamState> st;
    {
        std::lock_guard<std::mutex> lk(stream_mu_);
        auto it = streams_.find(stream_id);
        if (it != streams_.end()) {
            if (expected && it->second.get() != expected) {
                return;
            }
            st = it->second;
            if (st->buffered_bytes <= total_buffered_bytes_) {
                total_buffered_bytes_ -= st->buffered_bytes;
            } else {
                total_buffered_bytes_ = 0;
            }
            st->buffered_bytes = 0;
            if (st->req_frame.channel == "quack" && active_quack_count_ > 0) {
                --active_quack_count_;
            }
            st->phase = StreamPhase::Closed;
            streams_.erase(it);
        }
        if (!expected || st != nullptr) {
            inbound_seq_.erase(stream_id);
        }
    }
    if (st) {
        {
            std::lock_guard<std::mutex> cv_lk(st->cv_mu);
            st->closed.store(true);
        }
        st->cv.notify_all();
        {
            std::lock_guard<std::mutex> wlk(write_mu_);
            write_space_cv_.notify_all();
        }
    }
}

void RelayLinkClient::sweep_expired_receiving() {
    if (cfg_.receiving_timeout_ms <= 0) return;
    const int64_t now = clock_->now_ms();
    std::vector<std::shared_ptr<StreamState>> expired;
    // Keep expired Receiving streams in streams_ & inbound_seq_ with phase=Closed until
    // their terminal 504 is committed under write_mu_, so a racing Req reusing stream_id
    // cannot interleave a conflicting Res{seq=0}!
    {
        std::lock_guard<std::mutex> lk(stream_mu_);
        for (auto& [id, st] : streams_) {
            if (st->phase != StreamPhase::Receiving) {
                continue;
            }
            const int64_t cap_deadline =
                (st->upload_started_ms > std::numeric_limits<int64_t>::max() - cfg_.receiving_timeout_ms)
                    ? std::numeric_limits<int64_t>::max()
                    : (st->upload_started_ms + cfg_.receiving_timeout_ms);
            const int64_t deadline = st->req_frame.deadline_ms > 0
                                         ? std::min(st->req_frame.deadline_ms, cap_deadline)
                                         : cap_deadline;
            if (now >= deadline) {
                st->phase = StreamPhase::Closed;
                expired.push_back(st);
            }
        }
    }
    for (auto& st : expired) {
        {
            std::lock_guard<std::mutex> cv_lk(st->cv_mu);
            st->closed.store(true);
            st->cancelled.store(true);
        }
        st->cv.notify_all();
        send_error_res(st->stream_id, 504, "EPL-HTTP-TRANSPORT", {}, st);
        cleanup_stream(st->stream_id, st.get());
    }
    if (!expired.empty()) {
        std::lock_guard<std::mutex> wlk(write_mu_);
        write_space_cv_.notify_all();
    }
}

void RelayLinkClient::start_workers() {
    const size_t n = std::max<size_t>(1, cfg_.max_worker_threads);
    std::vector<std::thread> failed_threads;
    std::exception_ptr startup_err;
    {
        std::lock_guard<std::mutex> lk(worker_pool_mu_);
        worker_pool_stop_ = false;
        worker_tasks_.clear();
        worker_threads_.reserve(n);
        try {
            for (size_t i = 0; i < n; ++i) {
                worker_threads_.emplace_back([this] {
                    register_owned_thread(std::this_thread::get_id());
                    for (;;) {
                        std::function<void()> task;
                        {
                            std::unique_lock<std::mutex> wlk(worker_pool_mu_);
                            worker_pool_cv_.wait(wlk, [&] {
                                return worker_pool_stop_ || !worker_tasks_.empty();
                            });
                            if (worker_pool_stop_ && worker_tasks_.empty()) {
                                break;
                            }
                            task = std::move(worker_tasks_.front());
                            worker_tasks_.pop_front();
                        }
                        try {
                            task();
                        } catch (...) {
                        }
                    }
                    unregister_owned_thread(std::this_thread::get_id());
                });
            }
        } catch (...) {
            startup_err = std::current_exception();
            worker_pool_stop_ = true;
            failed_threads.swap(worker_threads_);
        }
    }
    if (startup_err) {
        worker_pool_cv_.notify_all();
        for (auto& t : failed_threads) {
            if (t.joinable()) t.join();
        }
        std::rethrow_exception(startup_err);
    }
}

void RelayLinkClient::stop_workers() {
    std::vector<std::thread> threads;
    std::deque<std::function<void()>> discarded;
    {
        std::lock_guard<std::mutex> lk(worker_pool_mu_);
        worker_pool_stop_ = true;
        discarded.swap(worker_tasks_);
        threads.swap(worker_threads_);
    }
    // Destroy discarded tasks outside locks so RAII release tokens clean up forwarder state!
    discarded.clear();
    worker_pool_cv_.notify_all();
    for (auto& t : threads) {
        if (t.joinable()) t.join();
    }
}

bool RelayLinkClient::submit_task(std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(worker_pool_mu_);
    if (worker_pool_stop_ || worker_tasks_.size() >= cfg_.max_queued_tasks) {
        return false;
    }
    worker_tasks_.push_back(std::move(fn));
    worker_pool_cv_.notify_one();
    return true;
}

void RelayLinkClient::start_control_workers() {
    const size_t n = std::max<size_t>(1, cfg_.max_control_threads);
    std::vector<std::thread> failed_threads;
    std::exception_ptr startup_err;
    {
        std::lock_guard<std::mutex> lk(control_pool_mu_);
        control_pool_stop_ = false;
        control_tasks_.clear();
        in_flight_control_tasks_.store(0);
        control_threads_.reserve(n);
        try {
            for (size_t i = 0; i < n; ++i) {
                control_threads_.emplace_back([this] {
                    register_owned_thread(std::this_thread::get_id());
                    for (;;) {
                        std::function<void()> task;
                        {
                            std::unique_lock<std::mutex> wlk(control_pool_mu_);
                            control_pool_cv_.wait(wlk, [&] {
                                return control_pool_stop_ || !control_tasks_.empty();
                            });
                            if (control_pool_stop_ && control_tasks_.empty()) {
                                break;
                            }
                            task = std::move(control_tasks_.front());
                            control_tasks_.pop_front();
                        }
                        try {
                            task();
                        } catch (...) {
                        }
                    }
                    unregister_owned_thread(std::this_thread::get_id());
                });
            }
        } catch (...) {
            startup_err = std::current_exception();
            control_pool_stop_ = true;
            failed_threads.swap(control_threads_);
        }
    }
    if (startup_err) {
        control_pool_cv_.notify_all();
        for (auto& t : failed_threads) {
            if (t.joinable()) t.join();
        }
        std::rethrow_exception(startup_err);
    }
}

void RelayLinkClient::stop_control_workers() {
    std::vector<std::thread> threads;
    std::deque<std::function<void()>> discarded;
    {
        std::lock_guard<std::mutex> lk(control_pool_mu_);
        control_pool_stop_ = true;
        discarded.swap(control_tasks_);
        threads.swap(control_threads_);
    }
    discarded.clear();
    control_pool_cv_.notify_all();
    for (auto& t : threads) {
        if (t.joinable()) t.join();
    }
}

bool RelayLinkClient::submit_control_task(std::function<void()> fn) {
    struct ControlCountGuard {
        std::atomic<size_t>& cnt;
        explicit ControlCountGuard(std::atomic<size_t>& c) : cnt(c) { cnt.fetch_add(1); }
        ControlCountGuard(const ControlCountGuard&) = delete;
        ControlCountGuard& operator=(const ControlCountGuard&) = delete;
        ~ControlCountGuard() { cnt.fetch_sub(1); }
    };
    std::lock_guard<std::mutex> lk(control_pool_mu_);
    if (control_pool_stop_ || !session_accepting_work_ || stop_requested_.load() ||
        session_abort_flag_.load() || control_tasks_.size() >= cfg_.max_queued_tasks) {
        return false;
    }
    auto guard = std::make_shared<ControlCountGuard>(in_flight_control_tasks_);
    control_tasks_.push_back([task = std::move(fn), guard] {
        task();
    });
    control_pool_cv_.notify_one();
    return true;
}

void RelayLinkClient::send_required_control(core::Frame f) {
    if (!enqueue_frame(std::move(f), true)) {
        // Fail closed on required control-frame drop rather than silently desyncing peer!
        session_abort_flag_.store(true);
        abort_active_session();
    }
}

bool RelayLinkClient::enqueue_frame(core::Frame f,
                                    bool reserve_control_slot,
                                    bool allow_during_stop) {
    const bool is_oob = core::is_out_of_band_priority(f.type);
    const size_t base_limit = std::max<size_t>(1, cfg_.max_write_queue_data_frames);
    const size_t data_limit = base_limit + (reserve_control_slot ? kReservedControlDataSlots : 0);

    std::unique_lock<std::mutex> lk(write_mu_);
    if (writer_stop_ || (!allow_during_stop && (session_abort_flag_.load() || stop_requested_.load()))) {
        return false;
    }
    if (is_oob) {
        if (write_queue_.oob_size() >= kMaxWriteQueueOobFrames) {
            session_abort_flag_.store(true);
            lk.unlock();
            abort_active_session();
            return false;
        }
    } else if (write_queue_.data_size() >= data_limit) {
        return false;
    }
    if (!write_queue_.push(std::move(f))) {
        if (is_oob) {
            session_abort_flag_.store(true);
            lk.unlock();
            abort_active_session();
        }
        return false;
    }
    write_cv_.notify_one();
    return true;
}

core::OutOfBandFrameQueue RelayLinkClient::make_write_queue() const noexcept {
    const size_t base_limit = std::max<size_t>(1, cfg_.max_write_queue_data_frames);
    return core::OutOfBandFrameQueue(kMaxWriteQueueOobFrames,
                                     base_limit + kReservedControlDataSlots);
}

bool RelayLinkClient::send_with_flow_control(std::shared_ptr<StreamState> st, core::Frame f) {
    if (core::is_out_of_band_priority(f.type)) {
        return enqueue_frame(std::move(f));
    }
    if (st && (st->cancelled.load() || st->closed.load() || st->terminal_sent.load() ||
               session_abort_flag_.load() || stop_requested_.load())) {
        return false;
    }

    std::string raw_payload;
    if (!f.payload_b64.empty() &&
        (f.type == core::FrameType::Chunk || f.type == core::FrameType::Res)) {
        try {
            raw_payload = core::b64std_decode(f.payload_b64);
        } catch (const core::Error&) {
            return false;
        }
    }

    if (raw_payload.empty() || !st || !st->send_window) {
        const size_t base_limit = std::max<size_t>(1, cfg_.max_write_queue_data_frames);
        const int64_t deadline_ms = f.deadline_ms;
        bool timed_out_q = false;
        {
            std::unique_lock<std::mutex> wlk(write_mu_);
            auto can_push = [&] {
                return writer_stop_ || session_abort_flag_.load() || stop_requested_.load() ||
                       (st && (st->cancelled.load() || st->closed.load() || st->terminal_sent.load())) ||
                       write_queue_.data_size() < base_limit;
            };
            // Check can_push() BEFORE rem <= 0 so already-available queue space isn't spuriously timed out!
            if (!can_push()) {
                if (deadline_ms > 0) {
                    int64_t rem = deadline_ms - clock_->now_ms();
                    if (rem <= 0 || !write_space_cv_.wait_for(wlk, std::chrono::milliseconds(rem), can_push)) {
                        timed_out_q = true;
                    }
                } else {
                    write_space_cv_.wait(wlk, can_push);
                }
            }
            if (!timed_out_q) {
                if (writer_stop_ || session_abort_flag_.load() || stop_requested_.load() ||
                    (st && (st->cancelled.load() || st->closed.load() || st->terminal_sent.load()))) {
                    return false;
                }
                core::Frame out = std::move(f);
                if (st) {
                    if (out.type == core::FrameType::Res && st->headers_sent.exchange(true)) {
                        out.type = core::FrameType::Chunk;
                    }
                    if (out.eof && st->terminal_sent.exchange(true)) {
                        return false;
                    }
                    out.seq = st->next_out_seq.fetch_add(1);
                }
                if (!write_queue_.push(std::move(out))) {
                    session_abort_flag_.store(true);
                    wlk.unlock();
                    abort_active_session();
                    return false;
                }
                write_cv_.notify_one();
                return true;
            }
        }
        send_error_res(f.stream_id, 504, "EPL-HTTP-TRANSPORT", {}, st);
        return false;
    }

    const size_t base_limit = std::max<size_t>(1, cfg_.max_write_queue_data_frames);
    size_t offset = 0;
    const bool final_eof = f.eof;
    const int64_t deadline_ms = f.deadline_ms;
    bool first = true;
    while (offset < raw_payload.size()) {
        // 1. Wait for send_window credit under st->cv_mu (DO NOT consume yet!).
        size_t candidate_len = 0;
        bool timed_out_credit = false;
        {
            std::unique_lock<std::mutex> lk(st->cv_mu);
            auto pred = [&] {
                return st->cancelled.load() || st->closed.load() || st->terminal_sent.load() ||
                       session_abort_flag_.load() || stop_requested_.load() ||
                       st->send_window->remaining() > 0;
            };
            if (!pred()) {
                if (deadline_ms > 0) {
                    int64_t rem_ms = deadline_ms - clock_->now_ms();
                    if (rem_ms <= 0 || !st->cv.wait_for(lk, std::chrono::milliseconds(rem_ms), pred)) {
                        timed_out_credit = true;
                    }
                } else {
                    st->cv.wait(lk, pred);
                }
            }
            if (!timed_out_credit) {
                if (st->cancelled.load() || st->closed.load() || st->terminal_sent.load() ||
                    session_abort_flag_.load() || stop_requested_.load()) {
                    return false;
                }
                candidate_len = std::min({st->send_window->remaining(),
                                          core::kMaxFrameRawBytes,
                                          raw_payload.size() - offset});
            }
        }
        if (timed_out_credit) {
            send_error_res(f.stream_id, 504, "EPL-HTTP-TRANSPORT", {}, st);
            return false;
        }
        if (candidate_len == 0) {
            continue;
        }

        // 2. Encode payload outside all locks.
        std::string encoded_piece =
            core::b64std_encode(std::string_view(raw_payload).substr(offset, candidate_len));

        // 3 & 4. Acquire write_mu_, wait for space, then atomically re-check, consume credit,
        //        update headers_sent/terminal_sent, assign seq, and push into write_queue_!
        //        Lock ordering is strictly write_mu_ -> st->cv_mu (never reversed).
        bool timed_out_q = false;
        bool retry_credit = false;
        {
            std::unique_lock<std::mutex> wlk(write_mu_);
            auto can_push = [&] {
                return writer_stop_ || session_abort_flag_.load() || stop_requested_.load() ||
                       st->cancelled.load() || st->closed.load() || st->terminal_sent.load() ||
                       write_queue_.data_size() < base_limit;
            };
            if (!can_push()) {
                if (deadline_ms > 0) {
                    int64_t rem = deadline_ms - clock_->now_ms();
                    if (rem <= 0 || !write_space_cv_.wait_for(wlk, std::chrono::milliseconds(rem), can_push)) {
                        timed_out_q = true;
                    }
                } else {
                    write_space_cv_.wait(wlk, can_push);
                }
            }
            if (!timed_out_q) {
                if (writer_stop_ || session_abort_flag_.load() || stop_requested_.load() ||
                    st->cancelled.load() || st->closed.load() || st->terminal_sent.load()) {
                    return false;
                }
                {
                    std::lock_guard<std::mutex> clk(st->cv_mu);
                    if (st->cancelled.load() || st->closed.load() || st->terminal_sent.load() ||
                        session_abort_flag_.load() || stop_requested_.load()) {
                        return false;
                    }
                    if (st->send_window->remaining() < candidate_len) {
                        retry_credit = true;
                    } else {
                        (void)st->send_window->consume(candidate_len);
                    }
                }
                if (!retry_credit) {
                    core::Frame piece;
                    if (first) {
                        piece = f;
                        if (piece.type == core::FrameType::Res && st->headers_sent.exchange(true)) {
                            piece.type = core::FrameType::Chunk;
                        }
                    } else {
                        piece.type = core::FrameType::Chunk;
                        piece.stream_id = f.stream_id;
                        piece.deadline_ms = deadline_ms;
                    }
                    piece.payload_b64 = std::move(encoded_piece);
                    piece.eof = final_eof && (offset + candidate_len >= raw_payload.size());
                    if (piece.eof) {
                        st->terminal_sent.store(true);
                    }
                    piece.seq = st->next_out_seq.fetch_add(1);
                    if (!write_queue_.push(std::move(piece))) {
                        session_abort_flag_.store(true);
                        wlk.unlock();
                        abort_active_session();
                        return false;
                    }
                    write_cv_.notify_one();
                    offset += candidate_len;
                    first = false;
                }
            }
        }
        if (timed_out_q) {
            send_error_res(f.stream_id, 504, "EPL-HTTP-TRANSPORT", {}, st);
            return false;
        }
        if (retry_credit) {
            continue;
        }
    }
    return true;
}

void RelayLinkClient::send_error_res(uint64_t stream_id,
                                     int http_status,
                                     std::string_view code,
                                     std::string_view message,
                                     std::shared_ptr<StreamState> existing,
                                     bool lookup_existing) {
    if (stream_id == 0) return;
    std::shared_ptr<StreamState> st = std::move(existing);
    if (!st && lookup_existing) {
        std::lock_guard<std::mutex> lk(stream_mu_);
        if (auto it = streams_.find(stream_id); it != streams_.end()) {
            st = it->second;
        }
    }
    const size_t base_limit = std::max<size_t>(1, cfg_.max_write_queue_data_frames);
    const size_t data_limit = base_limit + kReservedControlDataSlots;
    const bool is_mcp = (st && st->req_frame.channel == "mcp");
    std::string body_bytes;
    if (!message.empty()) {
        if (is_mcp) {
            body_bytes = nlohmann::json{
                {"jsonrpc", "2.0"},
                {"id", nullptr},
                {"error", {
                    {"code", -32000},
                    {"message", std::string(message)},
                    {"data", {{"error_code", std::string(code)}}},
                }},
            }.dump();
        } else {
            body_bytes = std::string(message);
        }
    }
    std::string encoded_msg = body_bytes.empty() ? std::string() : core::b64std_encode(body_bytes);

    bool need_abort = false;
    bool notify_stream = false;
    {
        // Commit headers_sent/terminal_sent check, seq assignment, and reserved-control push
        // atomically under write_mu_ so errors never jump ahead of an unpushed Res with lower seq!
        std::lock_guard<std::mutex> wlk(write_mu_);
        if (writer_stop_ || session_abort_flag_.load() || stop_requested_.load()) {
            notify_stream = (st != nullptr);
        } else if (st && st->terminal_sent.exchange(true)) {
            notify_stream = true;
        } else if (write_queue_.data_size() >= data_limit) {
            need_abort = true;
            notify_stream = (st != nullptr);
        } else {
            core::Frame fr;
            fr.stream_id = stream_id;
            fr.eof = true;
            fr.meta = {{"error_code", std::string(code)}};
            if (st && st->headers_sent.load()) {
                // Single-terminal framing invariant: after Res headers, emit Chunk(eof=true), NEVER a 2nd Res!
                fr.type = core::FrameType::Chunk;
            } else {
                if (st) st->headers_sent.store(true);
                fr.type = core::FrameType::Res;
                fr.http_status = http_status;
                if (!encoded_msg.empty()) {
                    fr.payload_b64 = std::move(encoded_msg);
                }
            }
            if (st) {
                fr.seq = st->next_out_seq.fetch_add(1);
                notify_stream = true;
            }
            if (!write_queue_.push(std::move(fr))) {
                need_abort = true;
                notify_stream = (st != nullptr);
            } else {
                write_cv_.notify_one();
            }
        }
    }
    if (notify_stream && st) {
        {
            std::lock_guard<std::mutex> cv_lk(st->cv_mu);
            (void)0;
        }
        st->cv.notify_all();
        std::lock_guard<std::mutex> wlk(write_mu_);
        write_space_cv_.notify_all();
    }
    if (need_abort) {
        session_abort_flag_.store(true);
        abort_active_session();
    }
}

void RelayLinkClient::writer_loop(IWsSession* session) {
    register_owned_thread(std::this_thread::get_id());
    try {
        for (;;) {
            core::Frame next;
            {
                std::unique_lock<std::mutex> lk(write_mu_);
                write_cv_.wait(lk, [&] { return writer_stop_ || !write_queue_.empty(); });
                if (write_queue_.empty() && writer_stop_) {
                    break;
                }
                auto opt = write_queue_.pop();
                if (!opt) continue;
                next = std::move(*opt);
                writer_busy_ = true;
                write_space_cv_.notify_all();
            }
            std::string encoded;
            bool encoded_ok = true;
            try {
                encoded = core::FrameCodec::encode(next);
            } catch (...) {
                encoded_ok = false;
            }
            bool send_ok = true;
            if (encoded_ok) {
                send_ok = session->send_text(encoded);
            }
            {
                std::lock_guard<std::mutex> lk(write_mu_);
                writer_busy_ = false;
                write_space_cv_.notify_all();
            }
            if (!encoded_ok || !send_ok) {
                session_abort_flag_.store(true);
                session->abort();
                break;
            }
        }
    } catch (...) {
        {
            std::lock_guard<std::mutex> lk(write_mu_);
            writer_busy_ = false;
        }
        session_abort_flag_.store(true);
        try {
            session->abort();
        } catch (...) {
        }
    }
    {
        std::lock_guard<std::mutex> lk(write_mu_);
        writer_busy_ = false;
        write_space_cv_.notify_all();
    }
    unregister_owned_thread(std::this_thread::get_id());
}

void RelayLinkClient::heartbeat_loop(IWsSession* session) {
    register_owned_thread(std::this_thread::get_id());
    try {
        const int64_t poll_ms =
            std::max<int64_t>(20, std::min<int64_t>(cfg_.heartbeat_interval_ms, 50));
        int64_t last_ping_ms = clock_->now_ms();
        int64_t last_prune_ms = last_ping_ms;
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(hb_mu_);
                hb_cv_.wait_for(lk, std::chrono::milliseconds(poll_ms), [&] {
                    return hb_stop_ || stop_requested_.load() || session_abort_flag_.load();
                });
                if (hb_stop_ || stop_requested_.load() || session_abort_flag_.load()) {
                    lk.unlock();
                    {
                        std::unique_lock<std::mutex> wlk(write_mu_);
                        if (shutdown_goaway_pending_) {
                            write_space_cv_.wait_for(wlk, std::chrono::milliseconds(150), [&] {
                                return write_queue_.empty() && !writer_busy_;
                            });
                            shutdown_goaway_pending_ = false;
                            session_abort_flag_.store(true);
                            wlk.unlock();
                            session->abort();
                        }
                    }
                    break;
                }
            }
            if (check_heartbeat_lease()) {
                session->abort();
                break;
            }
            (void)check_planned_reconnect();
            if (state_.load() == RelayLinkState::Draining) {
                const int64_t ddl = drain_deadline_ms_.load();
                if (ddl > 0 && try_seal_drain(steady_now_ms() >= ddl)) {
                    session->abort();
                    break;
                }
            }
            sweep_expired_receiving();
            int64_t now = clock_->now_ms();
            if (now - last_ping_ms >= cfg_.heartbeat_interval_ms) {
                last_ping_ms = now;
                (void)send_ping();
            }
            if (now - last_prune_ms >= 60000) {
                last_prune_ms = now;
                try {
                    (void)replay_ledger_->prune_past_skew(
                        now, core::kAssertionSeenKeepSec * 1000LL);
                } catch (...) {
                }
            }
        }
    } catch (...) {
        session_abort_flag_.store(true);
        try {
            session->abort();
        } catch (...) {
        }
    }
    unregister_owned_thread(std::this_thread::get_id());
}

bool RelayLinkClient::perform_handshake(IWsSession& session,
                                        const CloudEnrollment& enrollment,
                                        std::string& out_session_id,
                                        int64_t& out_reconnect_before_s) {
    try {
        state_.store(RelayLinkState::Handshaking);
        AbortWatchdog watchdog(cfg_.handshake_timeout_ms, [&] {
            session.abort();
        });

        core::Frame hello;
        hello.type = core::FrameType::Hello;
        hello.proto = std::string(core::kProtoVersion);
        hello.outpost_id = enrollment.outpost_id;
        hello.tenant_id = enrollment.tenant_id;
        hello.enrollment_gen = enrollment.enrollment_gen;
        hello.outpost_version = cfg_.outpost_version;
        hello.min_gw_proto = cfg_.min_gw_proto;
        hello.caps = cfg_.caps;
        hello.nonce_c = core::rand_hex(16);

        if (!session.send_text(core::FrameCodec::encode(hello))) {
            return false;
        }

        auto raw_chal = session.read_text(kMaxWireReadBytes);
        if (!raw_chal) return false;
        auto chal = core::FrameCodec::decode(*raw_chal);
        if (!chal || chal->type != core::FrameType::Challenge || chal->nonce_g.empty()) {
            return false;
        }
        if (!chal->proto.empty() && chal->proto != core::kProtoVersion) {
            return false;
        }

        core::PKey priv = core::ec_private_from_pem(enrollment.outpost_privkey_pem);
        std::string proof_msg = core::build_link_proof_message(
            enrollment.gateway_origin, enrollment.tenant_id, enrollment.outpost_id,
            enrollment.enrollment_gen, chal->nonce_g, hello.nonce_c);
        core::Frame proof;
        proof.type = core::FrameType::Proof;
        proof.sig = core::b64url_encode(core::es256_sign(priv, proof_msg));
        if (!session.send_text(core::FrameCodec::encode(proof))) {
            return false;
        }

        auto raw_ready = session.read_text(kMaxWireReadBytes);
        if (!raw_ready) return false;
        auto ready = core::FrameCodec::decode(*raw_ready);
        if (!ready || ready->type != core::FrameType::Ready || ready->link_session_id.empty()) {
            return false;
        }

        watchdog.disarm();
        out_session_id = ready->link_session_id;
        out_reconnect_before_s = ready->reconnect_before_s;
        return true;
    } catch (...) {
        return false;
    }
}

void RelayLinkClient::run_loop() {
    int64_t base_backoff_ms = std::max<int64_t>(10, cfg_.reconnect_base_ms);
    int64_t backoff_ms = base_backoff_ms;
    bool connected_once = false;

    while (!stop_requested_.load()) {
        std::optional<CloudEnrollment> enrollment;
        try {
            enrollment = enrollment_store_->load();
        } catch (...) {
            enrollment.reset();
        }
        if (!enrollment.has_value() || !enrollment->active) {
            state_.store(RelayLinkState::Disconnected);
            std::unique_lock<std::mutex> lk(stop_mu_);
            stop_cv_.wait_for(lk, std::chrono::milliseconds(backoff_ms),
                              [&] { return stop_requested_.load(); });
            continue;
        }

        if (connected_once) {
            reconnect_count_.fetch_add(1);
        }
        bool reached_ready = false;
        try {
            run_one_session(*enrollment, reached_ready);
        } catch (...) {
            reached_ready = false;
        }
        cleanse_enrollment(*enrollment);
        connected_once = true;

        if (stop_requested_.load()) break;
        if (reached_ready) {
            backoff_ms = base_backoff_ms;
        }

        int64_t retry_ms = drain_retry_after_ms_.exchange(0);
        int64_t sleep_ms = retry_ms > 0 ? std::min(retry_ms, cfg_.reconnect_max_ms)
                                        : std::min<int64_t>(backoff_ms, cfg_.reconnect_max_ms);
        state_.store(RelayLinkState::Disconnected);
        std::unique_lock<std::mutex> lk(stop_mu_);
        stop_cv_.wait_for(lk, std::chrono::milliseconds(sleep_ms),
                          [&] { return stop_requested_.load(); });
        if (!reached_ready) {
            backoff_ms = std::min<int64_t>(backoff_ms * 2, cfg_.reconnect_max_ms);
        }
    }
}

void RelayLinkClient::run_one_session(const CloudEnrollment& enrollment, bool& out_reached_ready) {
    out_reached_ready = false;
    if (stop_requested_.load()) return;

    state_.store(RelayLinkState::Connecting);
    std::string url = cfg_.link_url.empty() ? enrollment.link_url : cfg_.link_url;
    if (!is_allowed_ws_url(url, cfg_.allow_insecure_transport)) {
        state_.store(RelayLinkState::Disconnected);
        return;
    }

    if (proxy_resolver_) {
        try {
            auto routes = proxy_resolver_->resolve(url);
            std::lock_guard<std::mutex> lk(state_mu_);
            last_routes_ = std::move(routes);
        } catch (...) {
        }
    }

    WsConnectOptions opts;
    opts.url = url;
    opts.subprotocol = std::string(core::kSubprotocol);
    opts.connect_timeout_ms = cfg_.connect_timeout_ms;
    opts.ca_bundle_path = cfg_.ca_bundle_path;

    std::shared_ptr<IWsSession> session;
    try {
        session = std::shared_ptr<IWsSession>(ws_transport_->connect(opts));
    } catch (...) {
        return;
    }
    if (!session) return;

    {
        std::lock_guard<std::mutex> lk(session_mu_);
        if (stop_requested_.load()) {
            try {
                session->abort();
            } catch (...) {
            }
            return;
        }
        active_session_ = session;
    }
    session_abort_flag_.store(false);
    drain_deadline_ms_.store(0);
    next_op_stream_id_.store(2);

    struct SessionGuard {
        RelayLinkClient* self;
        std::shared_ptr<IWsSession> s;
        ~SessionGuard() {
            try {
                s->abort();
            } catch (...) {
            }
            std::lock_guard<std::mutex> lk(self->session_mu_);
            if (self->active_session_ == s) {
                self->active_session_.reset();
            }
        }
    } session_guard{this, session};

    try {
        auto av = std::make_shared<core::AssertionVerifier>(
            enrollment.trust_bundle, bundle_verifier_, clock_);
        auto apv = std::make_shared<core::ApprovalV2Verifier>(
            enrollment.trust_bundle, bundle_verifier_, clock_);
        std::lock_guard<std::mutex> lk(state_mu_);
        current_bundle_ = enrollment.trust_bundle;
        bundle_version_ = enrollment.trust_bundle.bundle_version;
        assertion_verifier_ = std::move(av);
        approval_verifier_ = std::move(apv);
    } catch (...) {
        return;
    }

    std::string session_id;
    int64_t reconnect_before_s = 0;
    if (!perform_handshake(*session, enrollment, session_id, reconnect_before_s)) {
        return;
    }
    if (stop_requested_.load() || session_abort_flag_.load()) {
        return;
    }

    out_reached_ready = true;
    const int64_t now_ms = clock_->now_ms();
    last_inbound_ms_.store(now_ms);
    int64_t planned_s = compute_planned_delay_s(cfg_, reconnect_before_s);
    planned_reconnect_at_ms_.store(now_ms + planned_s * 1000LL);
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        link_session_id_ = session_id;
    }
    {
        std::lock_guard<std::mutex> lk(write_mu_);
        writer_stop_ = false;
        writer_busy_ = false;
        shutdown_goaway_pending_ = false;
        write_queue_ = make_write_queue();
    }
    {
        std::lock_guard<std::mutex> lk(hb_mu_);
        hb_stop_ = false;
    }
    {
        std::lock_guard<std::mutex> lk(control_pool_mu_);
        session_accepting_work_ = true;
    }
    state_.store(RelayLinkState::Ready);

    std::thread writer;
    std::thread hb;
    struct ThreadGuard {
        RelayLinkClient* self;
        IWsSession* raw_session;
        std::thread& writer;
        std::thread& hb;
        ~ThreadGuard() {
            {
                std::lock_guard<std::mutex> clk(self->control_pool_mu_);
                self->session_accepting_work_ = false;
                self->session_abort_flag_.store(true);
            }
            {
                std::lock_guard<std::mutex> lk(self->hb_mu_);
                self->hb_stop_ = true;
                self->hb_cv_.notify_all();
            }
            {
                std::unique_lock<std::mutex> wlk(self->write_mu_);
                if (self->shutdown_goaway_pending_) {
                    self->write_space_cv_.wait_for(wlk, std::chrono::milliseconds(150), [&] {
                        return self->write_queue_.empty() && !self->writer_busy_;
                    });
                    self->shutdown_goaway_pending_ = false;
                }
            }
            self->clear_streams();
            {
                std::lock_guard<std::mutex> wlk(self->write_mu_);
                self->write_space_cv_.notify_all();
            }
            try {
                raw_session->abort();
            } catch (...) {
            }
            if (hb.joinable()) hb.join();
            self->stop_workers();
            self->stop_control_workers();
            {
                std::lock_guard<std::mutex> lk(self->write_mu_);
                self->writer_stop_ = true;
                self->write_cv_.notify_all();
                self->write_space_cv_.notify_all();
            }
            if (writer.joinable()) writer.join();
        }
    } thread_guard{this, session.get(), writer, hb};

    start_control_workers();
    start_workers();
    writer = std::thread([this, raw = session.get()] { writer_loop(raw); });
    hb = std::thread([this, raw = session.get()] { heartbeat_loop(raw); });

    (void)push_catalog();

    while (!stop_requested_.load() && !session_abort_flag_.load()) {
        std::optional<std::string> raw;
        try {
            raw = session->read_text(kMaxWireReadBytes);
        } catch (...) {
            break;
        }
        if (!raw) break;
        if (stop_requested_.load() || session_abort_flag_.load()) break;
        last_inbound_ms_.store(clock_->now_ms());
        auto frame = core::FrameCodec::decode(*raw);
        if (!frame) {
            session_abort_flag_.store(true);
            session->abort();
            break;
        }

        try {
            if (frame->type == core::FrameType::Req) {
                handle_req(enrollment, *frame);
            } else if (frame->type == core::FrameType::Chunk) {
                handle_chunk(enrollment, *frame);
            } else {
                handle_frame(enrollment, *frame);
            }
        } catch (...) {
            if (frame->stream_id != 0) {
                send_error_res(frame->stream_id, 500, "EPL-INTERNAL-ERROR");
            }
        }
    }
}

void RelayLinkClient::handle_frame(const CloudEnrollment& enrollment, const core::Frame& f) {
    switch (f.type) {
        case core::FrameType::Window:
            handle_window(f);
            break;
        case core::FrameType::Cancel:
            handle_cancel(f);
            break;
        case core::FrameType::Approval:
            if (!submit_control_task([this, enrollment, f] {
                    if (stop_requested_.load() || session_abort_flag_.load()) return;
                    handle_approval(enrollment, f);
                })) {
                if (!stop_requested_.load() && !session_abort_flag_.load()) {
                    core::Frame res;
                    res.type = core::FrameType::Res;
                    res.stream_id = next_op_stream_id_.fetch_add(2);
                    res.id = f.id;
                    res.http_status = 503;
                    res.eof = true;
                    res.meta = {{"error_code", "EPL-INTERNAL-ERROR"}};
                    send_required_control(std::move(res));
                }
            }
            break;
        case core::FrameType::TrustUpdate:
            if (!submit_control_task([this, enrollment, f] {
                    if (stop_requested_.load() || session_abort_flag_.load()) return;
                    handle_trust_update(enrollment, f);
                })) {
                if (!stop_requested_.load() && !session_abort_flag_.load()) {
                    core::Frame res;
                    res.type = core::FrameType::Res;
                    res.stream_id = next_op_stream_id_.fetch_add(2);
                    res.id = f.id;
                    res.http_status = 503;
                    res.eof = true;
                    res.meta = {{"error_code", "EPL-INTERNAL-ERROR"}};
                    send_required_control(std::move(res));
                }
            }
            break;
        case core::FrameType::Ping: {
            core::Frame pong;
            pong.type = core::FrameType::Pong;
            pong.ts_ms = f.ts_ms;
            (void)enqueue_frame(std::move(pong));
            break;
        }
        case core::FrameType::Pong:
            break;
        case core::FrameType::Goaway:
            handle_goaway(f);
            break;
        default:
            break;
    }
}

void RelayLinkClient::handle_req(const CloudEnrollment& enrollment, const core::Frame& f) {
    // Check active stream_id collision FIRST: duplicate Req on an occupied stream is a
    // connection protocol violation and MUST abort session without injecting a conflicting Res!
    // Unlock stream_mu_ before calling abort_active_session()!
    bool early_duplicate = false;
    {
        std::lock_guard<std::mutex> lk(stream_mu_);
        early_duplicate = (streams_.find(f.stream_id) != streams_.end());
    }
    if (early_duplicate) {
        session_abort_flag_.store(true);
        abort_active_session();
        return;
    }
    if ((f.stream_id & 1ULL) == 0) {
        send_error_res(f.stream_id, 400, "EPL-PROTOCOL-VIOLATION", {}, nullptr, false);
        return;
    }
    if (state_.load() == RelayLinkState::Draining) {
        send_error_res(f.stream_id, 503, "EPL-LINK-DRAINING", {}, nullptr, false);
        return;
    }

    std::string initial_body;
    if (!f.payload_b64.empty()) {
        try {
            initial_body = core::b64std_decode(f.payload_b64);
        } catch (const core::Error&) {
            send_error_res(f.stream_id, 400, "EPL-MALFORMED-INPUT", {}, nullptr, false);
            return;
        }
    }
    if (initial_body.size() > core::kMaxRequestTotalBytes) {
        send_error_res(f.stream_id, 413, "EPL-PAYLOAD-TOO-LARGE", {}, nullptr, false);
        return;
    }

    const bool is_quack = (f.channel == "quack");
    const size_t initial_size = initial_body.size();
    std::shared_ptr<StreamState> st;
    std::string finalized_body;
    bool ready_to_dispatch = false;
    int reject_status = 0;
    std::string_view reject_code;

    // Never call send_error_res() while holding stream_mu_!
    {
        std::lock_guard<std::mutex> lk(stream_mu_);
        if (streams_.find(f.stream_id) != streams_.end()) {
            reject_status = -1;  // Active-ID collision -> abort outside lock
        } else if (state_.load() == RelayLinkState::Draining) {
            reject_status = 503;
            reject_code = "EPL-LINK-DRAINING";
        } else if (streams_.size() >= cfg_.max_active_streams) {
            reject_status = 503;
            reject_code = "EPL-QUACK-CAP-EXCEEDED";
        } else if (is_quack && active_quack_count_ >= cfg_.max_concurrent_quack) {
            reject_status = 503;
            reject_code = "EPL-QUACK-CAP-EXCEEDED";
        } else if (total_buffered_bytes_ + initial_size > cfg_.max_total_buffered_bytes) {
            reject_status = 503;
            reject_code = "EPL-PAYLOAD-TOO-LARGE";
        } else if (!inbound_seq_.accept(f.stream_id, f.seq)) {
            reject_status = 400;
            reject_code = "EPL-PROTOCOL-VIOLATION";
        } else {
            st = std::make_shared<StreamState>();
            st->stream_id = f.stream_id;
            st->stream_gen = next_stream_gen_.fetch_add(1);
            st->upload_started_ms = clock_->now_ms();
            st->req_frame = f;
            st->send_window = std::make_shared<core::StreamFlowWindow>(
                f.credit_bytes > 0 ? f.credit_bytes : cfg_.initial_window_bytes);
            st->recv_window = std::make_shared<core::StreamFlowWindow>(cfg_.initial_window_bytes);
            if (initial_size > 0 && !st->recv_window->consume(initial_size)) {
                inbound_seq_.erase(f.stream_id);
                reject_status = 413;
                reject_code = "EPL-PAYLOAD-TOO-LARGE";
                st.reset();
            } else {
                if (is_quack) ++active_quack_count_;
                st->buffered_bytes = initial_size;
                total_buffered_bytes_ += initial_size;
                if (f.eof) {
                    st->phase = StreamPhase::Dispatched;
                    finalized_body = std::move(initial_body);
                    ready_to_dispatch = true;
                } else {
                    st->phase = StreamPhase::Receiving;
                    st->body_accum = std::move(initial_body);
                }
                streams_[st->stream_id] = st;
            }
        }
    }

    if (reject_status == -1) {
        session_abort_flag_.store(true);
        abort_active_session();
        return;
    }
    if (reject_status != 0) {
        // Rejected Req was never accepted into streams_; do NOT mutate an existing active stream!
        send_error_res(f.stream_id, reject_status, reject_code, {}, nullptr, false);
        return;
    }

    if (!f.eof && initial_size > 0) {
        {
            std::lock_guard<std::mutex> lk(stream_mu_);
            if (auto it = streams_.find(f.stream_id); it != streams_.end()) {
                it->second->recv_window->grant(initial_size);
            }
        }
        core::Frame win;
        win.type = core::FrameType::Window;
        win.stream_id = f.stream_id;
        win.credit_bytes = static_cast<uint32_t>(initial_size);
        send_required_control(std::move(win));
    }

    if (ready_to_dispatch) {
        struct ReleaseToken {
            RelayLinkClient* self;
            std::shared_ptr<StreamState> st;
            ReleaseToken(RelayLinkClient* s, std::shared_ptr<StreamState> state)
                : self(s), st(std::move(state)) {}
            ReleaseToken(const ReleaseToken&) = delete;
            ReleaseToken& operator=(const ReleaseToken&) = delete;
            ~ReleaseToken() {
                try {
                    self->dispatcher_->release_stream_gen(st->stream_id, st->stream_gen);
                } catch (...) {
                }
                self->cleanup_stream(st->stream_id, st.get());
            }
        };
        auto token = std::make_shared<ReleaseToken>(this, st);
        dispatcher_->prepare_stream_gen(st->stream_id, is_quack, st->stream_gen);
        bool queued = submit_task(
            [this, enrollment, st, token, body = std::move(finalized_body)]() mutable {
                verify_and_dispatch(enrollment, st, std::move(body));
                token.reset();
            });
        if (!queued) {
            send_error_res(st->stream_id, 503, "EPL-QUACK-CAP-EXCEEDED", {}, st);
        }
    }
}

void RelayLinkClient::handle_chunk(const CloudEnrollment& enrollment, const core::Frame& f) {
    std::shared_ptr<StreamState> ready_st;
    std::shared_ptr<StreamState> err_st;
    std::shared_ptr<StreamState> cancel_dispatched_st;
    std::string finalized_body;
    bool is_quack = false;
    size_t chunk_len = 0;
    int err_status = 0;
    std::string_view err_code;

    // Never hold stream_mu_ while locking st->cv_mu or calling send_error_res()!
    {
        std::lock_guard<std::mutex> lk(stream_mu_);
        auto it = streams_.find(f.stream_id);
        if (it == streams_.end() || it->second->cancelled.load() ||
            it->second->phase == StreamPhase::Closed) {
            return;
        }
        auto& st = it->second;
        if (st->phase != StreamPhase::Receiving) {
            cancel_dispatched_st = st;
            err_status = 400;
            err_code = "EPL-PROTOCOL-VIOLATION";
        } else if (!inbound_seq_.accept(f.stream_id, f.seq)) {
            err_st = st;
            err_status = 400;
            err_code = "EPL-PROTOCOL-VIOLATION";
        } else {
            std::string decoded;
            try {
                decoded = core::b64std_decode(f.payload_b64);
            } catch (const core::Error&) {
                err_st = st;
                err_status = 400;
                err_code = "EPL-MALFORMED-INPUT";
            }
            if (err_status == 0) {
                chunk_len = decoded.size();
                if (!st->recv_window->consume(chunk_len)) {
                    err_st = st;
                    err_status = 413;
                    err_code = "EPL-PAYLOAD-TOO-LARGE";
                } else if (st->body_accum.size() + chunk_len > core::kMaxRequestTotalBytes ||
                           total_buffered_bytes_ + chunk_len > cfg_.max_total_buffered_bytes) {
                    err_st = st;
                    err_status = 413;
                    err_code = "EPL-PAYLOAD-TOO-LARGE";
                } else {
                    st->body_accum.append(decoded);
                    st->buffered_bytes += chunk_len;
                    total_buffered_bytes_ += chunk_len;
                    if (f.eof) {
                        st->phase = StreamPhase::Dispatched;
                        finalized_body = std::move(st->body_accum);
                        st->body_accum.clear();
                        is_quack = (st->req_frame.channel == "quack");
                        ready_st = st;
                    }
                }
            }
        }
    }

    if (cancel_dispatched_st) {
        {
            std::lock_guard<std::mutex> cv_lk(cancel_dispatched_st->cv_mu);
            cancel_dispatched_st->cancelled.store(true);
        }
        cancel_dispatched_st->cv.notify_all();
        {
            std::lock_guard<std::mutex> wlk(write_mu_);
            write_space_cv_.notify_all();
        }
        const uint64_t sid = cancel_dispatched_st->stream_id;
        const uint64_t sgen = cancel_dispatched_st->stream_gen;
        (void)submit_control_task([this, sid, sgen] {
            try {
                (void)dispatcher_->cancel_stream_gen(sid, "protocol_violation", sgen);
            } catch (...) {
            }
        });
        send_error_res(f.stream_id, err_status, err_code, {}, cancel_dispatched_st);
        return;
    }

    if (err_status != 0) {
        send_error_res(f.stream_id, err_status, err_code, {}, err_st);
        if (err_st) {
            cleanup_stream(f.stream_id, err_st.get());
        }
        return;
    }

    if (chunk_len > 0 && !f.eof) {
        {
            std::lock_guard<std::mutex> lk(stream_mu_);
            if (auto it = streams_.find(f.stream_id); it != streams_.end()) {
                it->second->recv_window->grant(chunk_len);
            }
        }
        core::Frame win;
        win.type = core::FrameType::Window;
        win.stream_id = f.stream_id;
        win.credit_bytes = static_cast<uint32_t>(chunk_len);
        send_required_control(std::move(win));
    }

    if (ready_st) {
        struct ReleaseToken {
            RelayLinkClient* self;
            std::shared_ptr<StreamState> st;
            ReleaseToken(RelayLinkClient* s, std::shared_ptr<StreamState> state)
                : self(s), st(std::move(state)) {}
            ReleaseToken(const ReleaseToken&) = delete;
            ReleaseToken& operator=(const ReleaseToken&) = delete;
            ~ReleaseToken() {
                try {
                    self->dispatcher_->release_stream_gen(st->stream_id, st->stream_gen);
                } catch (...) {
                }
                self->cleanup_stream(st->stream_id, st.get());
            }
        };
        auto token = std::make_shared<ReleaseToken>(this, ready_st);
        dispatcher_->prepare_stream_gen(ready_st->stream_id, is_quack, ready_st->stream_gen);
        bool queued = submit_task(
            [this, enrollment, ready_st, token, body = std::move(finalized_body)]() mutable {
                verify_and_dispatch(enrollment, ready_st, std::move(body));
                token.reset();
            });
        if (!queued) {
            send_error_res(ready_st->stream_id, 503, "EPL-QUACK-CAP-EXCEEDED", {}, ready_st);
        }
    }
}

void RelayLinkClient::handle_window(const core::Frame& f) {
    std::shared_ptr<StreamState> st;
    {
        std::lock_guard<std::mutex> lk(stream_mu_);
        if (auto it = streams_.find(f.stream_id); it != streams_.end()) {
            st = it->second;
        }
    }
    if (!st || !st->send_window) return;
    {
        std::lock_guard<std::mutex> lk(st->cv_mu);
        st->send_window->grant(f.credit_bytes);
    }
    st->cv.notify_all();
}

void RelayLinkClient::handle_cancel(const core::Frame& f) {
    std::shared_ptr<StreamState> st;
    bool was_receiving = false;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(stream_mu_);
        if (auto it = streams_.find(f.stream_id);
            it != streams_.end() && it->second->phase != StreamPhase::Closed) {
            st = it->second;
            was_receiving = (st->phase == StreamPhase::Receiving);
            if (was_receiving) {
                st->phase = StreamPhase::Closed;
            }
            gen = st->stream_gen;
        }
    }
    if (!st) {
        // Unknown/already-closed stream: immediately reply already_done without submitting gen=0!
        core::Frame ack;
        ack.type = core::FrameType::CancelAck;
        ack.stream_id = f.stream_id;
        ack.cancel_state = "already_done";
        (void)enqueue_frame(std::move(ack));
        return;
    }
    {
        std::lock_guard<std::mutex> lk(st->cv_mu);
        st->cancelled.store(true);
    }
    st->cv.notify_all();
    {
        std::lock_guard<std::mutex> wlk(write_mu_);
        write_space_cv_.notify_all();
    }
    if (was_receiving) {
        // Enqueue CancelAck BEFORE cleanup_stream() so drain cannot finish before CancelAck is queued!
        core::Frame ack;
        ack.type = core::FrameType::CancelAck;
        ack.stream_id = f.stream_id;
        ack.cancel_state = "cancelled";
        (void)enqueue_frame(std::move(ack));
        cleanup_stream(f.stream_id, st.get());
        return;
    }

    bool submitted = submit_control_task([this, stream_id = f.stream_id, reason = f.reason, gen] {
        core::Frame ack;
        try {
            ack = dispatcher_->cancel_stream_gen(stream_id, reason, gen);
        } catch (...) {
            ack.cancel_state = "in_flight_rfc";
        }
        ack.type = core::FrameType::CancelAck;
        ack.stream_id = stream_id;
        (void)enqueue_frame(std::move(ack));
    });
    if (!submitted) {
        core::Frame ack;
        ack.type = core::FrameType::CancelAck;
        ack.stream_id = f.stream_id;
        ack.cancel_state = "in_flight_rfc";
        (void)enqueue_frame(std::move(ack));
    }
}

void RelayLinkClient::handle_approval(const CloudEnrollment& enrollment, const core::Frame& f) {
    core::Frame res;
    res.type = core::FrameType::Res;
    res.stream_id = next_op_stream_id_.fetch_add(2);
    res.id = f.id;
    res.eof = true;

    try {
        if (!cfg_.approval_context_provider) {
            res.http_status = 403;
            res.meta = {{"error_code", "EPL-APPROVAL-INVALID"}};
            send_required_control(std::move(res));
            return;
        }
        auto ctx = cfg_.approval_context_provider(f);
        if (!ctx.has_value()) {
            res.http_status = 404;
            res.meta = {{"error_code", "EPL-APPROVAL-INVALID"}};
            send_required_control(std::move(res));
            return;
        }

        std::shared_ptr<core::ApprovalV2Verifier> av;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            av = approval_verifier_;
        }
        if (!av) {
            res.http_status = 503;
            res.meta = {{"error_code", "EPL-APPROVAL-INVALID"}};
            send_required_control(std::move(res));
            return;
        }

        if (stop_requested_.load() || session_abort_flag_.load()) {
            return;
        }
        core::ApprovalV2Claims claims;
        try {
            if (!enrollment.active || enrollment.enrollment_gen == 0 ||
                enrollment.outpost_id.empty() || enrollment.tenant_id.empty()) {
                throw core::Error(core::ErrorCode::ApprovalInvalid, "inactive enrollment");
            }
            if (ctx->expected_outpost_id != enrollment.outpost_id ||
                ctx->expected_enrollment_gen != enrollment.enrollment_gen) {
                throw core::Error(core::ErrorCode::ApprovalWrongAudience, "enrollment mismatch");
            }
            claims = av->verify(f.token, *ctx);
            if (!core::ct_equals(claims.iss, enrollment.trust_bundle.issuer) ||
                !core::ct_equals(claims.tid, enrollment.tenant_id)) {
                throw core::Error(core::ErrorCode::ApprovalWrongAudience, "issuer/tenant mismatch");
            }
            const std::string scope = make_enrollment_scope(enrollment.tenant_id, enrollment.outpost_id);
            const std::string ledger_iss = "approval-v2:" + claims.iss;
            const int64_t keep_until_ms = (claims.exp + core::kApprovalExpiryLeewaySec) * 1000LL;
            if (!replay_ledger_->reserve_for_scope(scope, ledger_iss, enrollment.enrollment_gen,
                                                   claims.jti, keep_until_ms)) {
                res.http_status = 409;
                res.meta = {{"gw_code", "GW-R002"}};
                send_required_control(std::move(res));
                return;
            }
            if (auto deny_code = trust_policy_->authorize_approval(enrollment, claims);
                deny_code.has_value() && !deny_code->empty()) {
                res.http_status = 403;
                res.meta = {{"error_code", *deny_code}};
                send_required_control(std::move(res));
                return;
            }
        } catch (const core::Error& e) {
            std::string code(e.code_str());
            if (code == "GW-R003") {
                res.http_status = 403;
                res.meta = {{"gw_code", "GW-R003"}};
            } else {
                res.http_status = 403;
                res.meta = {{"error_code", code}};
            }
            send_required_control(std::move(res));
            return;
        }

        core::Frame applied = dispatcher_->apply_approval_v2(claims);
        applied.type = core::FrameType::Res;
        if (applied.stream_id == 0) applied.stream_id = res.stream_id;
        if (applied.id.empty()) applied.id = f.id;
        applied.eof = true;
        send_required_control(std::move(applied));
    } catch (...) {
        res.http_status = 500;
        res.meta = {{"error_code", "EPL-INTERNAL-ERROR"}};
        send_required_control(std::move(res));
    }
}

void RelayLinkClient::handle_trust_update(const CloudEnrollment&, const core::Frame& f) {
    core::Frame res;
    res.type = core::FrameType::Res;
    res.stream_id = next_op_stream_id_.fetch_add(2);
    res.id = f.id;
    res.eof = true;

    std::lock_guard<std::mutex> tulk(trust_update_mu_);
    try {
        core::TrustBundle cur;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            cur = current_bundle_;
        }
        core::TrustBundle next =
            bundle_verifier_->verify_rotation(f.bundle_jwt, cur, clock_->now_s());

        // Construct replacement verifiers BEFORE persisting so disk + memory swap atomically!
        auto new_av = std::make_shared<core::AssertionVerifier>(next, bundle_verifier_, clock_);
        auto new_apv = std::make_shared<core::ApprovalV2Verifier>(next, bundle_verifier_, clock_);

        if (stop_requested_.load() || session_abort_flag_.load()) {
            return;
        }
        try {
            enrollment_store_->update_trust_bundle_atomic(next);
        } catch (...) {
            // Abort session on persistence failure so reconnect reloads consistent state.
            session_abort_flag_.store(true);
            abort_active_session();
            throw;
        }

        uint64_t new_ver = next.bundle_version;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            assertion_verifier_.swap(new_av);
            approval_verifier_.swap(new_apv);
            current_bundle_ = std::move(next);
            bundle_version_ = new_ver;
        }
        res.http_status = 200;
        res.bundle_version = new_ver;
    } catch (const core::Error& e) {
        res.http_status = 403;
        res.meta = {{"error_code", std::string(e.code_str())}};
    } catch (...) {
        res.http_status = 500;
        res.meta = {{"error_code", "EPL-INTERNAL-ERROR"}};
    }
    send_required_control(std::move(res));
}

void RelayLinkClient::handle_goaway(const core::Frame& f) {
    if (f.retry_after_ms > 0) {
        drain_retry_after_ms_.store(f.retry_after_ms);
    }
    begin_drain("peer_goaway", false);
}

void RelayLinkClient::verify_and_dispatch(const CloudEnrollment& enrollment,
                                          std::shared_ptr<StreamState> st,
                                          std::string finalized_body) {
    try {
        if (st->cancelled.load() || st->closed.load() ||
            stop_requested_.load() || session_abort_flag_.load()) {
            return;
        }

        core::Frame full_req = st->req_frame;
        std::shared_ptr<core::AssertionVerifier> av;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            av = assertion_verifier_;
        }
        if (!av) {
            send_error_res(st->stream_id, 503, "EPL-AUTH-INVALID", {}, st);
            return;
        }

        core::AssertionVerifyContext ctx;
        ctx.expected_outpost_id = enrollment.outpost_id;
        ctx.expected_enrollment_gen = enrollment.enrollment_gen;
        ctx.expected_request_id = full_req.id;
        ctx.expected_channel = full_req.channel;
        ctx.expected_res = cfg_.expected_res;

        McpCallMeta mcp_meta;
        std::string body_to_forward = finalized_body;
        if (full_req.channel == "mcp") {
            RelayLinkConfig::McpCallMeta strict_meta;
            if (!parse_strict_mcp_meta(full_req, finalized_body, strict_meta)) {
                send_error_res(st->stream_id, 400, "EPL-MALFORMED-INPUT", {}, st);
                return;
            }
            mcp_meta = strict_meta;
            if (cfg_.mcp_meta_extractor) {
                auto custom = cfg_.mcp_meta_extractor(full_req, strict_meta.canonical_body);
                if (!custom.method.empty()) mcp_meta.method = custom.method;
                if (!custom.tool_name.empty()) mcp_meta.tool_name = custom.tool_name;
                if (custom.resource_uri.has_value()) mcp_meta.resource_uri = custom.resource_uri;
                if (custom.sap_table_arg.has_value()) mcp_meta.sap_table_arg = custom.sap_table_arg;
                mcp_meta.is_write_tool = custom.is_write_tool;
                if (!custom.args_sha256.empty()) mcp_meta.args_sha256 = custom.args_sha256;
                if (!custom.canonical_body.empty()) mcp_meta.canonical_body = custom.canonical_body;
            }
            ctx.expected_args_sha256 = mcp_meta.args_sha256;
            if (!mcp_meta.canonical_body.empty()) body_to_forward = mcp_meta.canonical_body;
        } else {
            std::string err_code = "EPL-AUTH-CHANNEL-MISMATCH";
            int err_status = 400;
            if (!trust_policy_->compute_channel_args_sha256(
                    full_req.channel, finalized_body, ctx.expected_args_sha256, err_code, err_status)) {
                send_error_res(st->stream_id, err_status, err_code, {}, st);
                return;
            }
        }

        // Layer 2 unconditionally enforces cryptographic verification + atomic replay reservation!
        core::AssertionClaims verified_claims;
        try {
            verified_claims = av->verify(full_req.assertion, ctx);
        } catch (const core::Error& e) {
            std::string msg;
            if (e.code() == core::ErrorCode::AuthClockSkew ||
                e.code() == core::ErrorCode::AuthExpired ||
                e.code() == core::ErrorCode::TrustExpired) {
                msg = e.what();
            }
            send_error_res(st->stream_id, 403, e.code_str(), msg, st);
            return;
        }

        // Enforce enrollment-to-bundle issuer/tenant consistency BEFORE replay reservation
        // so custom IEnrollmentStore / non-ERPL adapters inherit this invariant unconditionally.
        if (!enrollment.active || enrollment.enrollment_gen == 0 ||
            enrollment.outpost_id.empty() || enrollment.tenant_id.empty() ||
            enrollment.trust_bundle.issuer.empty()) {
            send_error_res(st->stream_id, 403,
                           core::error_code_string(core::ErrorCode::AuthInvalid), {}, st);
            return;
        }
        if (!core::ct_equals(verified_claims.iss, enrollment.trust_bundle.issuer)) {
            send_error_res(st->stream_id, 403,
                           core::error_code_string(core::ErrorCode::AuthWrongIssuer), {}, st);
            return;
        }
        if (!core::ct_equals(verified_claims.tid, enrollment.tenant_id)) {
            send_error_res(st->stream_id, 403,
                           core::error_code_string(core::ErrorCode::AuthWrongTenant), {}, st);
            return;
        }

        const int64_t keep_until_ms = (verified_claims.exp + core::kAssertionSeenKeepSec) * 1000LL;
        const std::string scope = make_enrollment_scope(enrollment.tenant_id, enrollment.outpost_id);
        if (!replay_ledger_->reserve_for_scope(scope, verified_claims.iss, enrollment.enrollment_gen,
                                               verified_claims.jti, keep_until_ms)) {
            send_error_res(st->stream_id, 403,
                           core::error_code_string(core::ErrorCode::AuthReplay), {}, st);
            return;
        }

        TrustDecision decision = (full_req.channel == "mcp")
                                     ? trust_policy_->authorize_mcp(enrollment, verified_claims, mcp_meta)
                                     : trust_policy_->authorize_channel(full_req.channel, enrollment,
                                                                        verified_claims, body_to_forward);
        if (!decision.allowed) {
            send_error_res(st->stream_id, 403, decision.error_code, decision.error_message, st);
            return;
        }
        decision.is_admin = false;
        if (!body_to_forward.empty()) {
            full_req.payload_b64 = core::b64std_encode(body_to_forward);
        }

        DispatchContext dctx;
        dctx.cloud_exp_s = verified_claims.exp;
        dctx.deadline_ms = full_req.deadline_ms;
        dctx.cancelled = &st->cancelled;
        dctx.verified_res = verified_claims.res;

        auto emit = [this, st, deadline_ms = full_req.deadline_ms](core::Frame out) {
            out.stream_id = st->stream_id;
            if (out.deadline_ms == 0) out.deadline_ms = deadline_ms;
            if (!send_with_flow_control(st, std::move(out))) {
                if (!stop_requested_.load() && !session_abort_flag_.load()) {
                    st->cancelled.store(true);
                }
            }
        };

        if (full_req.channel == "mcp") {
            dispatcher_->dispatch_mcp(st->stream_id, decision, full_req, std::move(emit), dctx);
        } else {
            dispatcher_->dispatch_channel(full_req.channel, st->stream_id, decision, full_req,
                                          std::move(emit), dctx);
        }
    } catch (...) {
        send_error_res(st->stream_id, 500, "EPL-INTERNAL-ERROR", {}, st);
    }
}

}  // namespace datazoo::link::node
