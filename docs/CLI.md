# Command line guide

`fairyfly.exe` is a command line program. Every command prints one structured result (JSON by default) and exits
with 0 on success, so it is easy to call from PowerShell, Python, schedulers and AI agents. The MCP server
([MCP.md](MCP.md)) runs exactly these commands, so everything on this page also describes what the `gui_*` tools do.

`fairyfly --help` prints the complete reference of the version you have, including usage notes and an example for
every command. `fairyfly <group> --help` limits it to one group, and `fairyfly <group> <verb> --help` to one command.
Help works without SAP.

## Commands at a glance

| Group | Commands | Purpose |
|---|---|---|
| `session` | `list`, `attach`, `launch`, `login`, `disconnect` | Find, open, log on to and release SAP GUI sessions |
| `connection` | `list` | Show the sessions fairyfly has saved |
| `transaction` | `start` | Run a transaction code |
| `screen` | `read`, `find`, `capture` | Read the screen as data, search for controls, take a screenshot |
| `element` | `get`, `click`, `fill`, `f4` | Read, click or fill one control, open value help |
| `key` | `send` | Send Enter, F-keys or page keys |
| `popup` | `close` | Close the active popup |
| `menu` | `list`, `select` | Show or select menu bar items |
| `credentials` | `list`, `set`, `delete`, `import-env` | Manage SAP logon data in the Windows Credential Manager |
| `proxy` | `show`, `set`, `test`, `reset` | The proxy for the cloud link and fairyfly's HTTPS requests ([LINK.md, Corporate proxies](LINK.md#corporate-proxies)) |
| `mcp` | server, `tools`, `token`, `setup`, `teardown`, `cert export`, `config`, `client-config`, `doctor` | The MCP server for AI agents ([MCP.md](MCP.md), [MCP_REMOTE.md](MCP_REMOTE.md)) |
| (root) | `doctor`, `batch` | Environment check; many commands in one process |

## Global options

These work before and after the command: `fairyfly screen read --read-only` is the same as
`fairyfly --read-only screen read`.

| Option | Effect |
|---|---|
| `--output json\|markdown\|toon` | Result format. JSON is the default; Markdown is easy to read; TOON is a compact text format for LLMs. Errors use the same format. |
| `--read-only` | Refuse state-changing actions (see [Read-only guard](#read-only-guard)). Also `FAIRYFLY_READ_ONLY=1`. |
| `--guard strict\|legacy` | How the read-only guard decides: `strict` (default) refuses what it cannot prove safe, `legacy` uses the old deny list. Also `FAIRYFLY_GUARD`. |
| `--log-level LEVEL`, `-v` | Log verbosity on stderr (`error` is the default; `info`, `debug`; `-v` = debug). |
| `--verbose-errors` | Add detailed suggestions to error results. |
| `--no-sap-startup` | Do not start and log on to the default SAP system (`fairyfly session default NAME`) when a command needs a session and none is open. Automatic startup is on by default since 2026.12; `--allow-sap-startup` is still accepted and has no effect. See [On-demand startup](MCP.md#on-demand-startup). |
| `--no-audit`, `--audit-required` | Turn the audit trail off for this run, or fail when it cannot be written. |
| `--version` | Print the version. |

## A typical session

~~~powershell
fairyfly doctor                                  # is SAP GUI ready for scripting?
fairyfly session list                            # open sessions and their ids
fairyfly session attach --session-id "/app/con[0]/ses[0]"   # save it (connection_id in the result)
fairyfly transaction start SM37                  # open a transaction
fairyfly screen read --output markdown           # read the screen
fairyfly element fill "wnd[0]/usr/ctxtJOBNAME" "Z*" # type into a field (not allowed with --read-only)
fairyfly key send f8                             # execute
fairyfly screen read --only tables                # read the result list
~~~

Element ids such as `wnd[0]/usr/ctxtJOBNAME` come from `screen read` or `screen find`.

## Sessions and connections

- `session list` shows all open SAP GUI connections and sessions with their ids.
  `session attach --session-id "/app/con[0]/ses[1]"` saves one of them as a fairyfly *connection*; without
  `--session-id` it asks you to click into the SAP GUI window. The result contains the `connection_id`; pass it as
  `--connection <id>` to later commands (with a single saved connection it can be omitted).
- `session launch <SAP Logon entry>` opens an entry of SAP Logon through SAP GUI's own COM interface. It never reads
  credentials. Add `--login` to log on right after launch (see [Credentials and logon](#credentials-and-logon)).
  If launch opens a connection but no session appears, it returns `SESSION_NOT_READY`. If SAP GUI Security asks the
  user to allow the connection, it returns `SAP_GUI_SECURITY_PROMPT`.
- `session launch <entry> --allow-sapshcut` enables a fallback that starts the entry through `sapshcut` when native
  COM cannot (only `-sysname=<name> -maxgui`, never a password).
- `session disconnect --connection <id>` removes fairyfly's saved connection and leaves SAP GUI open.
  `--close-session` also closes that SAP GUI session.
- `connection list` shows the saved connections; `--cleanup` removes stale ones.
- `session list` and `session attach` report `server_time: null` with `server_time_source: "unavailable"` (the
  scripting API has no SAP server clock) plus the PC clock as `client_time`.

## Reading the screen

`screen read` returns the active window as structured data: fields with labels and values, buttons, tabs, tables
and grids, trees, text editors and the status bar.

Make reads smaller and faster:

| Option | Effect |
|---|---|
| `--only buttons\|fields\|editable\|f4_fields\|tables` | Only one kind of element, with the values and meaning of the MCP tool's `only`. Grids and trees it drops are reported as `suppressed`. `--only editable` lists every changeable field with its id, empty ones included (read without `--compact`, as MCP does). The older flags `--only-fields`, `--only-buttons`, `--only-editable`, `--only-f4-fields`, `--only-tables` still work. |
| `--text-contains TEXT`, `--id-contains ID`, `--type TYPE` | Filter elements (and grid rows) by text, id or type. With tabs, the result lists `tabs_searched`, `tabs_skipped` and a `text_filter_note`. |
| `--tab ID`, `--no-tabs` | Read one tab only, or skip the other tabs. Reading all tabs selects each one in turn. |
| `--max-rows N`, `--offset N` | Grid and table rows: 20 by default, up to 200. The result reports `next_offset` for paging. |
| `--compact`, `--first` | Shorter Markdown (no ids, empty fields collapsed; grid and table columns that are empty in every returned row are left out unless the read is paged (`--offset` > 0 or `next_offset`; every page keeps the same columns), named in one line `_Columns empty in all rows hidden: ..._`, and in JSON/TOON under `hidden_empty_columns`); only the first matching element. |
| `--skip-trees`, `--no-children` | Skip tree extraction or child elements, for slow or problematic screens. |

Grid results report `Total Rows` (the control's row count), `Visible Rows (viewport)` (what SAP shows),
`Returned Rows` and `empty_rows_trimmed` (trailing empty padding rows that were dropped). For classic
`GuiUserArea` lists such as SE16, the row limit applies to rows in the current viewport; scroll to read later hits.
Sensitive values read `[REDACTED: <reason>]`.

Tabs: an unknown `--tab` returns `TAB_NOT_FOUND` with `available_tabs`. A tab that exists but cannot be read returns
`TAB_LOAD_FAILED` after the original tab has been restored. When all tabs are expanded, failing tabs are listed in
`tabs_failed`, and the read fails only if every tab failed. A tabstrip on another tab's page (a nested tabstrip, e.g.
SE38 > Utilities > Settings) is read while that page is shown. Afterwards every strip is put back on its tab, outer
strips first, and checked; a strip that still shows another tab does not fail the read: the data comes back with
`tab_restore_failed` (`strip_id`, `tab_id`, `shown_tab_id`) and a `warnings` entry, so select the tab again before
entering data.

Other details:

- Text editors (`GuiTextedit`) appear in JSON and Markdown reads. For an ABAP editor shell, `element get <id>` returns
  up to 200 redacted source lines with line counts and a truncation flag; `element fill <id> <source>` replaces its
  source (see "Acting on the screen").
- How the screen is gathered: `FAIRYFLY_SCREEN_READER=auto` (default) reads the whole screen tree with one
  `GetObjectTree` call (SAP GUI 7.70 PL3 or later; about 35% faster) and falls back to the per-element reader when
  that call is unavailable, recording the reason in `diagnostics.screen_reader`. `bulk` reports
  `OBJECT_TREE_UNAVAILABLE` instead of falling back; `legacy` always reads element by element. A fault in the bulk
  call switches it off for the rest of the process.
- `--probe-all` (or `FAIRYFLY_PROBE_ALL=1`) probes every container for controls that are reachable only by id. It is
  slower and rarely needed.

### Finding controls

`screen find --id-contains RSRD1-TBMA_VAL` searches the active window without a full read. Combine `--id-contains`,
`--name-contains` (case-insensitive), `--text-contains` (the visible text or tooltip, case-insensitive: a button known
only by its label) and `--type`; `--limit` sets the number of matches (default 1, maximum 100).
Grid and tree matches return the control, not its rows; use `screen read` for content. The search stops after 500
controls (`scan_limit_reached`). When the full id is known, `element get <id>` is faster. Check boxes and radio
buttons report `selected`; buttons, tabs, check boxes and radio buttons report their `tooltip`.

### Screenshots

`screen capture --file shot.png` saves a PNG (`--format base64` for text output). Crops (`--x --y --width --height`) are in native window pixels and are applied before
`--scale`. The result reports `native_size`, `crop` and `output_size`. A crop outside the window is
`INVALID_ARGUMENT`.

## Acting on the screen

- `element click <id>` clicks a button, tab, check box, radio button, tree node or grid cell. On grids,
  `--row N --column COL --doubleclick` double-clicks a cell. `--wait-for-window` waits for the window id, title,
  transaction or status bar to change. A click that changes only field or grid contents (for example "next page") is
  reported as `screen_changed: false` after `--timeout`; confirm it with `element get` or `screen read`.
- `element fill <id> <value>` types into a field, combo box, check box or grid cell. `--clear` empties a field (use it
  instead of an empty quoted argument, which Windows PowerShell 5.1 may drop). The result echoes the value as the
  control shows it (max. 200 characters, redacted for password fields) and a `field` object with `type`,
  `max_length`, `input_kind` (date, time, numeric), `format_hint` such as `DD.MM.YYYY` and, when SAP reformatted a
  date, a `format_warning`.
  A combo box takes an entry key or its displayed text and answers `key` and `display_value` as SAP shows them after
  the write (read again from the control, because choosing an entry can rebuild the screen); a combo box that does not
  show the written key is `FILL_NOT_APPLIED` (`written_key`, `read_back_key`). Check boxes and radio buttons answer
  `selected` and their caption. The ABAP editor (`.../cntlEDITOR/shellcont/shell`, GuiShell subtype `AbapEditor`, the
  source code-based editor of SE38/SE24/SE80) takes the whole source (`\n` or `\r\n` line ends); the result answers
  the source as read back plus `source_total_lines`, and a source that does not read back as written is
  `FILL_NOT_APPLIED`. In display mode the fill is refused with `ELEMENT_READ_ONLY` (the control would take the text, and
  SAP would drop it); switch to change mode first (Ctrl+F1). Other GuiShell controls answer `UNSUPPORTED_CONTROL`
  (`element_type`, `element_subtype`).
  `element fill --fields '<json>'` (or `--fields @file`) fills several fields of one screen in one call: a JSON array
  of `{"element","value"}`, `{"element","clear":true}` or grid cells `{"element","row","column","value"}` (at most
  50). It stops at the first failure unless `--keep-going`; `--then-key enter|f8` presses that key on the main window
  once every field succeeded. The audit trail records `--fields <redacted>`.
- `element get <id>` reads one element. An element on a tab that is not selected returns `ELEMENT_ON_INACTIVE_TAB`
  (with `tab_id` and `tab_text`); `--activate-tab` selects the tab for the read and restores the previous one.
- `element f4 <id>` opens the value help of a field.
- `key send <key> [--window @active|wnd[N]]` sends `enter`, `f1`..`f12`, `shift+f1`..`shift+f12`, the page keys or a
  raw VKey number 0-99. An unknown key returns `INVALID_VKEY`.
- `popup close [--vkey 12]` sends F12 to the active popup and checks that it closed (`NO_POPUP`, `POPUP_STILL_OPEN`).
- `menu list` returns the menu bar as a tree without selecting anything. `menu select "Runtime Errors/Display"`
  selects an item by its text path (case-insensitive, `&` accelerators, extra blanks and a trailing `...` or `…`
  ignored). `MENU_ITEM_NOT_FOUND` names the segment that matched nothing (`failed_segment`, `matched_path`), the
  entries at that level (`available`, `closest`) and the screen (`transaction`, `program`, `screen_number`): menus
  depend on the screen (Utilities > Settings exists only inside the ABAP editor, not on the SE38 initial screen).
- Status messages: an action that leaves an information, success or warning message succeeds and reports
  `status_message`. Error and abort messages (type E and A) fail with `ACTION_FAILED` or `ACTION_ABORTED`.

### Trees, grid toolbar menus and table controls

- `element click <tree> --tree-path "Sales and Distribution > Sales > Sales Documents"` names a tree node by its
  texts: each segment matches exact, then by prefix, then by "contains" (case and blanks ignored), and the folders on
  the way are opened (lazily loaded trees such as SPRO fill on expand). A segment that matches nothing or several
  nodes returns `TREE_PATH_NOT_FOUND` / `TREE_PATH_AMBIGUOUS` with `error.candidates`; nothing is guessed. The
  `--tree-action` (default doubleclick) then acts on that node as with `--node-key`.
- A tree double-click that changes nothing (no round trip, same screen, title, status text and folder state) is
  repeated on the node's first column item with text (`DoubleClickItem`, or `ClickLink` for a link item); the result
  says `fallback`. Without SAP's round-trip counters nothing is repeated (the server may have acted). Under
  `--read-only` the item's own text has to prove it safe; otherwise the result says `fallback_refused`.
- `screen read` marks tree nodes inside a collapsed folder `hidden: true` (SAP still lists them once loaded); the
  markdown output leaves them out and counts them.
- `element click <grid>/shellcont/shell/btn_<ID> --menu-item "Spreadsheet"` opens a grid toolbar menu button
  (Export, Layout, Views) and selects the entry matching the text (exact, prefix, contains; otherwise
  `MENU_ITEM_NOT_FOUND` / `MENU_ITEM_AMBIGUOUS` with the candidates). Only a Menu or ButtonAndMenu button opens a
  dropdown; any other gives `TOOLBAR_BUTTON_NOT_MENU`. Under `--read-only` the entry decides, judged on its own text
  like a menu item (the button's function code proves nothing about its entries), and an unreadable button type or
  menu is refused.
- `element click <table control> --row N` selects the table control's absolute row N (`GetAbsoluteRow`), scrolling
  it into view first.
- A grid that does not scroll to the rows a read asks for (another control or a popup holds it) reports
  `grid_held: true` instead of returning empty rows silently.

### Blocked sessions and popups

Before an action (`element click|fill|f4`, `key send`, `menu select`, `transaction start`, `popup close`) fairyfly
checks what SAP GUI does not report through scripting:

- a native SAP GUI dialog (Win32 `#32770` of this logon session's SAP GUI processes, text read with a timeout).
  SAP GUI's "Connection to partner ... broken" / "Verbindung zum Partner ... abgebrochen" or "auto logout (maximum
  user idle time exceeded)" box, or a box naming the connection's host or starting with the session's system ID
  ("A4H: ...", SAP GUI 8.00 shows it without an owner window), or SAP GUI's system error box of the session's system
  ("A4H: application server shutdown ... Do you want to see the detailed error description?"), gives
  `SAP_CONNECTION_BROKEN`: scripting keeps
  answering with the stale screen. A `transaction start` that did not start and changed nothing looks again after
  the call (SAP GUI may show the box only then) and answers `SAP_CONNECTION_BROKEN` with `error.replaces`
  `TRANSACTION_NOT_STARTED`; another dialog found then is named in `error.blocked_by` (code, dialog title, as in
  `session list`) with its hints. A `key send` that changed nothing looks again too (`error.key`). With several
  connections to the same system open, an unowned box that names only the system cannot be attributed and blocks
  none of them. `session list` marks such sessions with `blocked_by` (code, dialog title) and `connection_broken:
  true`; `doctor` warns about them. SAP GUI
  Security asking whether a script may attach gives `SAP_GUI_SECURITY_PROMPT`; any other dialog owned by one of this
  session's windows `SAP_GUI_DIALOG_BLOCKING`. `error.dialog` holds its title and text. Dialogs of other sessions,
  unowned ones (SAP Logon's) that name neither the session's host nor its system, SAP's own popups and boxes parked off-screen are
  ignored. `doctor` reports every dialog on the desktop as the check `sap_gui_dialogs`;
- an action addressed to a window below an open modal popup (for example `wnd[0]/...` while `wnd[1]` is open) gives
  `POPUP_OPEN` with `error.popup` (window, title): SAP accepts such an action and silently ignores it. Address the
  popup (`@active/...`) or close it. `transaction start` and `popup close` check only for native dialogs.
  When SAP GUI cannot say which window is active, `--read-only` refuses the action with `POPUP_STATE_UNKNOWN`
  (the guard could not know which window it judges), also for a key or click to the active window (`""`, `@active`);
  write mode runs it. Under `--read-only` a key or click to the active window goes to the window the guard judged
  (`wnd[N]`), so a popup that opens in between is not answered by it.

`screen read` adds two fields when they apply: `main_screen` (transaction, program, screen number and title of the
screen under an open popup, as read last without a popup; GuiSessionInfo describes the popup itself; left out when
the main window's title, transaction or number of controls changed since) and `hidden_toolbar_buttons` (buttons SAP GUI
moved behind a toolbar's "More" on a narrow window, `behind_more: true`; `element click` presses them by id).

## Batch mode

`batch [--file PATH] [--stop-on-error]` reads one command per line from stdin or a file and runs them in one process
with one SAP connection, which avoids starting fairyfly for each step. A line is the command without the program
name, either as a JSON array (`["transaction","start","SM37"]`) or as shell-style words (double quotes; a backslash
escapes a space, quote or backslash). Blank lines and lines starting with `#` are ignored. Each line prints one compact
JSON result. A failing line does not stop the batch unless `--stop-on-error` is given; the exit code is 1 if any line
failed. `fairyfly --read-only batch` applies the read-only guard to every line. (Over MCP, `gui_batch` runs tool calls
in one round trip and `gui_batch_read` only read-only ones; see [MCP.md](MCP.md). Neither is a CLI command.)

~~~powershell
@'
transaction start SM37
screen read --only fields
'@ | fairyfly batch
~~~

## Read-only guard

`--read-only` (or `FAIRYFLY_READ_ONLY=1`) refuses state-changing actions with `READ_ONLY_REFUSED`. The error names the
element, its text and tooltip and the rule that matched.

Since 2026-12-17 the guard **fails closed** (`--guard strict`, the default). A button, menu entry, toolbar button or
key runs only when something proves it safe:

- a safe key or standard toolbar position: Enter (main window only), F1, F3, F4, F12, Shift+F3, Ctrl+F (find) and the
  page keys; `tbar[0|1]/btn[N]` counts as function key N;
- F8 and Execute only on a report selection screen (parameters or select-options on `wnd[0]/usr`; seen on the screen every time, while a screen that has none is remembered by system, client, program, screen number and title);
- a safe ALV function code of a grid toolbar button (`&MB_FILTER`, `&FIND`, `&SORT_ASC`, `&DETAIL`, `&REFRESH`, ...);
- a safe word in the session's logon language, English or German (Display/Anzeigen, Find/Suchen, Refresh/Aktualisieren,
  Details, Overview/Übersicht, Back/Zurück, Help/Hilfe, Sort, Filter, Job log, Spool, ...). Cancel/Abbrechen and
  Exit/Beenden count only alone ("Cancel billing document" reverses one). In another logon language no word proves
  anything;
- a button of a screen whose title says it only displays ("Display Sales Order", "Kundenauftrag anzeigen").

Commit words always refuse, in English and German and whatever the logon language: Save/Sichern/Speichern,
Delete/Löschen, Post/Buchen/Verbuchen, Release/Freigeben, Create/Anlegen/Erfassen, Change/Ändern (not Change layout,
view or variant), Approve/Genehmigen, Lock/Sperren, Cancel job, Execute in background/Im Hintergrund, and more. So do a
Save shortcut in a tooltip ("(Ctrl+S)", "(Strg+S)", "(F11)"), ids containing `&DELETE`, `&SAVE`, `&RELEASE` or
`tbar[0]/btn[11]`, and every answer of a popup that is not No, Cancel, Close, Back, Help or Details.

Also refused: grid and tree double-clicks whose element or cell text holds a commit word (the cell text is content,
so other text runs), tree context-menu items and `menu select` paths that are not proven safe (every segment is
checked for commit words, the entry that runs must be proven safe, and the resolved menu text is checked again), and
`element fill` unless `--allow-fill` is given. Check boxes, radio buttons, tabs, combo boxes, selecting grid rows and
tree nodes stay allowed: they change the selection, not SAP data.

Exporting a list or grid to a file on this PC runs: the ALV Export menu (`&MB_EXPORT`) with Spreadsheet (`&XXL`),
Local File (`%PC`) or Download, the classic list's "List > Export > Spreadsheet" and "System > List > Save > Local
File" (and the German Tabellenkalkulation, Lokale Datei, "Sichern > Lokale Datei"), and the answers of their popups.
A popup counts as the export's own only by what the popup itself shows: the program of its dynpro (SAP GUI's session
info while the popup is active) and its own controls. The file dialog and "Export as" take their titles from the
program that calls them, so for those two the title proves nothing and is not checked. "Save list in file" is SAPLSPO5,
SAP's general list-choice popup that any program may call with its own title and options, so it needs its title too,
and none of its options may name a commit (read on A4H, 2026-12-23):

| Popup | Proof |
|---|---|
| File dialog ("Save File", any title) | program SAPLSFES, with `usr/ctxtDY_PATH` and `usr/ctxtDY_FILENAME` |
| Export as (any title) | program SAPLSALV_GUI_CUL_CONFIGURATION, screen 1000 or 1500, the file name `…SAPLSALV_GUI_CUL_EXPORT_AS:0512/txtGS_EXPORT-FILE_NAME`, and the destination, which must read Local / Lokal |
| Save list in file / Liste in Datei sichern | program SAPLSPO5, the format options `…SAPLSPO5:0150/radSPOPLI-SELFLAG[n,0]`, none naming a commit |
| Select Spreadsheet / Tabellenkalkulation auswählen | the title, with `usr/radRB_OTHERS` or `usr/cmbG_LISTBOX` (this older dialog was not seen on A4H) |

Their answers run: Continue/Weiter, Generate/Erzeugen, Replace/Ersetzen, Extend/Erweitern, OK and Enter, and on
"Export as" also Export to… / Exportieren in… (Shift+F8). Send, Office and Business Workplace stay refused, and so does
the old "Export list object to XXL" popup.

A refusal for something nothing proves safe has the rule `unclassified:<label>`. `--guard legacy` (or
`FAIRYFLY_GUARD=legacy`) restores the deny list in use before 2026-12-17 (English words only, everything else allowed)
for now; it will be removed. A double-click can still start an application action that the guard cannot see, so
read-only mode is a strong guard rail, not a guarantee. SAP authorizations remain the real limit. See
[SECURITY.md](SECURITY.md#read-only-guard-mode-and-write-mode).

## Credentials and logon

SAP logon data lives in the Windows Credential Manager under `fairyfly:<name>` (user, client, language and password).
The password is never listed or printed.

~~~powershell
fairyfly credentials set Bigfox --user DEVELOPER --client 001   # prompts for the password (or --password-stdin)
fairyfly credentials list
fairyfly credentials delete Bigfox
fairyfly credentials import-env old.env --connection Bigfox --delete-file   # migrate a legacy plaintext file
~~~

After importing a plaintext file, change the SAP password: the old one was on disk. `credentials set` and
`import-env` need a console or piped stdin (`CREDENTIALS_PROMPT_UNAVAILABLE` inside `batch`). They are allowed under
`--read-only` because they do not touch SAP, and they are audited.

Change a stored password only with `credentials set`, not in the Windows Credential Manager window: that window rewrites
the entry without fairyfly's client and language. Login (also automatic login) refuses an entry without user or
three-digit client with `CREDENTIALS_INCOMPLETE` before it fills the logon screen; `credentials list` marks such
entries with `warnings`, and `doctor` reports them as `saved_credentials`. Repair with
`fairyfly credentials set <name> --user <USER> --client <CLIENT>`.

`session login [--connection <id>]` logs on to an open logon screen with credentials from exactly one source:

- `--credential NAME`: a stored entry;
- no flag: the stored entry named like the saved connection;
- `--credentials-stdin`: `Username`, `Password`, `System ID` and optional `Language` and `New Password` lines,
  colon-separated;
- `--credentials-file PATH` (deprecated, prints a warning).

The result reports `credential_source` and warnings, never the password.

`session launch <entry> --login [--credential NAME]` launches, waits for the session and logs on through the
scripting API. If the launch worked but the logon failed, the logon error is returned with `connection_open: true`
and the connection stays open. Logon is allowed under `--read-only` because authentication changes no business data.

`--multiple-logon fail|keep|end|terminate` (on `session login` and `session launch --login`) decides what happens when
SAP shows "License Information for Multiple Logons":

| Value | Effect |
|---|---|
| `fail` (default) | Leave the dialog open and return `LOGON_NOT_COMPLETED` with `reason: multiple_logon_dialog` |
| `keep` | Continue without ending the other logons |
| `terminate` | End the new logon (`MULTIPLE_LOGON_TERMINATED`) |
| `end` | End the user's other logons (unsaved data there is lost); refused under `--read-only` |

## Audit trail

Every command, and every line of a `batch`, adds one JSON record to `%USERPROFILE%\.fairyfly\audit\YYYY-MM.jsonl`
(UTC month). It is on by default.

- Recorded: timestamp, process id, command, redacted arguments, connection, SAP system, client, user and transaction,
  read-only flag, batch line, status, error code, exit code and duration.
- Never recorded: error messages, screen content, cell values, passwords and other secrets (secret-looking option
  values and `element fill` values are replaced by a placeholder), the Windows user name and the host name. Search
  terms are kept.
- Control: `--no-audit`, `--audit-required` (fail with `AUDIT_UNAVAILABLE` when the file cannot be written),
  `FAIRYFLY_AUDIT=0|off|required`, `FAIRYFLY_AUDIT_FILE=<path>`, and for `fairyfly mcp` also `audit.*` in `mcp.yaml`.
  On/off and the file: flag > environment > `mcp.yaml`. "Required" is monotonic: once `--audit-required`,
  `FAIRYFLY_AUDIT=required` or `audit.required: true` asks for it, no disable switches it off. The record is written after the
  command ran: `AUDIT_UNAVAILABLE` does not mean the action did not happen, so do not retry it blindly.
- A write failure prints one warning and never breaks a command, unless audit is required.
- The file is append-only by convention, not tamper-proof: any process of the same Windows user can edit it.
- Retention: kept forever unless `audit.retention_days` is set (see below).

### Audit retention

By default fairyfly never deletes its audit trail. `audit.retention_days: N` in `mcp.yaml` (or
`FAIRYFLY_MCP_AUDIT_RETENTION_DAYS=N`, or `fairyfly mcp --audit-retention-days N`; flag > environment > `mcp.yaml`,
`0` or unset = keep forever, otherwise 7 to 36500: smaller values are refused so a typo cannot empty the trail) deletes whole monthly files of
`%USERPROFILE%\.fairyfly\audit\` once their newest possible record is older than N days:

- a file `YYYY-MM.jsonl` (and the migration's `YYYY-MM.migrated.jsonl`) goes when its UTC month ended more than N days
  ago **and** it was last written more than N days ago (a long-running process started in that month may still have
  appended to it). Records are never removed from a file, a file is deleted whole or not at all, so a record can be
  kept up to a month longer than N days.
- never the current month, never the file the process itself appends to, never other files in the folder, never a
  custom audit file (`FAIRYFLY_AUDIT_FILE`, `audit.file`: rotate that one yourself).
- never while the data directory move is pending, failed or running (its lock and staging folder,
  [DATA_DIR.md](DATA_DIR.md)); the next run tries again.
- never a symbolic link, junction or other reparse point (never followed, so its target is never deleted).
- never when the clock is more than 40 days past the newest trail file (a wrong system date or a restored VM would make
  everything look expired); the run logs why and writes no record.
- never a file another process has open: on Windows the delete needs exclusive access, so a file an older fairyfly,
  an editor or a log shipper holds open is kept, logged and retried at the next run.
- who prunes: the long-running processes, at their start and then once a day: `fairyfly mcp` (stdio, `--http`,
  `--tray`) and `fairyfly link run` (also `--tray`). The link reads only `audit.retention_days` from `mcp.yaml`
  (or `FAIRYFLY_MCP_CONFIG`) and `FAIRYFLY_MCP_AUDIT_RETENTION_DAYS`; when the file or the value is invalid it keeps
  everything and logs why. One-shot CLI commands never delete anything.
- write before delete: before the first file goes, an `audit.prune_intent` record lists `prune_candidates`; when it
  cannot be written, nothing is deleted.
- every run that deleted (or failed to delete) a file then adds one record to the trail itself: `cmd: "audit.pruned"`,
  `audit_source: "retention"`, `retention_days`, `pruned` (the file names, never their content) and, when a delete
  was refused, `prune_failed` with `status: "error"`, `error_code: "AUDIT_PRUNE_INCOMPLETE"`. With the audit trail
  switched off the retention still applies and the file names go to the log only.
- a required audit trail (`--audit-required`, `FAIRYFLY_AUDIT=required`, `audit.required: true`) honours an explicit
  retention too (the decision belongs to the customer's IT), but prunes only while the trail can be written, so every
  deletion is recorded. **There is no managed (machine/policy) configuration layer**: `mcp.yaml` and the environment
  are the user's own, so a retention the user sets also prunes a trail the organisation requires. `fairyfly mcp
  doctor` warns (`audit_retention`) when both are set; collect the trail centrally if it must outlive the desktop.
- invalid values are refused like any other key: `CONFIG_INVALID_VALUE` in `mcp.yaml` (the server does not start),
  `CONFIG_FLAG_INVALID` for the flag, `CONFIG_ENV_INVALID` (a warning, the variable is ignored) for the environment.

Recommendation for IT: leave it unset when the desktop trail is collected centrally and a central system keeps it
(the copy there is the evidence, the local one is only a buffer: then a short local retention such as `90` is fine
once forwarding is verified). Without central collection, set it to the retention your audit or works-council
agreement requires for activity logs (for example `400` for "one year plus the annual review"); it is personal data
of the SAP user (who did what, when), so "forever" needs a reason. Set it per machine with Group Policy or Intune
through `FAIRYFLY_MCP_AUDIT_RETENTION_DAYS` (user environment) or a managed `mcp.yaml`, and check it with
`fairyfly mcp config show`.

~~~powershell
Get-Content $env:LOCALAPPDATA\fairyfly\audit\2026-10.jsonl | ConvertFrom-Json |
  Select-Object ts, cmd, status, error_code, duration_ms
~~~

## Environment variables

Switches (`FAIRYFLY_READ_ONLY`, `FAIRYFLY_PROBE_ALL`, `FAIRYFLY_DIAG`) are on for `1`, `true`, `yes` or `on` in any
case, ignoring surrounding spaces; `FAIRYFLY_UPDATE_CHECK` is switched off by `0`, `false`, `no` or `off`. The audit
trail is switched off only by `FAIRYFLY_AUDIT=0` or `off` (any case, no other words: turning it off must be deliberate)
and made mandatory by `required`. Every part of fairyfly (CLI, MCP server, session workers, setup, cloud link) reads
them the same way.

| Variable | Effect |
|---|---|
| `FAIRYFLY_READ_ONLY=1` | Read-only guard for every command; hard cap for the MCP server |
| `FAIRYFLY_GUARD=legacy` | The read-only guard's old deny list instead of the fail-closed rules (temporary) |
| `FAIRYFLY_AUDIT`, `FAIRYFLY_AUDIT_FILE` | Audit trail on/off/required and its path |
| `FAIRYFLY_MCP_AUDIT_RETENTION_DAYS` | Delete monthly audit files older than this many days (`mcp`, `link run`; [Audit retention](#audit-retention)) |
| `FAIRYFLY_SCREEN_READER=auto\|bulk\|legacy` | How `screen read` gathers the screen |
| `FAIRYFLY_PROBE_ALL=1` | Exhaustive control probing (as `--probe-all`) |
| `FAIRYFLY_MCP_*` | MCP server configuration ([MCP_TRAY.md](MCP_TRAY.md#yaml-config)) |

## Migrating from the flat commands

The noun/verb tree (first released as 0.2.0, before the switch to calendar versions) replaced the flat command
names without aliases. Old names fail with the normal "not expected" error, and old `sap_*` MCP tool names are
unknown tools. Every command kept its options and behavior; only its path changed. The mapping is defined in
`src/command_table.cpp`.

| Old command | New command |
|---|---|
| `list` | `session list` |
| `attach` | `session attach` |
| `launch NAME` | `session launch NAME` |
| `login` | `session login` |
| `disconnect` | `session disconnect` |
| `connections` | `connection list` |
| `screen read` / `screen find` / `screen capture` | unchanged |
| `screen menu` | `menu list` |
| `screen menu --select PATH` | `menu select PATH` (positional) |
| `get` | `element get` |
| `click` | `element click` |
| `fill` | `element fill` |
| `press_f4` | `element f4` |
| `send-key KEY` | `key send KEY` |
| `close` | `popup close` |
| `tcode CODE` | `transaction start CODE` |
| `credentials list\|set\|delete\|import-env` | unchanged |
| `doctor`, `batch` | unchanged |
| `serve [options]` | `mcp [options]` |

What changed with it:

- `batch` lines use the new paths (`["element","click","wnd[0]/usr/btn[1]"]`). `mcp` inside `batch` returns
  `MCP_UNAVAILABLE` (formerly `SERVE_UNAVAILABLE`).
- The audit `cmd` field holds the space-joined path (`element click`, `transaction start`; formerly `click`, `tcode`).
  Server lifecycle records use `cmd: "mcp"` (formerly `serve`). Queries over old and new files need to match both.
- Hints in error results name the new commands. JSON result fields did not change.
- MCP tools are named `gui_` plus the command path; tool arguments did not change. Claude Code shows them as
  `mcp__fairyfly__gui_*`, so permission rules that mention `mcp__fairyfly__sap_*` must be updated, and `gui_batch`
  items must use the new names. MCP client configs must launch `fairyfly.exe mcp` instead of `serve`.

| Old tool | New tool | Old tool | New tool |
|---|---|---|---|
| `sap_sessions` | `gui_session_list` | `sap_get` | `gui_element_get` |
| `sap_attach` | `gui_session_attach` | `sap_click` | `gui_element_click` |
| `sap_launch` | `gui_session_launch` | `sap_fill` | `gui_element_fill` |
| `sap_login` | `gui_session_login` | `sap_press_f4` | `gui_element_f4` |
| `sap_disconnect` | `gui_session_disconnect` | `sap_send_key` | `gui_key_send` |
| `sap_connections` | `gui_connection_list` | `sap_close_popup` | `gui_popup_close` |
| `sap_screen_read` | `gui_screen_read` | `sap_tcode` | `gui_transaction_start` |
| `sap_screen_find` | `gui_screen_find` | `sap_credentials_list` | `gui_credentials_list` |
| `sap_capture` | `gui_screen_capture` | `sap_doctor` | `gui_doctor` |
| `sap_menu_list` | `gui_menu_list` | `sap_batch` | `gui_batch` |
| `sap_menu_select` | `gui_menu_select` | | |
