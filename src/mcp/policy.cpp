#include "include/mcp/policy.h"

#include "include/string_utils.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>

namespace fairyfly::mcp {

namespace {

bool is_true(const json& v) {
    if (v.is_boolean()) return v.get<bool>();
    if (v.is_string()) return utils::lower_ascii(v.get<std::string>()) == "true";
    return false;
}

std::string allow_write_hint(const Policy& policy) {
    // Write mode is the default since 2026.12: a read-only server was switched to read-only on purpose at the desktop.
    return policy.allow_write_hint.empty()
               ? "the person at the desktop switched it to read-only (`mcp --read-only`, mode.read_only in mcp.yaml, "
                 "FAIRYFLY_READ_ONLY=1 or the MCP tray's \"Read-only mode\"); ask them to untick \"Read-only mode\" in the "
                 "fairyfly tray or restart it without that setting, or continue with reading only"
               : policy.allow_write_hint;
}

PolicyDecision refuse(const char* code, const std::string& message) {
    PolicyDecision d;
    d.allowed = false;
    d.code = code;
    d.message = message;
    return d;
}

} // namespace

bool env_read_only(const EnvFn& getenv_fn) {
    return getenv_fn ? config::Environment(getenv_fn).read_only_cap() : config::read_only_cap();
}

PolicyDecision check_call(const ToolSpec& spec, const json& args, const Policy& policy, const EnvFn& getenv_fn) {
    const bool read_only = policy.read_only || env_read_only(getenv_fn);
    if (!read_only) return PolicyDecision{};

    if (spec.write_tool)
        return refuse("TOOL_UNAVAILABLE_READ_ONLY", "The fairyfly server runs read-only; " + allow_write_hint(policy));

    const std::string& name = spec.def.name;
    if ((name == "gui_session_launch" || name == "gui_session_login") && args.is_object()) {
        auto it = args.find("multiple_logon");
        if (it != args.end() && it->is_string() && utils::lower_ascii(it->get<std::string>()) == "end")
            return refuse("READ_ONLY_REFUSED",
                          "multiple_logon=end terminates other sessions and is refused while the fairyfly server "
                          "runs read-only; " + allow_write_hint(policy));
    }
    if (name == "gui_session_disconnect" && args.is_object()) {
        auto it = args.find("close_session");
        if (it != args.end() && is_true(*it))
            return refuse("READ_ONLY_REFUSED",
                          "close_session=true ends the SAP session and is refused while the fairyfly server runs "
                          "read-only; " + allow_write_hint(policy));
    }
    return PolicyDecision{};
}

bool tool_visible(const ToolSpec& spec, const Policy& policy) {
    return !(spec.write_tool && policy.read_only);
}

} // namespace fairyfly::mcp

namespace fairyfly::mcp {

bool KeyedRateLimiter::allow(const std::string& key, int per_minute, std::chrono::steady_clock::time_point now) {
    if (per_minute <= 0) return true;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto window = std::chrono::seconds(60);
    for (auto it = calls_.begin(); it != calls_.end();) {
        while (!it->second.empty() && now - it->second.front() >= window) it->second.pop_front();
        it = it->second.empty() && it->first != key ? calls_.erase(it) : std::next(it);
    }
    auto& calls = calls_[key];
    if (static_cast<int>(calls.size()) >= per_minute) return false;
    calls.push_back(now);
    return true;
}

} // namespace fairyfly::mcp
