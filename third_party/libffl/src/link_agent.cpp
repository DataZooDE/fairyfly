#include "link_agent.hpp"

#include <spdlog/spdlog.h>

#include <chrono>
#include <iostream>
#include <optional>
#include <random>
#include <sstream>
#include <thread>

#include "approval_summary.hpp"
#include "crypto.hpp"
#include "datazoo/link/core/frame_codec.hpp"
#include "dz_wire.hpp"
#include "http_client.hpp"
#include "jws.hpp"
#include "policy.hpp"
#include "ws_client.hpp"

namespace ffy::link {

using json = nlohmann::json;

struct Agent::Core : std::enable_shared_from_this<Agent::Core> {
    struct LocalTool { bool destructive = false; };
    Core(State s, AgentConfig c) : st_(std::move(s)), cfg_(std::move(c)), ver_(st_.issuer, st_.tenant, st_.gateway_keys) {
        tools_ = cfg_.local ? cfg_.local : http_local_tools(cfg_.local_url, cfg_.local_token);
    }
    void cancel_all() {
        std::lock_guard<std::mutex> l(mu_);
        for (auto& [_, flag] : inflight_) *flag = true;
    }
    json call_local(const std::string& method, const json& params, int timeout_ms, const CallInfo& info = {});
    bool refresh_local();
    ApprovalResult approved(const assertion::Claims& c, const std::string& tool, const json& args, bool enforced, bool without_asking);
    void report_clock_skew(int64_t offset_s);
    Outcome serve(const proto::Frame& req, std::shared_ptr<const std::atomic<bool>> cancel, const std::function<void(const proto::Frame&)>& send);
    std::vector<proto::Frame> trail_frames(const StepRequest& s, StepRecord rec);
    void set_trail_policy(const proto::TrailPolicy& p);
    void set_link_policy(const proto::LinkPolicy& p);
    bool judges_popups() const;
    bool apply_control_frame(const proto::Frame& f, bool* saw_clock_skew = nullptr, bool* saw_non_skew_error = nullptr);
    std::vector<std::string> caps() const;
    void run(const std::atomic<bool>& stop);
    bool session(const std::atomic<bool>& stop);

    State st_;
    AgentConfig cfg_;
    assertion::Verifier ver_;
    std::mutex mu_;
    std::mutex local_mu_;
    std::condition_variable local_cv_;
    int local_busy_ = 0;
    std::map<std::string, LocalTool> local_;
    json local_tools_ = json::array();
    std::shared_ptr<LocalTools> tools_;
    std::map<std::string, int64_t> approved_until_;
    std::map<std::string, std::shared_ptr<std::atomic<bool>>> inflight_;
    std::atomic<int> active_{0};
    std::atomic<int64_t> clock_skew_{0};
    std::atomic<int> expired_in_a_row_{0};
    std::atomic<bool> ready_control_pending_{false};
    std::shared_ptr<WsClient> current_ws_;  // guarded by mu_
    static constexpr int kExpiredAsSkew = 3;
    proto::TrailPolicy trail_;
    std::string session_hash_;
    bool negotiated_bind_ = false;
    bool negotiated_signed_ctl_ = false;
    std::atomic<bool> enforced_{false};
    int told_without_ = -1;
    std::atomic<bool> startup_allowed_{false};
    std::mutex policy_mu_;
    int told_ = -1;
};

Agent::Agent(State s, AgentConfig c) : core_(std::make_shared<Core>(std::move(s), std::move(c))) {}
Agent::~Agent() {
    // Cancel inflight workers immediately; detached workers hold shared_ptr<Core>, so destruction never UAFs.
    core_->cancel_all();
}
void Agent::run(const std::atomic<bool>& stop) { core_->run(stop); }
Agent::Outcome Agent::serve(const proto::Frame& req, std::shared_ptr<const std::atomic<bool>> cancel,
                            const std::function<void(const proto::Frame&)>& send) { return core_->serve(req, std::move(cancel), send); }
bool Agent::handle_control_frame(const proto::Frame& f) { return core_->apply_control_frame(f, nullptr); }
void Agent::set_trail_policy(const proto::TrailPolicy& p) { core_->set_trail_policy(p); }
void Agent::set_link_policy(const proto::LinkPolicy& p) { core_->set_link_policy(p); }
bool Agent::approval_enforced() const { return core_->enforced_.load(); }
bool Agent::sap_startup_allowed() const { return core_->startup_allowed_.load(); }
std::vector<std::string> Agent::caps() const { return core_->caps(); }
bool Agent::judges_popups() const { return core_->judges_popups(); }
bool Agent::refresh_local() { return core_->refresh_local(); }

// ---- local fairyfly ---------------------------------------------------------------------------------------------------

json Agent::Core::call_local(const std::string& method, const json& params, int timeout_ms, const CallInfo& info) {
    {
        std::unique_lock<std::mutex> l(local_mu_);
        if (!local_cv_.wait_for(l, std::chrono::milliseconds(timeout_ms), [&] { return local_busy_ < std::max(1, cfg_.max_local_concurrency); }))
            throw Error("local fairyfly busy: waited " + std::to_string(timeout_ms / 1000) + " s for a free connection");
        local_busy_++;
    }
    struct Slot {
        Core& a;
        ~Slot() {
            { std::lock_guard<std::mutex> l(a.local_mu_); a.local_busy_--; }
            a.local_cv_.notify_one();
        }
    } slot{*this};
    return tools_->rpc(method, params, timeout_ms, info);
}

namespace {
class HttpLocalTools : public LocalTools {
public:
    HttpLocalTools(std::string url, std::string token) : url_(std::move(url)), token_(std::move(token)) {}
    json rpc(const std::string& method, const json& params, int timeout_ms, const CallInfo&) override {
        HttpRequest r;
        r.method = "POST";
        r.url = url_;
        r.headers = {{"Content-Type", "application/json"}, {"Accept", "application/json, text/event-stream"}};
        if (!token_.empty()) r.headers.push_back({"Authorization", "Bearer " + token_});
        r.body = json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", method}, {"params", params}}.dump();
        r.timeout_ms = timeout_ms;
        r.max_body = 7u << 20;
        auto res = http_do(r);
        if (res.status != 200) throw Error("local fairyfly: HTTP " + std::to_string(res.status) + " " + trim(res.body.substr(0, 200)));
        if (res.header("content-type").find("text/event-stream") != std::string::npos) {
            json last;
            std::istringstream is(res.body);
            std::string line;
            while (std::getline(is, line)) {
                if (line.rfind("data:", 0) != 0) continue;
                json j = json::parse(trim(line.substr(5)), nullptr, false);
                if (j.is_object() && (j.contains("result") || j.contains("error"))) last = j;
            }
            if (last.is_null()) throw Error("local fairyfly returned no result");
            return last;
        }
        json j = json::parse(res.body, nullptr, false);
        if (!j.is_object()) throw Error("local fairyfly returned malformed JSON");
        return j;
    }

private:
    std::string url_, token_;
};
}  // namespace

std::shared_ptr<LocalTools> http_local_tools(std::string url, std::string bearer_token) {
    return std::make_shared<HttpLocalTools>(std::move(url), std::move(bearer_token));
}

bool Agent::Core::refresh_local() {
    try {
        json r = call_local("tools/list", json::object(), 15000);
        if (!r.contains("result") || !r["result"].contains("tools") || !r["result"]["tools"].is_array()) return false;
        std::map<std::string, LocalTool> m;
        for (auto& t : r["result"]["tools"]) {
            if (!t.is_object() || !t.contains("name")) continue;
            LocalTool lt;
            lt.destructive = t.contains("annotations") && t["annotations"].value("destructiveHint", false);
            m[t["name"].get<std::string>()] = lt;
        }
        std::lock_guard<std::mutex> l(mu_);
        local_ = std::move(m);
        local_tools_ = r["result"]["tools"];
        return true;
    } catch (const std::exception& e) {
        spdlog::warn("local fairyfly not reachable: {}", e.what());
        return false;
    }
}

// ---- enforcement -------------------------------------------------------------------------------------------------------

// a yes covers that assistant acting for that account, like fairyfly's "don't ask again" (#32)
static std::string remember_key(const assertion::Claims& c) { return c.client + "\n" + c.sub; }

ApprovalResult Agent::Core::approved(const assertion::Claims& c, const std::string& tool, const nlohmann::json& args, bool enforced, bool without_asking) {
    if (!enforced) {  // enforced: every change asks, an earlier yes covers nothing
        std::lock_guard<std::mutex> l(mu_);
        auto i = approved_until_.find(remember_key(c));
        if (i != approved_until_.end() && now_unix() < i->second) return {true, approval_reason::kRemembered};
    }
    ApprovalPrompt p;
    p.client_id = c.client.empty() ? "unknown client" : c.client;
    p.client = p.client_id.substr(0, 24);  // for display only; a remembered yes is keyed by client_id
    p.user = c.sub;
    p.tool = tool;
    p.summary = approval::summarize(tool, args).value_or(tool);  // serve() refused what does not fit
    p.steps = approval::steps(tool, args);
    p.window_s = cfg_.approve_window_s;
    p.answer_s = cfg_.approval_answer_s;
    p.enforced = enforced;
    p.changes_without_asking = without_asking && !enforced;
    p.text = "An AI assistant (" + p.client + ") acting for " + c.sub + " wants to change data in your SAP session:\n\n" + p.summary + "\n\n" +
             (cfg_.approve_window_s >= 60 && !enforced ? "Allow SAP changes for the next " + std::to_string(cfg_.approve_window_s / 60) + " minutes?" : std::string("Allow this change?")) +
             "\n\n(No answer within " + std::to_string(p.answer_s) + " s: the change is not made.)";
    return normalize(cfg_.approver->decide(p));  // the window opens in serve(), once the call will run
}

namespace {
// The refusal for a decision that is not a yes, in words the assistant can pass on (ApprovalResult::reason).
std::pair<std::string, std::string> refusal(const std::string& reason, int answer_s) {
    if (reason == approval_reason::kExpired)
        return {"APPROVAL_EXPIRED", "Nobody approved the change at the desktop within " + std::to_string(answer_s) +
                                        " s; nothing was changed in SAP. Ask the person at the desktop to watch for the fairyfly approval, then try again."};
    if (reason == approval_reason::kUnattended)  // only while enforced
        return {"APPROVAL_REQUIRED", "Your administrator requires an approval at the desktop for every change, and this desktop runs unattended "
                                     "(nobody is asked there); nothing was changed in SAP."};
    if (reason == approval_reason::kNotAsked)  // only while enforced: fairyfly runs read-only, nobody could be asked
        return {"DESKTOP_READ_ONLY", "fairyfly on this desktop runs read-only, so it cannot make changes and nobody was asked; nothing was changed "
                                     "in SAP. Your administrator requires an approval at the desktop for every change: ask the person at the "
                                     "desktop to restart fairyfly without --read-only, then try again."};
    if (reason == approval_reason::kStanding || reason == approval_reason::kRemembered)  // only while enforced
        return {"APPROVAL_REQUIRED", "Your administrator requires an approval at the desktop for every change, and this one was not asked; "
                                     "nothing was changed in SAP. Ask the person at the desktop to approve it when fairyfly asks, then try again."};
    if (reason == approval_reason::kLocked)
        return {"APPROVAL_LOCKED", "The desktop is locked or nobody is signed in, so nobody could approve the change; nothing was changed in SAP. "
                                   "Ask the person to unlock the desktop, then try again."};
    return {"APPROVAL_DENIED", "The person at the desktop denied the change; nothing was changed in SAP. Do not retry it without asking them."};
}
}  // namespace

void Agent::Core::report_clock_skew(int64_t offset_s) {
    if (clock_skew_.exchange(offset_s) == offset_s) return;
    if (offset_s == 0) spdlog::info("desktop clock agrees with the gateway again");
    if (cfg_.on_clock_skew) {
        try { cfg_.on_clock_skew(offset_s); } catch (const std::exception& e) { spdlog::warn("on_clock_skew failed: {}", e.what()); }
    }
}

static proto::Frame fail(const std::string& id, const std::string& code, const std::string& msg) {
    proto::Frame f;
    f.t = proto::TRes; f.id = id; f.error = proto::Error{code, msg};
    return f;
}

Agent::Outcome Agent::Core::serve(const proto::Frame& req, std::shared_ptr<const std::atomic<bool>> cancel, const std::function<void(const proto::Frame&)>& send) {
    std::string verdict = approval_reason::kNone;  // what the person decided, in every reply (kCapApproval)
    auto fail = [&verdict](const std::string& id, const std::string& code, const std::string& msg) {
        Outcome o{link::fail(id, code, msg), {}};
        o.res.approval = verdict;
        return o;
    };
    const json& rpc = req.rpc;
    std::string tool;
    json args = json::object();
    const bool valid_tools_call = rpc.is_object() && rpc.contains("method") && rpc["method"].is_string() &&
                                  rpc["method"].get<std::string>() == "tools/call" &&
                                  rpc.contains("params") && rpc["params"].is_object() &&
                                  rpc["params"].contains("name") && rpc["params"]["name"].is_string();
    if (valid_tools_call) {
        tool = rpc["params"]["name"];
        if (rpc["params"].contains("arguments") && rpc["params"]["arguments"].is_object()) args = rpc["params"]["arguments"];
    }
    assertion::ExpectedBinding binding;
    {
        std::lock_guard<std::mutex> l(mu_);
        binding.session = session_hash_;
        // Never allow unsigned ready.caps to downgrade tool/args/session binding checks on an updated desktop.
        binding.require_tool_binding = cfg_.require_assertion_binding || negotiated_bind_ || !session_hash_.empty();
        binding.require_session_binding = !session_hash_.empty();
    }
    if (valid_tools_call) {
        binding.tool = tool;
        binding.args_sha256 = jws::args_sha256(args);
    }
    assertion::Claims c;
    // Every rejection is logged with its reason (never the token) and named to the caller: a bare "rejected" left the
    // person guessing (live 2026-10-27: the desktop clock was 346 s behind).
    try {
        c = ver_.verify(req.assertion, st_.device_id, req.id, binding);
    } catch (const assertion::ClockSkew& e) {  // iat beyond the tolerance in the future: only a clock behind explains it
        spdlog::warn("assertion rejected ({}): {}", req.id, e.what());
        expired_in_a_row_ = 0;
        report_clock_skew(e.offset_s);
        return fail(req.id, "ASSERTION_CLOCK_SKEW", assertion::clock_skew_message(e.offset_s));
    } catch (const assertion::Expired& e) {
        // late delivery or a clock ahead: neutral once; the tray hears of it only when it keeps happening
        spdlog::warn("assertion rejected ({}): {}", req.id, e.what());
        if (++expired_in_a_row_ >= kExpiredAsSkew) report_clock_skew(e.offset_s);
        return fail(req.id, "ASSERTION_EXPIRED", assertion::expired_message(e.late_s));
    } catch (const Error& e) {
        spdlog::warn("assertion rejected ({}): {}", req.id, e.what());
        std::string why = e.what();
        if (why.rfind("assertion: ", 0) == 0) why = why.substr(11);
        if (why == "missing tool binding" || why == "missing args_sha256 binding" || why == "missing session binding")
            return fail(req.id, "GATEWAY_UPDATE_REQUIRED",
                        "the gateway did not include required security binding claims (" + why + "); update the gateway and try again");
        return fail(req.id, "ASSERTION_REJECTED", "the desktop rejected the gateway's authorization (" + why + ")");
    }
    expired_in_a_row_ = 0;
    report_clock_skew(0);
    // Fail closed if ready/control frames were skipped for clock skew until a reconnect applies them cleanly.
    if (ready_control_pending_.load())
        return fail(req.id, "SERVER_BUSY", "desktop is reconnecting to apply its policy; retry");
    if (!valid_tools_call)
        return fail(req.id, "BAD_REQUEST", "only tools/call is served over the link");
    auto deny = [&](const std::string& code, const std::string& msg) {
        spdlog::info("denied on desktop: tool={} user={} code={}", tool, c.sub, code);
        return fail(req.id, code, msg);
    };
    const auto& g = c.grants;
    if (!policy::tool_allowed(g.tools, tool)) return deny("POLICY_DENIED", "tool not granted");

    LocalTool lt;
    bool known = false, have_fill = false;
    auto lookup = [&] {
        std::lock_guard<std::mutex> l(mu_);
        auto i = local_.find(tool);
        known = i != local_.end();
        if (known) lt = i->second;
        have_fill = local_.count("gui_element_fill") > 0;
    };
    lookup();
    if (!known) {
        if (!refresh_local()) return fail(req.id, "LOCAL_UNAVAILABLE", "fairyfly is not reachable on this desktop");
        lookup();
        if (!known) return deny("UNKNOWN_TOOL", "tool not offered by local fairyfly");
    }
    // the steps of a batch, transactions, the command field, screenshots: the same check as on the gateway
    const auto checked = policy::check_call(g, tool, args);
    if (!checked.ok()) return deny(checked.code, checked.message);
    // The read-only promise: a read-only grant must not run against a write-mode fairyfly.
    if (have_fill && !g.allow_write && !cfg_.allow_local_write_mode && !tools_->per_call_read_only())
        return deny("LOCAL_WRITE_MODE", "local fairyfly runs in write mode (its default since 2026.12.08) but the policy grants read-only; restart fairyfly with --read-only (or FAIRYFLY_READ_ONLY=1)");
    // a fill, or a step fairyfly's read-only guard refuses (it runs with the guard on under a read-only grant); a step
    // refused only because it may answer a popup runs where that guard judges the popup itself (kCapPopupGuard)
    if (!g.allow_write && policy::needs_write_grant(checked, judges_popups())) return deny("WRITE_DENIED", "write tools are not granted");
    // a transaction list binds the screen only where fairyfly applies it per call (the gateway checks the same caps)
    if (!cfg_.local_enforces_tcodes && policy::needs_desktop_tcodes(g, tool, checked))
        return deny("TCODE_UNSUPPORTED", "your transactions are restricted, and the fairyfly on this desktop cannot enforce that; update fairyfly");
    // A change: a batch when any step's tool is a change in the local catalog (an unknown one counts as a change), a
    // step fills, or fairyfly's read-only guard would refuse a step; never because of gui_batch's own annotation. The
    // guard's id and label rules may only make read-only grants stricter: with a write grant fairyfly does not run it.
    bool step_changes = false;
    if (policy::is_batch(tool)) {
        std::lock_guard<std::mutex> l(mu_);
        for (auto& t : checked.tools)
            if (auto i = local_.find(t); i == local_.end() || i->second.destructive) step_changes = true;
    }
    // A single call: its annotation, a fill, or what the guard would refuse - the same rule as for a batch step. So
    // gui_popup_close (annotated as no change in fairyfly's catalog) asks only for a key that confirms the popup
    // (Enter: "Really delete? Yes"), never for F12 / Shift+F3 / F3, which cancel it (policy::read_only_refuses).
    const bool change = checked.writes || checked.read_only_refused || (policy::is_batch(tool) ? step_changes : lt.destructive);
    ApprovalResult r;
    bool asked = false;
    auto late = [&] { return cancel && cancel->load(); };  // the gateway stopped waiting (its approval deadline)
    auto late_yes = [&] {  // a late yes runs nothing
        verdict = approval_reason::kExpired;
        return deny("APPROVAL_EXPIRED", "The change was approved at the desktop only after the gateway stopped waiting; nothing was changed in SAP. Try again.");
    };
    // The administrator enforces a question for every change (approval model v2): signed into this call by the gateway
    // (grants.approval "always", the setting it decided the call under), or pushed since (LinkPolicy). The stricter wins,
    // so a switch on while the call is in flight never lets it run unasked here.
    const bool enforced = g.approval == "always" || enforced_.load();
    if (g.allow_write && change) {
        // The person at this desktop decides every change, whatever grants.approval says: the desktop is the second
        // factor and does not trust the gateway to skip it ("none" of an older gateway or a self-hosted policy file,
        // "phone" / "phone_or_desktop" from before 2026-10-24, anything unknown: all asked like "device"). The tray
        // answers "standing" at once while its "Allow changes in SAP" is on and approval is not enforced.
        if (!approval::summarize(tool, args))
            return deny("BATCH_TOO_LONG_TO_APPROVE", "this call is too long to show at the desktop for approval; split it into several smaller calls");
        r = approved(c, tool, args, enforced, g.approval == "auto");
        verdict = r.reason;
        // enforced: only the person's answer to this question runs it, never the desktop's own setting or an earlier yes
        if (r.approved && enforced && r.reason != approval_reason::kApproved) r.approved = false;
        if (!r.approved) {
            auto [code, msg] = refusal(r.reason, cfg_.approval_answer_s);
            return deny(code, msg);
        }
        asked = true;
        if (late()) return late_yes();
    }
    if (send && req.approval == "await") {  // the gateway holds this call to its approval deadline until it hears this
        proto::Frame ev;
        ev.t = proto::TEvt; ev.id = req.id; ev.kind = "approval"; ev.approval = verdict;
        send(ev);
        if (asked && late()) return late_yes();  // its cancel crossed the evt: the gateway may already have answered
    }
    if (asked && r.reason == approval_reason::kApproved && cfg_.approve_window_s > 0 && !enforced) {  // only a yes for a call that runs
        std::lock_guard<std::mutex> l(mu_);
        approved_until_[remember_key(c)] = now_unix() + cfg_.approve_window_s;
    }

    int64_t budget = req.deadline_ms > 0 ? std::min<int64_t>(req.deadline_ms + 1000, 130000) : 125000;
    try {
        CallInfo info{st_.tenant, c.sub, c.client, req.id, g.allow_write, g.tcodes, cancel};
        info.sap_startup_granted = g.allow_sap_startup;
        // audit trail: only while the notice is up (policy on) and when this call asks for it
        bool record = false;
        StepRequest sr;
        std::string withheld;
        if (cfg_.recorder) {
            bool blur_policy = true;
            std::string mode_policy = "every";
            {
                std::lock_guard<std::mutex> l(mu_);
                record = trail_.on;
                blur_policy = trail_.blur;
                mode_policy = trail_.mode;
            }
            if (record) {
                sr.request_id = req.id; sr.tool = tool; sr.args = args; sr.info = info;
                // Derive mandatory screenshot capture strictly from the authenticated signed trail policy mode
                // so unsigned req.trail can neither suppress screenshots (shots=false) nor escalate them under "changes".
                sr.shots = (mode_policy == "every") || (mode_policy == "changes" && change);
                // either says blur: blur (a policy change racing a call errs on the private side)
                sr.blur = blur_policy || !req.trail.contains("blur") || !req.trail["blur"].is_boolean() || req.trail["blur"].get<bool>();
                if (sr.shots && sr.blur && !cfg_.recorder->can_blur()) {
                    sr.shots = false;
                    withheld = "blur_unsupported";
                }
                std::shared_ptr<Core> self = shared_from_this();
                sr.local = [self, info](const std::string& t, const json& a) { return self->call_local("tools/call", {{"name", t}, {"arguments", a}}, 15000, info); };
                try { cfg_.recorder->before(sr); } catch (const std::exception& e) { spdlog::warn("trail: before {} failed: {}", tool, e.what()); }
            }
        }
        json out = call_local("tools/call", {{"name", tool}, {"arguments", args}}, int(budget), info);
        spdlog::info("served: tool={} user={} client={}", tool, c.sub, c.client);
        Outcome o;
        if (record) {
            StepRecord rec;
            try {
                rec = cfg_.recorder->after(sr, out.contains("result") ? out["result"] : json::object());
            } catch (const std::exception& e) {
                spdlog::warn("trail: after {} failed: {}", tool, e.what());
            }
            if (rec.withheld.empty()) rec.withheld = withheld;
            o.trail = trail_frames(sr, std::move(rec));
        }
        // field changes reported by local fairyfly are for the audit trail only, never for the assistant
        if (out.contains("result") && out["result"].is_object() && out["result"].contains("_meta") && out["result"]["_meta"].is_object()) {
            out["result"]["_meta"].erase("fairyfly/changes");
            out["result"]["_meta"].erase("fairyfly/screen");
            if (out["result"]["_meta"].empty()) out["result"].erase("_meta");
        }
        o.res.t = proto::TRes; o.res.id = req.id; o.res.rpc = std::move(out); o.res.approval = verdict;
        return o;
    } catch (const std::exception& e) {
        spdlog::warn("local call failed: tool={} err={}", tool, e.what());
        return fail(req.id, "LOCAL_ERROR", e.what());
    }
}

// ---- audit trail ----------------------------------------------------------------------------------------------------

namespace {
std::string clip(const std::string& s, size_t n) {
    if (s.size() <= n) return s;
    size_t k = n;
    while (k > 0 && (static_cast<unsigned char>(s[k]) & 0xC0) == 0x80) k--;  // not inside a UTF-8 sequence
    return s.substr(0, k);
}
bool image_ok(const std::string& mime, const std::string& b) {
    if (mime == "image/png") return b.size() > 8 && b.compare(0, 8, std::string("\x89PNG\r\n\x1a\n", 8)) == 0;
    if (mime == "image/webp") return b.size() > 12 && b.compare(0, 4, "RIFF") == 0 && b.compare(8, 4, "WEBP") == 0;
    return false;
}
}  // namespace

std::vector<proto::Frame> Agent::Core::trail_frames(const StepRequest& s, StepRecord rec) {
    json changes = json::array();
    for (auto& c : rec.changes) {
        if (changes.size() >= proto::kStepMaxChanges) break;
        // never a password; no bank data while blurring is on (the same rule as for the screenshots)
        bool mask = proto::password_field(c.field, c.label) || (s.blur && proto::bank_field(c.field, c.label));
        changes.push_back({{"field", clip(c.field, proto::kStepMaxText)}, {"label", clip(c.label, proto::kStepMaxText)},
                           {"old", mask ? std::string(proto::kMasked) : clip(c.old_value, proto::kStepMaxText)},
                           {"new", mask ? std::string(proto::kMasked) : clip(c.new_value, proto::kStepMaxText)}});
    }
    std::vector<Screenshot> shots;
    std::string withheld = rec.withheld;
    if (s.shots)
        for (auto& sh : rec.shots) {
            bool dup = false;
            for (auto& x : shots) dup = dup || x.kind == sh.kind;
            if ((sh.kind != "before" && sh.kind != "after") || dup || !image_ok(sh.mime, sh.bytes)) {
                if (withheld.empty()) withheld = "bad_type";
                continue;
            }
            if (sh.bytes.size() > proto::kShotMaxBytes) {
                withheld = "too_large";
                continue;
            }
            shots.push_back(std::move(sh));
        }
    json meta = json::array();
    for (auto& sh : shots) meta.push_back({{"kind", sh.kind}, {"mime", sh.mime}, {"bytes", sh.bytes.size()}, {"sha256", hex_encode(sha256(sh.bytes))}});
    proto::Frame st;
    st.t = proto::TStep; st.id = s.request_id;
    st.step = {{"v", 1}, {"description", clip(rec.description, 300)}, {"changes", changes}, {"blurred", std::max(0, rec.blurred)}, {"shots", meta}, {"withheld", withheld}};
    // step record v2: the screens before and after, when the desktop knows them (bounded; dropped if absurd)
    if (rec.screen.is_object() && rec.screen.dump().size() <= 4096) {
        st.step["screen"] = rec.screen;
        st.step["v"] = 2;
    }
    while (st.dump().size() > proto::kStepMaxBytes && !st.step["changes"].empty()) {  // drop changes from the end
        st.step["changes"].erase(st.step["changes"].size() - 1);
        st.step["truncated"] = true;
    }
    std::vector<proto::Frame> out{st};
    for (auto& sh : shots)
        for (size_t off = 0, seq = 0; off < sh.bytes.size(); off += proto::kShotChunkBytes, seq++) {
            proto::Frame f;
            f.t = proto::TShot; f.id = s.request_id; f.kind = sh.kind; f.seq = int(seq);
            f.data = b64std_encode(std::string_view(sh.bytes).substr(off, proto::kShotChunkBytes));
            f.last = off + proto::kShotChunkBytes >= sh.bytes.size();
            out.push_back(std::move(f));
        }
    return out;
}

void Agent::Core::set_trail_policy(const proto::TrailPolicy& p) {
    {
        std::lock_guard<std::mutex> l(mu_);
        if (p.to_json() == trail_.to_json()) return;
        trail_ = p;
    }
    if (p.on) spdlog::warn("audit trail ON: your administrator records the steps assistants take on this desktop{}", p.mode == "every" ? ", with screenshots" : "");
    else spdlog::info("audit trail off");
    if (cfg_.recorder) cfg_.recorder->policy(p);
}

void Agent::Core::set_link_policy(const proto::LinkPolicy& p) {
    std::lock_guard<std::mutex> l(policy_mu_);
    enforced_ = p.approval_enforced;
    startup_allowed_ = p.allow_sap_startup;
    if (cfg_.approver && told_without_ != int(p.changes_without_asking)) {
        told_without_ = int(p.changes_without_asking);
        try { cfg_.approver->changes_without_asking(p.changes_without_asking); } catch (const std::exception& e) { spdlog::warn("approver: {}", e.what()); }
    }
    if (told_ == int(p.approval_enforced)) return;
    told_ = int(p.approval_enforced);
    if (p.approval_enforced) spdlog::warn("approval is required by your administrator: every change asks at this desktop");
    else spdlog::info("approval: the user decides at this desktop");
    if (cfg_.approver) {
        try { cfg_.approver->approval_enforced(p.approval_enforced); } catch (const std::exception& e) { spdlog::warn("approver: {}", e.what()); }
    }
}

// The local guard judges popups only where it surely runs: fairyfly's in-process dispatcher, which turns read-only on
// for each call of a read-only grant (per_call_read_only), never fairyfly over loopback HTTP in whatever mode it was
// started (crew F1)
bool Agent::Core::judges_popups() const {
    return cfg_.local_judges_popups && !cfg_.allow_local_write_mode && tools_ && tools_->per_call_read_only();
}

bool Agent::Core::apply_control_frame(const proto::Frame& f, bool* saw_clock_skew, bool* saw_non_skew_error) {
    if (saw_clock_skew) *saw_clock_skew = false;
    if (saw_non_skew_error) *saw_non_skew_error = false;
    std::string sess;
    bool req_signed = cfg_.require_signed_control;
    bool req_sess = false;
    {
        std::lock_guard<std::mutex> l(mu_);
        sess = session_hash_;
        req_signed = req_signed || negotiated_signed_ctl_ || !session_hash_.empty();
        req_sess = !session_hash_.empty();
    }
    auto apply_one = [&](const char* type, const json& raw_body, const std::string& sig, auto apply_fn) -> bool {
        if (raw_body.is_null() && sig.empty()) return false;
        if (!req_signed && sig.empty()) {
            apply_fn(raw_body);
            return true;
        }
        try {
            json verified = ver_.verify_control(sig, type, st_.device_id, sess, req_sess);
            apply_fn(verified);
            return true;
        } catch (const assertion::ClockSkew& e) {
            if (saw_clock_skew) *saw_clock_skew = true;
            spdlog::warn("control frame {} rejected: {}", type, e.what());
            report_clock_skew(e.offset_s);
            return false;
        } catch (const Error& e) {
            if (saw_non_skew_error) *saw_non_skew_error = true;
            spdlog::warn("control frame {} rejected: {}", type, e.what());
            return false;
        }
    };
    if (f.t == proto::TTrail) {
        return apply_one("trail", f.trail, f.trail_sig, [&](const json& j) { set_trail_policy(proto::TrailPolicy::from_json(j)); });
    }
    if (f.t == proto::TPolicy) {
        return apply_one("policy", f.policy, f.policy_sig, [&](const json& j) { set_link_policy(proto::LinkPolicy::from_json(j)); });
    }
    if (f.t == proto::TReady) {
        const bool has_t = !f.trail.is_null() || !f.trail_sig.empty();
        const bool has_p = !f.policy.is_null() || !f.policy_sig.empty();
        // Evaluate BOTH fields unconditionally so a ClockSkew on one never masks a hard signature failure on the other.
        bool ok_t = true;
        if (has_t) ok_t = apply_one("trail", f.trail, f.trail_sig, [&](const json& j) { set_trail_policy(proto::TrailPolicy::from_json(j)); });
        bool ok_p = true;
        if (has_p) ok_p = apply_one("policy", f.policy, f.policy_sig, [&](const json& j) { set_link_policy(proto::LinkPolicy::from_json(j)); });
        return ok_t && ok_p;
    }
    return false;
}

std::vector<std::string> Agent::Core::caps() const {
    std::vector<std::string> c;
    if (cfg_.recorder) {
        c.push_back(proto::kCapTrail);
        if (cfg_.recorder->can_blur()) c.push_back(proto::kCapTrailBlur);
    }
    if (cfg_.local_enforces_tcodes) c.push_back(proto::kCapTcodes);
    if (cfg_.local_honours_cancel) c.push_back(proto::kCapCancel);
    if (judges_popups()) c.push_back(proto::kCapPopupGuard);
    c.push_back(proto::kCapApproval);
    c.push_back(proto::kCapApprovalPolicy);
    c.push_back(proto::kCapAssertionBind);
    c.push_back(proto::kCapSignedControl);
    return c;
}

namespace {
class McpRecorder : public Recorder {
public:
    void policy(const proto::TrailPolicy& p) override {
        if (p.on)
            std::cerr << "\n*** fairyfly: your administrator turned on the audit trail for this desktop. Every step an AI assistant takes here is "
                         "recorded" << (p.mode == "every" ? ", with screenshots of the SAP screen" : ", with screenshots of steps that change SAP")
                      << " (kept " << p.retention_days << " days). ***\n" << std::flush;
        else
            std::cerr << "\n*** fairyfly: the audit trail for this desktop is off. ***\n" << std::flush;
    }
    bool can_blur() const override { return false; }
    void before(const StepRequest& s) override {
        if (!s.shots) return;
        auto shot = capture(s, "before");
        std::lock_guard<std::mutex> l(mu_);
        if (pending_.size() > 64) pending_.clear();  // a step whose after() never came
        if (shot) pending_[s.request_id] = std::move(*shot);
    }
    StepRecord after(const StepRequest& s, const json& result) override {
        StepRecord r;
        r.description = s.tool;
        for (auto k : {"code", "id"})
            if (s.args.contains(k) && s.args[k].is_string()) r.description += " " + s.args[k].get<std::string>();
        if (result.is_object() && result.contains("_meta") && result["_meta"].is_object() && result["_meta"].contains("fairyfly/changes") &&
            result["_meta"]["fairyfly/changes"].is_array())
            for (auto& c : result["_meta"]["fairyfly/changes"])
                if (c.is_object())
                    r.changes.push_back({c.value("field", ""), c.value("label", ""), c.value("old", ""), c.value("new", "")});
        // step record v2: the screens before and after, as fairyfly reports them
        if (result.is_object() && result.contains("_meta") && result["_meta"].is_object() && result["_meta"].contains("fairyfly/screen") &&
            result["_meta"]["fairyfly/screen"].is_object())
            r.screen = result["_meta"]["fairyfly/screen"];
        if (!s.shots) return r;
        {
            std::lock_guard<std::mutex> l(mu_);
            if (auto i = pending_.find(s.request_id); i != pending_.end()) {
                r.shots.push_back(std::move(i->second));
                pending_.erase(i);
            }
        }
        if (auto a = capture(s, "after")) r.shots.push_back(std::move(*a));
        return r;
    }

private:
    static std::optional<Screenshot> capture(const StepRequest& s, const char* kind) {
        try {
            json r = s.local("gui_screen_capture", json::object());
            if (!r.contains("result") || !r["result"].contains("content") || !r["result"]["content"].is_array()) return std::nullopt;
            for (auto& c : r["result"]["content"])
                if (c.is_object() && c.value("type", "") == "image" && c.contains("data") && c["data"].is_string())
                    return Screenshot{kind, c.value("mimeType", "image/png"), b64std_decode(c["data"].get<std::string>())};
        } catch (const std::exception& e) {
            spdlog::warn("trail: screenshot failed: {}", e.what());
        }
        return std::nullopt;
    }
    std::mutex mu_;
    std::map<std::string, Screenshot> pending_;
};
}  // namespace

std::shared_ptr<Recorder> mcp_recorder() { return std::make_shared<McpRecorder>(); }

// ---- connection loop ----------------------------------------------------------------------------------------------------

void Agent::Core::run(const std::atomic<bool>& stop) {
    int backoff_ms = 1000;
    std::mt19937_64 rng{std::random_device{}()};
    while (!stop) {
        int64_t started = now_ms();
        bool had_ready = false;
        std::string err;
        try {
            had_ready = session(stop);
        } catch (const std::exception& e) {
            err = e.what();
        }
        if (stop) return;
        if (now_ms() - started > 60000) backoff_ms = 1000;
        int wait = int(std::uniform_int_distribution<int>(0, backoff_ms)(rng));
        spdlog::warn("link down{}, reconnecting in {} ms", err.empty() ? "" : " (" + err + ")", wait);
        for (int waited = 0; waited < wait && !stop; waited += 100) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (backoff_ms < 60000) backoff_ms *= 2;
        (void)had_ready;
    }
}

bool Agent::Core::session(const std::atomic<bool>& stop) {
    std::shared_ptr<WsClient> ws = WsClient::connect(st_.link_url, cfg_.subprotocol, 15000);
    const bool dz_mode = (ws->subprotocol() == datazoo::link::core::kSubprotocol);
    auto dz_streams = std::make_shared<dz_wire::StreamIdMap>();
    dz_wire::Reassembler dz_reasm(dz_wire::Role::Desktop);
    auto send_frame = [ws, dz_mode, dz_streams](const proto::Frame& f) -> bool {
        if (!dz_mode) return ws->send_text(f.dump());
        try {
            auto encoded = dz_wire::encode_wire(f, *dz_streams);
            if (encoded.empty()) return false;
            for (const auto& w : encoded) {
                if (!ws->send_text(w)) return false;
            }
            return true;
        } catch (const std::exception& e) {
            spdlog::warn("datazoo-link encode failed ({}): {}", f.t, e.what());
            return false;
        }
    };
    auto decode_frame = [&](const std::string& raw, bool* proto_err) -> std::optional<proto::Frame> {
        if (proto_err) *proto_err = false;
        if (!dz_mode) return proto::Frame::parse(raw);
        return dz_wire::decode_wire(raw, *dz_streams, dz_reasm, proto_err);
    };
    std::atomic<int64_t> last_rx{now_ms()};
    std::atomic<bool> ready{false}, done{false};
    const int64_t t0 = now_ms();

    // watcher: handshake deadline, 20 s app-level pings, 60 s silence detection, stop request
    std::thread watcher([&] {
        int64_t next_ping = now_ms() + 20000;
        while (!done) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            if (stop || (!ready && now_ms() - t0 > 15000) || now_ms() - last_rx > 60000) { ws->abort(); return; }
            if (ready && now_ms() >= next_ping) {
                proto::Frame p;
                p.t = proto::TPing;
                send_frame(p);
                next_ping = now_ms() + 20000;
            }
        }
    });
    struct Join { std::atomic<bool>& d; std::thread& t; ~Join() { d = true; if (t.joinable()) t.join(); } } join{done, watcher};

    proto::Frame hello;
    hello.t = proto::THello; hello.device_id = st_.device_id; hello.tenant = st_.tenant; hello.proto = proto::kVersion; hello.agent_version = cfg_.version; hello.nonce_c = rand_hex(16);
    hello.caps = caps();
    if (!send_frame(hello)) return false;
    auto m = ws->read(64 * 1024);
    auto ch = m ? decode_frame(*m, nullptr) : std::nullopt;
    if (!ch || ch->t != proto::TChallenge) throw Error("handshake: no challenge");
    last_rx = now_ms();
    proto::Frame pf;
    pf.t = proto::TProof;
    pf.sig = b64url_encode(es256_sign(st_.key, proto::proof_input(ch->nonce_g, hello.nonce_c, st_.tenant, st_.device_id)));
    send_frame(pf);
    m = ws->read(64 * 1024);
    auto rd = m ? decode_frame(*m, nullptr) : std::nullopt;
    if (!rd || rd->t != proto::TReady) throw Error("handshake: not ready (device revoked or unknown?)");
    last_rx = now_ms();
    ready = true;
    {
        std::lock_guard<std::mutex> l(mu_);
        current_ws_ = ws;
        session_hash_ = proto::session_hash(ch->nonce_g, hello.nonce_c, st_.tenant, st_.device_id);
        negotiated_bind_ = std::find(rd->caps.begin(), rd->caps.end(), proto::kCapAssertionBind) != rd->caps.end();
        negotiated_signed_ctl_ = std::find(rd->caps.begin(), rd->caps.end(), proto::kCapSignedControl) != rd->caps.end();
    }
    struct ClearSession {
        Core& a;
        std::shared_ptr<WsClient> ws;
        ~ClearSession() {
            std::string old_sid;
            {
                std::lock_guard<std::mutex> l(a.mu_);
                if (a.current_ws_ == ws) a.current_ws_.reset();
                old_sid = std::move(a.session_hash_);
                a.session_hash_.clear();
                a.negotiated_bind_ = false;
                a.negotiated_signed_ctl_ = false;
                for (auto& [_, flag] : a.inflight_) *flag = true;
            }
            a.ready_control_pending_ = false;
            a.ver_.clear_session_control(old_sid);
        }
    } clear_session{*this, ws};
    spdlog::info("link up: device={} gateway={}", st_.device_id, st_.link_url);
    if (!rd->trail.is_null() || !rd->trail_sig.empty() || !rd->policy.is_null() || !rd->policy_sig.empty()) {
        bool saw_skew = false;
        bool saw_non_skew = false;
        if (!apply_control_frame(*rd, &saw_skew, &saw_non_skew)) {
            if (saw_non_skew) {
                spdlog::warn("handshake: ready control frame failed verification (fail-closed)");
                throw Error("handshake: ready control frame signature verification failed");
            }
            if (saw_skew) {
                ready_control_pending_ = true;
                spdlog::warn("handshake: ready control frame skipped due to desktop clock skew; will reconnect after clock recovery");
            }
        }
    }

    if (refresh_local() && cfg_.publish_catalog) {
        proto::Frame cf;
        cf.t = proto::TCatalog;
        { std::lock_guard<std::mutex> l(mu_); cf.tools = local_tools_; }
        if (!send_frame(cf)) spdlog::warn("failed to publish tool catalog ({} tools)", cf.tools.is_array() ? cf.tools.size() : 0);
    }

    while (auto msg = ws->read(8u << 20)) {
        last_rx = now_ms();
        bool proto_err = false;
        auto f = decode_frame(*msg, &proto_err);
        if (!f) {
            if (dz_mode && proto_err) {
                spdlog::warn("datazoo-link: closing session on invalid frame");
                ws->abort();
                break;
            }
            continue;
        }
        if (f->t == proto::TReq) {
            if (active_ >= 32) {
                send_frame(fail(f->id, "SERVER_BUSY", "desktop agent is busy"));
                if (dz_mode) dz_streams->erase_req(f->id);
                continue;
            }
            auto cancelled = std::make_shared<std::atomic<bool>>(false);
            bool inserted = false;
            {
                std::lock_guard<std::mutex> l(mu_);
                inserted = inflight_.emplace(f->id, cancelled).second;
            }
            if (!inserted) {
                send_frame(fail(f->id, "SERVER_BUSY", "duplicate active request id"));
                continue;
            }
            active_++;
            // Capture shared_ptr<Core>, shared_ptr<WsClient>, and shared_ptr<StreamIdMap> by value so detached workers never UAF.
            std::shared_ptr<Core> self = shared_from_this();
            std::thread([self, f = *f, cancelled, w = ws, dz_mode, dz_streams] {
                struct Cleanup {
                    std::shared_ptr<Core> a;
                    std::string id;
                    std::shared_ptr<std::atomic<bool>> tok;
                    ~Cleanup() {
                        {
                            std::lock_guard<std::mutex> l(a->mu_);
                            auto it = a->inflight_.find(id);
                            if (it != a->inflight_.end() && it->second == tok) a->inflight_.erase(it);
                        }
                        a->active_--;
                    }
                } cleanup{self, f.id, cancelled};
                auto send_w = [w, dz_mode, dz_streams](const proto::Frame& out) -> bool {
                    if (!dz_mode) return w->send_text(out.dump());
                    try {
                        auto encoded = dz_wire::encode_wire(out, *dz_streams);
                        if (encoded.empty()) return false;
                        for (const auto& raw : encoded) {
                            if (!w->send_text(raw)) return false;
                        }
                        return true;
                    } catch (const std::exception& e) {
                        spdlog::warn("datazoo-link encode failed ({}): {}", out.t, e.what());
                        return false;
                    }
                };
                try {
                    Outcome o = self->serve(f, cancelled, send_w);
                    // also after a cancel: a gateway that waits for it learns which steps ran; others ignore the late reply
                    send_w(o.res);
                    for (auto& t : o.trail) send_w(t);  // the record follows the answer
                    if (dz_mode) dz_streams->erase_req(f.id);
                    // After replying SERVER_BUSY on a recovered clock, close to reconnect and fetch pending controls.
                    if (self->ready_control_pending_.load() && self->clock_skew_.load() == 0) {
                        spdlog::info("reconnecting link to apply pending ready control frames after clock recovery");
                        w->close();
                    }
                } catch (const std::exception& e) {
                    spdlog::warn("request handler failed ({}): {}", f.id, e.what());
                    send_w(fail(f.id, "LOCAL_ERROR", "desktop failed to process request"));
                    if (dz_mode) dz_streams->erase_req(f.id);
                } catch (...) {
                    spdlog::warn("request handler failed ({}): unknown error", f.id);
                    send_w(fail(f.id, "LOCAL_ERROR", "desktop failed to process request"));
                    if (dz_mode) dz_streams->erase_req(f.id);
                }
            }).detach();
        } else if (f->t == proto::TCancel) {
            bool found = false;
            {
                std::lock_guard<std::mutex> l(mu_);
                if (auto i = inflight_.find(f->id); i != inflight_.end()) {
                    *i->second = true;
                    found = true;
                }
            }
            if (dz_mode) {
                proto::Frame ack;
                ack.t = dz_wire::kTypeCancelAck;
                ack.id = f->id;
                ack.kind = found ? "cancelled" : "already_done";
                send_frame(ack);
            }
        } else if (f->t == proto::TPing) {
            proto::Frame pong;
            pong.t = proto::TPong;
            send_frame(pong);
        } else if (f->t == proto::TTrail || f->t == proto::TPolicy) {
            bool saw_skew = false;
            apply_control_frame(*f, &saw_skew, nullptr);
            if (saw_skew) ready_control_pending_ = true;
        } else if (f->t == proto::TGoaway) {
            spdlog::info("gateway asked to reconnect ({})", f->kind);
            ws->close();
            break;
        }
    }
    // Cancel all inflight calls BEFORE waiting so cooperative workers unwind immediately on disconnect.
    cancel_all();
    // let in-flight requests finish writing before exiting the session
    for (int i = 0; i < 200 && active_ > 0; i++) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    return true;
}

}  // namespace ffy::link
