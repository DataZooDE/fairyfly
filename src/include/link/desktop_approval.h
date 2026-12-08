#pragma once
// The approval of a cloud change at this desktop (decision 2026-10-24: there is no phone approval; the second factor
// for cloud operations is the desktop where SAP GUI runs). libffl's link agent asks Approver::approve_change before it
// runs a change; the Broker decides: a notification (Approve / Deny / Details), the approval window on Details or when
// no notification can be shown, a deny when nobody answers in time, when the screen is locked or there is no
// interactive session. Several questions are asked one after another, never together. Approval model v2
// (2026-10-25): the link tray's "Allow changes in SAP" (Standing) is the standing approval - on, changes run without
// asking; off, every change asks and a yes approves that change only. Nothing chosen at this desktop: the
// organisation's choice at sign-up ("changes without asking", its approval "auto") decides (the link runs libffl's agent with
// approve_window_s 0). The window's "Don't ask again" approves the change and turns the switch on. An organisation
// that enforces asking turns the switch and the checkbox off. Portable: the Windows UI is
// src/link/desktop_approval_win32.cpp.
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include <map>

#include "approver.hpp"  // libffl

namespace fairyfly::link::approval {

enum class Answer { None, Approve, Deny, Details };

/// The SAP session the change would run in (empty fields: not known, e.g. no session attached yet).
struct SapContext {
    std::string system, client, transaction, user;
};

/// One question as the UI shows it.
struct Request {
    uint64_t id = 0;
    std::string nonce;  ///< part of the notification's answers: an answer has to name the question it was shown with
    std::string client;     ///< the assistant's name ("Claude"; client_name)
    std::string client_id;  ///< what the gateway names it, all of it ("https://claude.ai/oauth/claude-code-..."), shown in the window
    std::string user, tool, summary;
    std::vector<std::string> steps;
    bool offer_standing = true;  ///< the window offers "Don't ask again" (false: the organisation enforces asking)
    SapContext sap;
    std::chrono::steady_clock::time_point deadline;   ///< no answer by then: denied
    std::chrono::system_clock::time_point expires_at;  ///< the same instant on the wall clock (shown)
};

/// The person's side: a notification and the approval window.
class Ui {
public:
    virtual ~Ui() = default;
    /// Shows the notification (Approve / Deny / Details; its answers come back through Broker::answer). False when
    /// this desktop cannot show one: the window opens instead.
    virtual bool notify(const Request& r) = 0;
    /// Removes the notification (answered, expired); also from the notification centre.
    virtual void withdraw(const Request& r) = 0;
    /// The approval window. Blocks until the person answers (Approve or Deny; Esc and closing it are Deny) or until
    /// `stop` returns true (Answer::None; it is asked a few times a second). `remember`: "Don't ask again" was
    /// ticked (unticked by default; offered only with offer_standing).
    virtual Answer ask(const Request& r, const std::function<bool()>& stop, bool& remember) = 0;
};

/// "Allow changes in SAP" in the link tray: the standing approval at this desktop. On: changes run without asking.
/// Off: every change asks. Whose choice (owner decision 2026-12-08): the person's own, saved for the user through
/// load/save ("1" on, "0" off; the tray settings in HKCU), always wins; nothing saved: the organisation's choice at
/// sign-up, "changes without asking" (its approval "auto"): per call from the signed grant
/// (ApprovalPrompt::changes_without_asking, on_for), for the tray from the pushed link policy
/// (Approver::changes_without_asking, set_organisation_default). An older gateway sends neither: every change asks.
/// The saved value is read again for every decision (a console link and the tray share it); without load/save it lives
/// in memory. While the organisation enforces asking ("always") it counts as off and cannot be turned on; the saved
/// choice is kept for when the organisation lets the person decide again. Local read-only is decided by the Broker
/// (Desk::can_change). Thread-safe.
class Standing {
public:
    using Load = std::function<std::optional<std::string>()>;
    using Save = std::function<bool(const std::string&)>;
    explicit Standing(Load load = {}, Save save = {});

    bool on() const;        ///< changes run without asking, as the tray shows it (organisation's pushed choice)
    /// For one call: the person's choice, else the organisation's choice signed into the call. Off while enforced.
    bool on_for(bool changes_without_asking) const;
    bool saved() const;     ///< the effective choice, also while enforced (own choice, else the organisation's)
    std::optional<bool> own_choice() const;  ///< the person's explicit choice; nullopt: the organisation decides
    bool organisation_default() const;       ///< the organisation's "changes without asking", as last pushed
    bool enforced() const;  ///< the organisation: "Always ask at the desktop"
    /// The tray's switch and the window's "Don't ask again": an explicit choice. False when it is enforced (turning
    /// on) or the choice could not be saved; nothing changes then.
    bool set(bool on);
    void set_enforced(bool enforced);
    /// libffl's Approver::changes_without_asking (the link policy pushed on connect and on change).
    void set_organisation_default(bool changes_without_asking);

private:
    std::optional<bool> read() const;  ///< the saved choice (load_ every time), under mu_

    Load load_;
    Save save_;
    mutable std::mutex mu_;
    std::optional<bool> saved_;   ///< without load_: the choice in memory (nothing chosen yet)
    bool enforced_ = false;
    bool organisation_ = false;   ///< the organisation's "changes without asking"; false until a gateway says so
};

/// Screen labels of filled fields, by the field name the summary shows ("ctxtDATABROWSE-TABLENAME" -> "Table Name").
using FieldLabels = std::map<std::string, std::string>;

struct Desk {
    /// True while a person can answer: an interactive, active and unlocked session.
    std::function<bool()> can_ask;
    /// The SAP session the change would run in.
    std::function<SapContext()> sap;
    /// The screen labels of the fields a change fills (names as fill_field_names gives them); a field without one is
    /// left out. Null or failing: the summary names the fields by their names.
    std::function<FieldLabels(const std::vector<std::string>&)> field_labels;
    /// "Allow changes in SAP"; null: every change asks.
    std::shared_ptr<Standing> standing;
    /// False when fairyfly here refuses every change anyway (--read-only, FAIRYFLY_READ_ONLY): nobody is asked, the
    /// change goes on to fairyfly, which refuses it with its own message. Null: changes can run.
    std::function<bool()> can_change;
};

struct Options {
    /// How long a question waits for an answer, also in the queue, at most: the prompt's answer_s (45 s, so the
    /// answer reaches the assistant before its MCP client gives up) applies when it is shorter.
    std::chrono::milliseconds answer_within{std::chrono::seconds(45)};
    /// How often a waiting question checks for expiry and a locked screen.
    std::chrono::milliseconds poll{std::chrono::milliseconds(250)};
};

/// The answer to an approval and why (for the log).
struct Decision {
    bool approved = false;
    /// approved | standing ("Allow changes in SAP", nobody asked) | not_asked (fairyfly refuses it anyway) | denied |
    /// expired | expired_in_queue | locked
    std::string reason;
};

/// "approve:<id>:<nonce>" (deny, details) as a notification's answer; nullopt when it is none.
struct ParsedAnswer {
    Answer answer = Answer::None;
    uint64_t id = 0;
    std::string nonce;
};
std::optional<ParsedAnswer> parse_answer(const std::string& text);
std::string answer_text(Answer a, const Request& r);

/// The assistant as people know it: "Claude" for "https://claude.ai/oauth/", "ChatGPT" for chatgpt.com, the host of
/// another URL, a plain name as it is; "an AI assistant" when the gateway names none.
std::string client_name(const std::string& client_id);

/// A step as a person reads it: the standard toolbar's buttons and the keys get their names ("click Save
/// (wnd[0]/tbar[0]/btn[11])", "press Save (Ctrl+S)" for "press 11"); everything else stays as libffl's summary says it.
/// Filled fields are named by their screen label from `labels`, else by their name without the type prefix, never by
/// the element id: "fill fields ctxtDATABROWSE-TABLENAME, then press enter" -> "fill Table Name, then press Enter",
/// several "fill 3 fields (Order Type, Sales Organization, VBAK-VTWEG)". A rewrite that would make the text longer than
/// libffl's summary limit keeps the step as it is.
/// Labels are cleaned (control and bidi/format characters removed, white space collapsed, at most 40 bytes); two
/// fields with the same label, and every labelled field when `with_names` (the approval window's steps), also show
/// their name: "Table Name (DATABROWSE-TABLENAME)".
std::string readable_step(const std::string& step, const FieldLabels& labels = {}, bool with_names = false);

/// The fields a summary or step fills ("fill fields A, B" and "fill field <id>": the id's last part, after its window,
/// "wnd[1]/ctxtWERKS"), in order.
std::vector<std::string> fill_field_names(const std::string& summary);

/// How the desktop finds a filled field on the screen: GuiContainer.FindByName(name, type) from the name in the
/// summary ("ctxtVBAK-AUART" -> {"VBAK-AUART", "GuiCTextField"}, "wnd[1]/ctxtWERKS" -> window 1); type empty for a
/// name without a known prefix.
struct FieldLookup {
    std::string name, type;
    int window = -1;  ///< wnd[N] of the field, -1: not known (the active window)
    bool operator==(const FieldLookup&) const = default;
};
FieldLookup field_lookup(const std::string& field);

/// True while any Broker of this process waits for the person's answer (a change waits for approval). The MCP
/// dispatcher never restarts a hung SAP GUI then (issue #155).
bool any_pending() noexcept;
/// The named event (per logon session) a process holds while it asks the person: any_pending() of another fairyfly
/// process sees it, so the MCP server never restarts SAP GUI under the link tray's approval window.
inline constexpr const wchar_t* kPendingEventName = L"Local\\fairyfly.desktop-approval-pending";
/// Held while this process asks the person something at the desktop outside a Broker (the startup windows of
/// include/startup_assistant.h): any_pending() is true meanwhile, so SAP GUI is never restarted under the window.
class AskingScope {
public:
    AskingScope();
    ~AskingScope();
    AskingScope(const AskingScope&) = delete;
    AskingScope& operator=(const AskingScope&) = delete;

private:
    std::shared_ptr<void> held_;
};

class Broker {
public:
    Broker(std::shared_ptr<Ui> ui, Desk desk, Options options = {});

    /// Asks the person; blocks until decided. True only for an explicit yes.
    Decision decide(const ffy::link::ApprovalPrompt& prompt);
    /// A notification's answer (any thread). Ignored unless it names the question being asked, with its nonce.
    void answer(uint64_t id, const std::string& nonce, Answer a);
    /// Any thread: the text of a notification's button (parse_answer).
    void answer_text(const std::string& text);
    /// The organisation's setting as the gateway pushes it (libffl Approver::approval_enforced, the link's connection
    /// thread): "Always ask at the desktop" turns "Allow changes in SAP" off until it lets the person decide again.
    void approval_enforced(bool enforced);
    /// The organisation's "changes without asking" as the gateway pushes it (libffl Approver::changes_without_asking).
    void changes_without_asking(bool on);

private:
    Request build(const ffy::link::ApprovalPrompt& p, uint64_t id) const;
    /// The whole client id (prompt.client is cut to 24 characters for display); an agent from before client_id: its client.
    static const std::string& client_id(const ffy::link::ApprovalPrompt& p) { return p.client_id.empty() ? p.client : p.client_id; }

    std::shared_ptr<Ui> ui_;
    Desk desk_;
    Options options_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<uint64_t> queue_;
    uint64_t next_id_ = 0;
    // the question being asked: its answer from the notification
    uint64_t asking_ = 0;
    std::string asking_nonce_;
    Answer noticed_ = Answer::None;
};

/// The desktop's own proof that a cloud change was approved here. libffl asks the approver for every change (since
/// gateway #131; it skipped it for a grant with approval "none" before); the desktop is the second factor and checks
/// that itself too (Codex review). A yes (also "standing") leaves a
/// permit for exactly that call - tool and libffl's summary - on the thread that asked (libffl's serve(), which then
/// calls fairyfly on the same thread); the call takes it, once, within 30 s. A call with the write grant and no permit
/// runs read-only (MainThreadTools::set_write_permit).
void grant_permit(const ffy::link::ApprovalPrompt& prompt);
bool take_permit(const std::string& tool, const nlohmann::json& args);

/// libffl's Approver over a Broker: decide asks the broker and returns its Decision with the reason the gateway
/// audits (approved | standing | denied | expired | locked; expired_in_queue is reported as expired) and
/// approval_enforced tells the broker;
/// approve_change is its yes/no; approve(text) (an agent without the structured question) asks it with the text as
/// the only step.
std::shared_ptr<ffy::link::Approver> make_approver(std::shared_ptr<Broker> broker);

}  // namespace fairyfly::link::approval
