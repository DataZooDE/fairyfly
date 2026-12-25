// CommandHandler entry points for key send, popup close and menu list/select.
#include "include/cli_handler.h"
#include "include/sap_gui_scripting.h"
#include "include/com/wrapper.h"
#include "include/action_argument_checks.h"
#include "include/read_only_guard.h"
#include <fmt/format.h>
#include <spdlog/spdlog.h>

namespace fairyfly {
namespace cli {

namespace {
Result engine_mismatch(const char* what) {
    return Result::fail("ENGINE_TYPE_MISMATCH", std::string(what) + " requires the COM automation engine");
}
} // namespace

Result CommandHandler::handle_send_key(const std::string& key, const std::string& window,
                                       std::optional<int> connection_id)
{
    if (auto invalid = sap::check_vkey_argument(key)) return *invalid;
    const auto vkey = sap::parse_vkey(key);
    // Read-only: allowlist. Keys no screen makes safe are refused before anything is attached; Enter and F8 are
    // judged below once the target window and the screen (selection screen or not) are known.
    // Shift+F8 is Export to... on the list export's "Export as" dialog: judged below, with the popup, unless it is
    // sent to wnd[0]
    const bool export_answer = *vkey == 20 && WindowId(window).get_index() != 0;
    if (read_only_ && *vkey != 0 && !export_answer) {
        sap::GuardContext most_permissive;
        most_permissive.mode = sap::guard_mode();
        most_permissive.selection_screen = true;
        const auto rule = sap::read_only_vkey_rule(*vkey, 0, most_permissive);
        if (!rule.empty()) return sap::make_read_only_refusal("vkey:" + key, "Key", key, "", rule);
    }

    auto conn_result = resolve_and_validate_connection(connection_id);
    if (conn_result.status != ResultT<Connection>::Status::Success) {
        return result_from_error(conn_result);
    }
    auto* com_engine = engine_->scripting();
    if (!com_engine) return engine_mismatch("key send");
    // Under --read-only the key goes to the window the guard judged: "" and @active are resolved once here, not
    // again by send_key (crew review 2026-12-23)
    const std::string target = read_only_ ? concrete_window(window) : window;
    if (auto blocked = action_preconditions(target)) return *blocked;
    if (read_only_) {
        // The target window decides (Enter on a popup may confirm a Save/Delete dialog), and the screen decides
        // F8 (it only runs the report of a selection screen).
        const auto rule = sap::read_only_vkey_rule(*vkey, WindowId(target).get_index(), guard_context());
        if (!rule.empty()) return sap::make_read_only_refusal("vkey:" + key, "Key", key, "", rule);
    }

    spdlog::info("Sending VKey {} to {} on connection {}", *vkey, target, conn_result.value.id);
    Result result = com_engine->send_key(*vkey, target);
    // Nothing changed: the key may have been the first round trip after an auto logout, and SAP GUI shows its box only
    // now (as for a transaction that did not start). Then the key never reached SAP.
    if (result.status == Result::Status::Success && result.data.is_object() && result.data.value("screen_changed", true) == false) {
        if (auto blocked = action_preconditions("", false);
            blocked && blocked->error.value("code", std::string()) == "SAP_CONNECTION_BROKEN") {
            blocked->error["key"] = key;
            blocked->duration = result.duration;
            return *blocked;
        }
    }
    if (result.status == Result::Status::Success) {
        result.data["key"] = key;
        result.data["connection_id"] = conn_result.value.id;
    } else if (*vkey >= 80 && *vkey <= 83 && result.error.value("code", std::string()) == "COM_ERROR") {
        // Page up/down/top/bottom are rejected by SAP when the focus is in an ALV grid or other control that
        // handles scrolling itself (observed on SM21): say so instead of a raw COM error.
        const std::string detail = result.error.value("message", std::string());
        result.error["code"] = "KEY_NOT_APPLICABLE";
        result.error["message"] = "SAP rejected the page key '" + key + "' (VKey " + std::to_string(*vkey) +
                                  ") on this screen: grids and other controls scroll themselves. " + detail;
        result.error["hint"] = "to read further rows of a grid use `screen read --offset N` (MCP: gui_screen_read offset); "
                               "page keys only work on classic list screens";
    }
    return confirm_session_after_action(conn_result.value, result);
}

Result CommandHandler::handle_close(int vkey, std::optional<int> connection_id)
{
    if (read_only_) {
        // close always acts on a popup, so Enter would be a confirmation there.
        const auto rule = sap::read_only_vkey_rule(vkey, 1);
        if (!rule.empty())
            return sap::make_read_only_refusal("vkey:" + std::to_string(vkey), "Key", "", "", rule);
    }
    auto conn_result = resolve_and_validate_connection(connection_id);
    if (conn_result.status != ResultT<Connection>::Status::Success) {
        return result_from_error(conn_result);
    }
    auto* com_engine = engine_->scripting();
    if (!com_engine) return engine_mismatch("popup close");
    if (auto blocked = action_preconditions("", false)) return *blocked;

    Result result = com_engine->close_popup(vkey);
    if (result.status == Result::Status::Success) {
        result.data["connection_id"] = conn_result.value.id;
    }
    return confirm_session_after_action(conn_result.value, result);
}

Result CommandHandler::handle_screen_menu(const std::string& select_path, const std::string& window,
                                          std::optional<int> connection_id)
{
    auto conn_result = resolve_and_validate_connection(connection_id);
    if (conn_result.status != ResultT<Connection>::Status::Success) {
        return result_from_error(conn_result);
    }
    auto* com_engine = engine_->scripting();
    if (!com_engine) return engine_mismatch("menu");
    if (!select_path.empty()) {
        if (auto blocked = action_preconditions(window.empty() ? "wnd[0]" : window)) return *blocked;
    }
    if (read_only_ && !select_path.empty()) {
        // Every path segment is checked for commit words, the entry that runs must be proven safe (strict).
        // Normalized like the menu matcher does ('&' accelerators stripped) so 'Sa&ve' cannot slip past.
        std::vector<std::string> segments;
        size_t start = 0;
        while (start <= select_path.size()) {
            size_t end = select_path.find('/', start);
            if (end == std::string::npos) end = select_path.size();
            segments.push_back(sap::normalize_menu_segment(select_path.substr(start, end - start)));
            start = end + 1;
        }
        const auto rule = sap::read_only_menu_path_rule(segments, guard_context());
        if (!rule.empty())
            return sap::make_read_only_refusal(select_path, "GuiMenu", segments.back(), "", rule);
    }

    // Enumeration never selects; selection only happens for an explicit --select path.
    Result result = select_path.empty() ? com_engine->read_menu(window)
                                        : com_engine->select_menu(select_path, window, read_only_);
    if (result.status == Result::Status::Success) {
        result.data["connection_id"] = conn_result.value.id;
    }
    // a menu selection acts on SAP; listing the menu does not
    return select_path.empty() ? result : confirm_session_after_action(conn_result.value, result);
}

} // namespace cli
} // namespace fairyfly
