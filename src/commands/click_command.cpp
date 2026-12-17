#include "include/commands/command_base.h"

#include <optional>

namespace fairyfly {
namespace commands {

class ClickCommand : public CommandBase {
public:

    CLI::App* setup_cli(CLI::App& app) override {
        cmd_ = add_leaf(app, {"element","click"});
        cmd_->footer(R"HELP(Usage notes:
Select the action for the observed control subtype:
  Button: pass its element ID.
  Tree: pass --node-key and --tree-action. Keys come from element get --list-nodes.
  GridView: pass --row and --column; add --doubleclick to open that cell.
--doubleclick is a grid flag; a tree double-click uses --tree-action doubleclick.
Expanding a tree changes its display and may load children; list nodes afterward.
Examples (TREE and GRID stand for observed IDs):
  fairyfly element click "wnd[0]/tbar[0]/btn[3]" --connection 3
  fairyfly element click "TREE" --node-key "          1" --tree-action expand --connection 3
  fairyfly element click "TREE" --node-key "          8" --tree-action doubleclick --connection 3
  fairyfly element click "TREE" --tree-path "Sales and Distribution > Sales > Sales Documents"
  fairyfly element click "wnd[0]/usr/cntlGRID/shellcont/shell/btn_&MB_EXPORT" --menu-item "Spreadsheet"
  fairyfly element click "wnd[0]/usr/tblSAPMV45ATCTRL_U_ERF_AUFTRAG" --row 25
  fairyfly element click "GRID" --row 0 --column "NAME" --doubleclick --connection 3
)HELP");
        cmd_->add_option("element", element_, "Element ID (e.g., wnd[0]/usr/btn[3] or @active/usr/btn[3]). "
            "A check box is toggled, a radio button is selected; the result reports the resulting 'selected' state")
            ->required();
        cmd_->add_option("--connection", conn_id_, "Connection ID to use");
        cmd_->add_flag("--wait-for-window", wait_for_window_,
            "Wait for new window to open after click (e.g., popup/dialog). Detects only a changed window, title, "
            "transaction or status bar text; a click that only changes field/grid contents is reported "
            "as unchanged after the timeout");
        cmd_->add_option("--timeout", timeout_ms_,
            "Timeout in milliseconds for window detection (default: 5000)")
            ->default_val(5000);
        cmd_->add_option("--node-key", node_key_,
            "Tree node key (required for tree elements, see 'element get --list-nodes')");
        cmd_->add_option("--tree-action", tree_action_,
            "Tree action: select, expand, collapse, doubleclick, contextmenu (default: doubleclick)")
            ->default_val("doubleclick")
            ->check(CLI::IsMember({"select", "expand", "collapse", "doubleclick", "contextmenu"}));
        cmd_->add_option("--tree-path", tree_path_,
            "Tree node by its texts, e.g. \"Sales and Distribution > Sales > Orders\" (exact, then prefix, then "
            "contains; folders on the way are opened). Instead of --node-key");
        cmd_->add_option("--menu-item", menu_item_,
            "Context-menu item text (with --tree-action contextmenu, or with a grid toolbar menu button "
            ".../shell/btn_<ID> such as Export: opens its dropdown and selects the entry)");
        cmd_->add_option("--row", row_, "Zero-based GridView row to select, or the absolute row of a table control "
                                         "(GuiTableControl, scrolled into view)");
        cmd_->add_option("--column", column_, "GridView column ID to activate");
        cmd_->add_flag("--doubleclick", doubleclick_,
            "Double-click the GridView cell at --row/--column (opens the row's detail)");
        return cmd_;
    }

    Result execute(cli::CommandHandler& handler) override {
        return handler.handle_click(element_, conn_id_, wait_for_window_, timeout_ms_,
                                     node_key_, tree_action_, menu_item_, row_, column_,
                                     doubleclick_, tree_path_);
    }

private:
    std::string element_;
    std::optional<int> conn_id_;
    bool wait_for_window_ = false;
    int timeout_ms_ = 5000;
    std::string node_key_;           // Tree node key
    std::string tree_action_ = "doubleclick";  // Tree action
    std::string menu_item_;
    std::string tree_path_;          // "A > B > C"
    std::optional<int> row_;
    std::string column_;
    bool doubleclick_ = false;
};

// Factory function
// Factory function
std::unique_ptr<CommandBase> create_click_command() {
    return std::make_unique<ClickCommand>();
}

} // namespace commands
} // namespace fairyfly
