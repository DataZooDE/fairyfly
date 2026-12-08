// The approval of a cloud change at this desktop: the decision logic (see the header). The Windows notification and
// window are src/link/desktop_approval_win32.cpp.
#include "include/link/desktop_approval.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <cctype>
#include <random>

#include "approval_summary.hpp"  // libffl
#include "include/vkey.h"

namespace fairyfly::link::approval {

namespace {

const char* verb(Answer a) {
    switch (a) {
        case Answer::Approve: return "approve";
        case Answer::Deny: return "deny";
        case Answer::Details: return "details";
        default: return "";
    }
}

std::string random_nonce() {
    std::random_device rd;
    std::uniform_int_distribution<uint64_t> dist;
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (int i = 0; i < 2; i++) {
        uint64_t v = dist(rd);
        for (int k = 0; k < 16; k++, v >>= 4) out += hex[v & 0xF];
    }
    return out;
}

// "press <key>" as people know the key; nullopt: not a key fairyfly knows
std::optional<std::string> key_name(const std::string& key) {
    const auto v = sap::parse_vkey(key);
    if (!v) return std::nullopt;
    switch (*v) {
        case 0: return "Enter";
        case 3: return "Back (F3)";
        case 8: return "Execute (F8)";
        case 11: return "Save (Ctrl+S)";
        case 12: return "Cancel (F12)";
        case 15: return "Exit (Shift+F3)";
        case 80: return "First Page";
        case 81: return "Page Up";
        case 82: return "Page Down";
        case 83: return "Last Page";
    }
    static const char* mods[] = {"", "Shift+", "Ctrl+", "Ctrl+Shift+"};
    if (*v >= 1 && *v <= 48) return std::string(mods[(*v - 1) / 12]) + "F" + std::to_string((*v - 1) % 12 + 1);
    return "VKey " + std::to_string(*v);
}

// SAP GUI scripting's id prefixes of the fields a fill sets, longest first
struct Prefix {
    const char* prefix;
    const char* type;
};
constexpr Prefix kFieldPrefixes[] = {{"ctxt", "GuiCTextField"}, {"txt", "GuiTextField"},  {"pwd", "GuiPasswordField"},
                                     {"cmb", "GuiComboBox"},    {"chk", "GuiCheckBox"},   {"rad", "GuiRadioButton"}};

// at most `max` bytes, cut at a character boundary, "..." when cut
std::string cut(std::string s, std::size_t max) {
    if (s.size() <= max) return s;
    std::size_t at = max - 3;
    while (at > 0 && (static_cast<unsigned char>(s[at]) & 0xC0) == 0x80) --at;
    return s.substr(0, at) + "...";
}

// a label read from SAP as one plain line: control characters (also CR, LF, tab) become spaces, Unicode format
// characters that reorder or hide text (U+200B-U+200F, U+202A-U+202E, U+2060-U+2069, U+FEFF) are removed, white space
// is collapsed, a trailing ':' dropped; then cut to 40 bytes at a character boundary
std::string clean_label(const std::string& raw) {
    std::string s;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const auto b = [&](std::size_t k) { return i + k < raw.size() ? static_cast<unsigned char>(raw[i + k]) : 0u; };
        const unsigned c = b(0);
        if (c < 0x20 || c == 0x7F) { s += ' '; continue; }
        if (c == 0xC2 && b(1) == 0xA0) { s += ' '; ++i; continue; }  // no-break space
        if (c == 0xE2 && b(1) == 0x80 && ((b(2) >= 0x8B && b(2) <= 0x8F) || (b(2) >= 0xAA && b(2) <= 0xAE))) { i += 2; continue; }
        if (c == 0xE2 && b(1) == 0x81 && b(2) >= 0xA0 && b(2) <= 0xA9) { i += 2; continue; }
        if (c == 0xEF && b(1) == 0xBB && b(2) == 0xBF) { i += 2; continue; }
        s += raw[i];
    }
    std::string out;
    for (char ch : s) {
        if (ch == ' ' && (out.empty() || out.back() == ' ')) continue;
        out += ch;
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == ':')) out.pop_back();
    return cut(out, 40);
}

// the label of a field (its window's key first, then its bare name), cleaned; "" without one
std::string label_of(const std::string& field, const FieldLabels& labels) {
    auto it = labels.find(field);
    if (it == labels.end()) {
        const auto slash = field.find('/');
        if (slash != std::string::npos) it = labels.find(field.substr(slash + 1));
    }
    return it == labels.end() ? std::string() : clean_label(it->second);
}

// the fields of one fill as people read them: the label, else the name without the type prefix; the name is added in
// brackets when `with_names` (the approval window) or when another field of the fill has the same label
std::vector<std::string> field_texts(const std::vector<std::string>& fields, const FieldLabels& labels, bool with_names) {
    std::vector<std::string> shown_labels, out;
    for (const auto& f : fields) shown_labels.push_back(label_of(f, labels));
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const std::string name = field_lookup(fields[i]).name;
        const std::string& label = shown_labels[i];
        if (label.empty()) { out.push_back(name); continue; }
        const bool twice = std::count(shown_labels.begin(), shown_labels.end(), label) > 1;
        out.push_back(with_names || twice ? label + " (" + name + ")" : label);
    }
    return out;
}

// "fill fields A, B, then press K" / "fill field <id>" from `at` (the 'f' of "fill") up to the step's end (';' or the
// end of the text): the field names (of an id its last part), what follows them (", then press K") and where it ends;
// nullopt when `at` starts neither form
struct Fill {
    std::vector<std::string> names;
    std::string rest;
    std::size_t end = 0;
};
std::optional<Fill> parse_fill(const std::string& s, std::size_t at) {
    static const std::string many = "fill fields ", one = "fill field ";
    if (at > 0 && s[at - 1] != ' ') return std::nullopt;
    Fill fill;
    fill.end = s.find(';', at);
    if (fill.end == std::string::npos) fill.end = s.size();
    if (s.compare(at, many.size(), many) == 0) {
        for (std::size_t from = at + many.size(); from < fill.end;) {
            std::size_t comma = s.find(", ", from);
            if (comma == std::string::npos || comma > fill.end) comma = fill.end;
            const std::string item = s.substr(from, comma - from);
            if (item.rfind("then ", 0) == 0) {
                fill.rest = ", " + s.substr(from, fill.end - from);
                break;
            }
            if (!item.empty()) fill.names.push_back(item);
            from = comma == fill.end ? fill.end : comma + 2;
        }
    } else if (s.compare(at, one.size(), one) == 0) {
        std::string id = s.substr(at + one.size(), fill.end - at - one.size());
        std::string window;  // "wnd[1]/": the label is looked up in the field's own window
        if (id.rfind("wnd[", 0) == 0) {
            const auto close = id.find("]/");
            if (close != std::string::npos && close > 4 && id.find_first_not_of("0123456789", 4) == close) window = id.substr(0, close + 2);
        }
        if (const auto slash = id.find_last_of('/'); slash != std::string::npos && slash + 1 < id.size()) id = id.substr(slash + 1);
        if (!id.empty()) fill.names.push_back(window + id);
    } else {
        return std::nullopt;
    }
    if (fill.names.empty()) return std::nullopt;
    return fill;
}

}  // namespace

FieldLookup field_lookup(const std::string& key) {
    std::string field = key;
    int window = -1;
    if (field.rfind("wnd[", 0) == 0) {
        const auto close = field.find("]/");
        if (close != std::string::npos && close > 4 && close <= 6 && field.find_first_not_of("0123456789", 4) == close) {
            window = std::stoi(field.substr(4, close - 4));
            field = field.substr(close + 2);
        }
    }
    for (const auto& p : kFieldPrefixes) {
        const std::string prefix = p.prefix;
        if (field.size() > prefix.size() && field.compare(0, prefix.size(), prefix) == 0) return {field.substr(prefix.size()), p.type, window};
    }
    return {field, "", window};
}

std::vector<std::string> fill_field_names(const std::string& summary) {
    std::vector<std::string> names;
    for (std::size_t at = summary.find("fill field"); at != std::string::npos; at = summary.find("fill field", at + 1))
        if (auto fill = parse_fill(summary, at)) names.insert(names.end(), fill->names.begin(), fill->names.end());
    return names;
}

std::string client_name(const std::string& client_id) {
    std::string id = client_id;
    while (!id.empty() && (id.back() == ' ' || id.back() == '/')) id.pop_back();
    if (id.empty() || id == "unknown client") return "an AI assistant";
    std::string lower;
    for (char c : id) lower += char(std::tolower(static_cast<unsigned char>(c)));
    // known assistants, by the host or the name they report
    struct Known {
        const char* part;
        const char* name;
    };
    static const Known known[] = {{"claude-code", "Claude Code"}, {"claude code", "Claude Code"}, {"claude desktop", "Claude Desktop"},
                                  {"claude.ai", "Claude"},        {"anthropic.com", "Claude"},    {"chatgpt.com", "ChatGPT"},
                                  {"openai.com", "ChatGPT"},      {"copilot", "Microsoft Copilot"}, {"gemini.google", "Gemini"}};
    for (const auto& k : known)
        if (lower.find(k.part) != std::string::npos) return k.name;
    const auto scheme = lower.find("://");
    if (scheme == std::string::npos) return id;  // a plain name
    std::string host = id.substr(scheme + 3);
    host = host.substr(0, host.find_first_of("/:?#"));
    if (host.rfind("www.", 0) == 0) host = host.substr(4);
    return host.empty() ? id : host;
}

std::string readable_step(const std::string& step, const FieldLabels& labels, bool with_names) {
    // SAP GUI's standard toolbar (tbar[0]) is the same on every screen
    static const std::pair<const char*, const char*> buttons[] = {{"tbar[0]/btn[0]", "Enter"}, {"tbar[0]/btn[3]", "Back"},
                                                                  {"tbar[0]/btn[11]", "Save"}, {"tbar[0]/btn[12]", "Cancel"},
                                                                  {"tbar[0]/btn[15]", "Exit"}};
    std::string out = step;
    // filled fields by their label or name, never the element id
    {
        std::string named;
        std::size_t done = 0;
        for (std::size_t at = out.find("fill field"); at != std::string::npos; at = out.find("fill field", at + 1)) {
            const auto fill = parse_fill(out, at);
            if (!fill) continue;
            const auto texts = field_texts(fill->names, labels, with_names);
            std::string text = "fill ";
            if (texts.size() == 1) {
                text += texts[0];
            } else {
                text += std::to_string(texts.size()) + " fields (";
                for (std::size_t i = 0; i < texts.size(); ++i) text += (i ? ", " : "") + texts[i];
                text += ")";
            }
            named += out.substr(done, at - done) + text + fill->rest;
            done = fill->end;
            at = fill->end - 1;
        }
        named += out.substr(done);
        if (named.size() <= ffy::approval::kMaxSummary || named.size() <= out.size()) out = std::move(named);
    }
    for (const auto& [id, name] : buttons) {
        const std::string suffix = std::string(id);
        for (size_t at = out.find(suffix); at != std::string::npos; at = out.find(suffix, at + 1)) {
            const size_t end = at + suffix.size();
            if (end < out.size() && out[end] != ' ' && out[end] != ',' && out[end] != ';') continue;  // btn[11] only, not btn[110]
            // the whole element id: back to the start of the word
            size_t begin = out.rfind(' ', at);
            begin = begin == std::string::npos ? 0 : begin + 1;
            const std::string element = out.substr(begin, end - begin);
            const std::string named = std::string(name) + " (" + element + ")";
            out.replace(begin, end - begin, named);
            at = begin + named.size() - 1;
        }
    }
    // keys: "press 11" (gui_key_send), ", then press f8" (a fill's then_key); up to the next ',' or ';'
    static const std::string press = "press ";
    for (size_t at = out.find(press); at != std::string::npos; at = out.find(press, at + 1)) {
        if (at > 0 && out[at - 1] != ' ') continue;
        const size_t from = at + press.size();
        size_t end = out.find_first_of(",;", from);
        if (end == std::string::npos) end = out.size();
        if (const auto name = key_name(out.substr(from, end - from))) {
            out.replace(from, end - from, *name);
            at = from + name->size() - 1;
        }
    }
    return out;
}

Standing::Standing(Load load, Save save) : load_(std::move(load)), save_(std::move(save)) {}

std::optional<bool> Standing::read() const {
    if (!load_) return saved_;
    // read every time: a console link and the tray are separate processes on the same switch. "1" and "0" are the
    // person's own choice; nothing saved: the organisation decides (owner decision 2026-12-08). A value that cannot be
    // read counts as off (asks: fails closed).
    try {
        const auto value = load_();
        if (!value) return std::nullopt;
        return *value == "1";
    } catch (const std::exception& e) {
        spdlog::warn("approval: \"Allow changes in SAP\" could not be read: {}", e.what());
        return false;
    }
}

bool Standing::on() const {
    std::lock_guard<std::mutex> l(mu_);
    return !enforced_ && read().value_or(organisation_);
}

bool Standing::on_for(bool changes_without_asking) const {
    std::lock_guard<std::mutex> l(mu_);
    return !enforced_ && read().value_or(changes_without_asking);
}

bool Standing::saved() const {
    std::lock_guard<std::mutex> l(mu_);
    return read().value_or(organisation_);
}

std::optional<bool> Standing::own_choice() const {
    std::lock_guard<std::mutex> l(mu_);
    return read();
}

bool Standing::organisation_default() const {
    std::lock_guard<std::mutex> l(mu_);
    return organisation_;
}

void Standing::set_organisation_default(bool changes_without_asking) {
    std::lock_guard<std::mutex> l(mu_);
    organisation_ = changes_without_asking;
}

bool Standing::enforced() const {
    std::lock_guard<std::mutex> l(mu_);
    return enforced_;
}

bool Standing::set(bool on) {
    std::lock_guard<std::mutex> l(mu_);
    if (on && enforced_) return false;
    if (save_ && !save_(on ? "1" : "0")) return false;
    saved_ = on;
    return true;
}

void Standing::set_enforced(bool enforced) {
    std::lock_guard<std::mutex> l(mu_);
    enforced_ = enforced;
}

std::string answer_text(Answer a, const Request& r) { return std::string(verb(a)) + ":" + std::to_string(r.id) + ":" + r.nonce; }

std::optional<ParsedAnswer> parse_answer(const std::string& text) {
    const auto c1 = text.find(':');
    if (c1 == std::string::npos) return std::nullopt;
    const auto c2 = text.find(':', c1 + 1);
    if (c2 == std::string::npos) return std::nullopt;
    ParsedAnswer p;
    const std::string v = text.substr(0, c1), id = text.substr(c1 + 1, c2 - c1 - 1);
    p.nonce = text.substr(c2 + 1);
    if (v == "approve") p.answer = Answer::Approve;
    else if (v == "deny") p.answer = Answer::Deny;
    else if (v == "details") p.answer = Answer::Details;
    else return std::nullopt;
    if (id.empty() || id.size() > 19 || id.find_first_not_of("0123456789") != std::string::npos || p.nonce.empty()) return std::nullopt;
    p.id = std::stoull(id);
    return p;
}

Broker::Broker(std::shared_ptr<Ui> ui, Desk desk, Options options) : ui_(std::move(ui)), desk_(std::move(desk)), options_(options) {}

Request Broker::build(const ffy::link::ApprovalPrompt& p, uint64_t id) const {
    Request r;
    r.id = id;
    r.nonce = random_nonce();
    r.client = client_name(p.client);
    r.client_id = client_id(p);
    r.user = p.user;
    r.tool = p.tool;
    FieldLabels labels;
    if (desk_.field_labels) {
        auto names = fill_field_names(p.summary);
        for (const auto& s : p.steps)
            for (auto& n : fill_field_names(s))
                if (std::find(names.begin(), names.end(), n) == names.end()) names.push_back(std::move(n));
        if (!names.empty()) {
            try {
                labels = desk_.field_labels(names);
            } catch (const std::exception& e) {
                spdlog::warn("approval: the labels of the filled fields could not be read: {}", e.what());
            }
        }
    }
    // the notification's summary by label; the window's steps also name the field ("Table Name (DATABROWSE-TABLENAME)")
    r.summary = readable_step(p.summary.empty() ? p.text : p.summary, labels);
    for (const auto& s : p.steps) r.steps.push_back(readable_step(s, labels, true));
    if (r.steps.empty()) r.steps.push_back(r.summary);
    r.offer_standing = desk_.standing && !desk_.standing->enforced() && !p.enforced;
    if (desk_.sap) {
        try {
            r.sap = desk_.sap();
        } catch (const std::exception& e) {
            spdlog::warn("approval: the SAP session could not be read: {}", e.what());
        }
    }
    return r;
}

namespace {
std::atomic<int> g_deciding{0};   // questions being decided by any Broker of this process (issue #155)
#ifdef _WIN32
std::mutex g_pending_mu;
HANDLE g_pending_event = nullptr;   // held while this process asks: other fairyfly processes see it by name
#endif
struct Deciding {
    Deciding() {
        if (++g_deciding == 1) {
#ifdef _WIN32
            std::lock_guard<std::mutex> lock(g_pending_mu);
            if (!g_pending_event) g_pending_event = CreateEventW(nullptr, TRUE, FALSE, kPendingEventName);
#endif
        }
    }
    ~Deciding() {
        if (--g_deciding == 0) {
#ifdef _WIN32
            std::lock_guard<std::mutex> lock(g_pending_mu);
            if (g_deciding.load() == 0 && g_pending_event) {
                CloseHandle(g_pending_event);
                g_pending_event = nullptr;
            }
#endif
        }
    }
};
}  // namespace

AskingScope::AskingScope() : held_(std::make_shared<Deciding>()) {}
AskingScope::~AskingScope() = default;

bool any_pending() noexcept {
    if (g_deciding.load() > 0) return true;
#ifdef _WIN32
    // another process (the link tray) asking right now keeps the named event alive
    if (HANDLE other = OpenEventW(SYNCHRONIZE, FALSE, kPendingEventName)) {
        CloseHandle(other);
        return true;
    }
#endif
    return false;
}

Decision Broker::decide(const ffy::link::ApprovalPrompt& prompt) {
    const Deciding deciding;
    using clock = std::chrono::steady_clock;
    auto within = options_.answer_within;
    if (prompt.answer_s > 0) within = std::min(within, std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::seconds(prompt.answer_s)));
    const auto deadline = clock::now() + within;
    const auto can_ask = [this] { return !desk_.can_ask || desk_.can_ask(); };
    const std::string what = prompt.summary.empty() ? prompt.tool : prompt.summary;
    // nobody is asked for a change fairyfly refuses anyway, or one the standing approval covers (also while the screen
    // is locked: the person turned it on for when they are away) unless the administrator requires asking it: libffl
    // says so for this call (signed "always", or pushed) and refuses "standing" then
    if (desk_.can_change && !desk_.can_change()) {
        spdlog::info("approval: not asked, fairyfly here runs read-only and refuses the change ({} {})", prompt.client, what);
        return {true, "not_asked"};
    }
    // "Allow changes in SAP": the person's own choice, else the organisation's choice signed into this call
    if (!prompt.enforced && desk_.standing && desk_.standing->on_for(prompt.changes_without_asking)) {
        spdlog::info("approval: standing (\"Allow changes in SAP\" is on) for {} by {}: {}", client_name(prompt.client), prompt.user, what);
        return {true, "standing"};
    }
    uint64_t id = 0;
    // one question at a time, in the order they came; waiting counts against the question's own time
    {
        std::unique_lock<std::mutex> l(mu_);
        id = ++next_id_;
        queue_.push_back(id);
        if (!cv_.wait_until(l, deadline, [&] { return queue_.front() == id; })) {
            queue_.erase(std::find(queue_.begin(), queue_.end(), id));
            cv_.notify_all();
            spdlog::info("approval {}: denied, expired while another approval was open ({} {})", id, prompt.client, prompt.tool);
            return {false, "expired_in_queue"};
        }
    }
    struct Done {
        Broker& b;
        ~Done() {
            std::lock_guard<std::mutex> l(b.mu_);
            b.queue_.pop_front();
            b.asking_ = 0;
            b.asking_nonce_.clear();
            b.noticed_ = Answer::None;
            b.cv_.notify_all();
        }
    } done{*this};

    if (!can_ask()) {
        spdlog::info("approval {}: denied, the screen is locked or there is no interactive session ({} {})", id, prompt.client, prompt.tool);
        return {false, "locked"};
    }
    Request r = build(prompt, id);
    r.deadline = deadline;
    r.expires_at = std::chrono::system_clock::now() + std::chrono::duration_cast<std::chrono::system_clock::duration>(deadline - clock::now());
    {
        std::lock_guard<std::mutex> l(mu_);
        asking_ = id;
        asking_nonce_ = r.nonce;
        noticed_ = Answer::None;
    }
    const bool noticed = ui_->notify(r);
    bool window = !noticed;
    Decision d{false, "expired"};
    while (true) {
        if (window) {
            // the administrator may have enforced asking since the notification was shown
            if (r.offer_standing && desk_.standing->enforced()) r.offer_standing = false;
            bool remember = false;
            const Answer a = ui_->ask(
                r,
                [&] {
                    std::lock_guard<std::mutex> l(mu_);
                    return clock::now() >= deadline || noticed_ == Answer::Approve || noticed_ == Answer::Deny || !can_ask();
                },
                remember);
            Answer first;
            {
                std::lock_guard<std::mutex> l(mu_);
                first = noticed_;
            }
            if ((a == Answer::Approve || a == Answer::Deny) && (first == Answer::Approve || first == Answer::Deny)) {
                // the notification was answered before the window's next check: its answer counts, and it remembers nothing
                d = {first == Answer::Approve, first == Answer::Approve ? "approved" : "denied"};
                spdlog::info("approval {}: the notification was answered before the window; the window's answer is ignored", id);
                break;
            }
            if (a == Answer::Approve && !(clock::now() < deadline && can_ask())) {
                // a click between the deadline (or the lock) and the window's next check: not a yes, nothing turned on
                d = {false, can_ask() ? "expired" : "locked"};
                spdlog::info("approval {}: a yes in the window came after the time was up or the screen locked", id);
                break;
            }
            if (a == Answer::Approve || a == Answer::Deny) {
                d = {a == Answer::Approve, a == Answer::Approve ? "approved" : "denied"};
                if (a == Answer::Approve && remember && r.offer_standing && desk_.standing->set(true))
                    spdlog::info("approval {}: \"Don't ask again\" turned on \"Allow changes in SAP\": further changes run without asking", id);
                break;
            }
            window = false;  // stopped: the notification answered, it expired or the screen locked
        }
        Answer got;
        {
            std::lock_guard<std::mutex> l(mu_);
            got = noticed_;
        }
        if (got == Answer::Approve || got == Answer::Deny) {
            d = {got == Answer::Approve, got == Answer::Approve ? "approved" : "denied"};
            break;
        }
        if (clock::now() >= deadline) break;
        if (!can_ask()) {
            d = {false, "locked"};
            break;
        }
        std::unique_lock<std::mutex> l(mu_);
        if (noticed_ == Answer::Details) {
            noticed_ = Answer::None;
            window = true;
            continue;
        }
        cv_.wait_until(l, std::min(deadline, clock::now() + options_.poll), [&] { return noticed_ != Answer::None; });
    }
    if (noticed) ui_->withdraw(r);
    spdlog::info("approval {}: {} ({} for {}: {})", id, d.reason, r.client, r.user, r.summary);
    return d;
}

void Broker::answer(uint64_t id, const std::string& nonce, Answer a) {
    if (a == Answer::None) return;
    std::lock_guard<std::mutex> l(mu_);
    if (id == 0 || id != asking_ || nonce != asking_nonce_) {
        spdlog::info("approval: an answer for a question that is not open was ignored");
        return;
    }
    // the first Approve or Deny counts; Details only opens the window
    if (noticed_ == Answer::Approve || noticed_ == Answer::Deny) return;
    noticed_ = a;
    cv_.notify_all();
}

void Broker::approval_enforced(bool enforced) {
    if (desk_.standing) desk_.standing->set_enforced(enforced);
}

void Broker::changes_without_asking(bool on) {
    if (desk_.standing) desk_.standing->set_organisation_default(on);
}

void Broker::answer_text(const std::string& text) {
    if (auto p = parse_answer(text)) answer(p->id, p->nonce, p->answer);
}

namespace {
struct Permit {
    std::string tool, summary;
    std::chrono::steady_clock::time_point at;
};
thread_local std::optional<Permit> t_permit;
}  // namespace

void grant_permit(const ffy::link::ApprovalPrompt& prompt) {
    t_permit = Permit{prompt.tool, prompt.summary, std::chrono::steady_clock::now()};
}

bool take_permit(const std::string& tool, const nlohmann::json& args) {
    if (!t_permit) return false;
    const Permit p = *t_permit;
    // the summary libffl built the question from (link_agent.cpp Agent::approved)
    const std::string summary = ffy::approval::summarize(tool, args).value_or(tool);
    if (p.tool != tool || p.summary != summary) return false;  // another call: the permit stays for its own
    t_permit.reset();
    return std::chrono::steady_clock::now() - p.at < std::chrono::seconds(30);
}

namespace {
struct BrokerApprover : ffy::link::Approver {
    explicit BrokerApprover(std::shared_ptr<Broker> b) : broker(std::move(b)) {}
    bool approve(const std::string& text) override {
        ffy::link::ApprovalPrompt p;
        p.client = "unknown client";
        p.text = text;
        p.summary = text;
        p.steps = {text};
        return broker->decide(p).approved;
    }
    bool approve_change(const ffy::link::ApprovalPrompt& prompt) override { return decide(prompt).approved; }
    ffy::link::ApprovalResult decide(const ffy::link::ApprovalPrompt& prompt) override {
        const Decision d = broker->decide(prompt);
        if (d.approved && d.reason != "not_asked") grant_permit(prompt);  // not_asked: fairyfly refuses it anyway
        return {d.approved, d.reason == "expired_in_queue" ? ffy::link::approval_reason::kExpired : d.reason};
    }
    void approval_enforced(bool enforced) override { broker->approval_enforced(enforced); }
    void changes_without_asking(bool on) override { broker->changes_without_asking(on); }
    std::shared_ptr<Broker> broker;
};
}  // namespace

std::shared_ptr<ffy::link::Approver> make_approver(std::shared_ptr<Broker> broker) { return std::make_shared<BrokerApprover>(std::move(broker)); }

}  // namespace fairyfly::link::approval
