# Changelog

## 2026.12.25.1

- SAP GUI's box for an ABAP session the administrator closed ("A4H: SAP system message: ABAP session was closed by the
  system administrator", seen live after SM04 "Log Off User") counts as a broken connection (`SAP_CONNECTION_BROKEN`);
  fairyfly ran into the stale screen before. The error quotes the box's second line when the first only introduces
  it ("A4H: SAP system message: ABAP session was closed ...").

## 2026.12.25

- Crew review of 2026.12.24's dead-connection and audit-trail changes:
  - With several connections to the same SAP system open (two clients, two logons), SAP GUI's unowned box that names
    only the system ("A4H: auto logout ...") can belong to any of them: it no longer blocks, or marks broken, the
    healthy ones. Owned boxes and boxes naming the host still count.
  - `SAP_CONNECTION_BROKEN` suggests logging on again first; `gui_session_restart` ("Restart SAP GUI") says that it
    closes every SAP GUI window on the desktop and is meant for a broken connection too, only with the person's
    agreement. The session listing probes SAP GUI's dialogs once, not once per session.
  - `transaction start` reports another blocking dialog as `blocked_by` {code, dialog} (it was a bare code) with its
    hints. A `key send` that changed nothing looks for a late broken-connection box too (`error.key`).
  - `doctor` warns about sessions whose connection is gone, and about SAP GUI's system error box of any system.
    The endpoint owner's session listing keeps `connection_broken` and `blocked_by.code`.
  - Audit trail: a fill claims only what SAP took. On the same screen the values are read from SAP (padding ignored);
    after SAP moved to another main screen the entered values count, also when the next screen reuses a field id; a
    popup on top or a screen not read completely claims nothing. A field filled twice records its last value; a
    failed password fill claims no change; the key is named only when it was pressed; `@main/` ids are resolved.
    Fills inside `gui_batch` are recorded too (not for a batch with `stop_on_error: false`).

## 2026.12.24

- A session whose SAP connection is gone is reported as such. SAP GUI 8.00 shows its "A4H: auto logout (maximum
  user idle time exceeded)" box without an owner window and names the system, not the host: fairyfly took it for an
  unrelated dialog, so actions ran into the stale screen and `gui_transaction_start` answered
  `TRANSACTION_NOT_STARTED`. Such a box (also "connection to partner broken" naming the system ID) now gives
  `SAP_CONNECTION_BROKEN` with a `gui_session_restart` hint, as does SAP GUI's system error box of the session's
  system ("A4H: application server shutdown ... detailed error description?", seen after an instance restart); a transaction start that changed nothing looks for it
  again after the call (`error.replaces`), and `gui_session_list` marks the session (`connection_broken`,
  `blocked_by`).
- Audit trail: a fill records every field it entered, also a `fields` fill and one whose `then_key` moved SAP to the
  next screen (it recorded no change, so the gateway's process map named the step by its technical field id). The
  new value is then the one the successful call entered; masking is unchanged. Fill descriptions name the screen
  the fields were on and the key pressed after them.
- An ended SAP session no longer blocks every later call with `SESSION_TARGET_CHANGED` until fairyfly restarts
  (#171). A remembered default whose session ended is forgotten: with automatic SAP startup the same call prepares
  a session as a freshly started fairyfly would (system, client and user still checked), without it the matching
  `SAP_AUTOSTART_*` code comes, several open sessions give `MULTIPLE_SESSIONS`, and a plain stdio server answers the
  new `SESSION_GONE` with a hint. One matching open session is re-attached as before; a session replaced by another
  live one still gives `SESSION_TARGET_CHANGED`; an explicit `connection` is never replaced.
  `gui_connection_list cleanup=true` also forgets remembered targets of removed connections.
- Audit trail: step record v2. Each recorded step carries the screen before and after it (transaction, program,
  dynpro, popup on top, title) as far as SAP GUI reports it, read on the main thread without walking the screen.
  The gateway's Process Explorer groups runs by it and never keeps the title. libffl synced from fairyfly-gateway
  00968a4; docs/LINK.md.

## 2026.12.23

- Cloud link: with the strict read-only guard the link announces that this desktop judges popup answers itself
  (libffl `local_judges_popups`, gateway #408), so a read-only grant can answer the export's popups (Continue,
  Generate, Export to...) while fairyfly still refuses every popup answer that commits. Not under `--guard legacy`.
- libffl synced from the gateway (6ba5185).
- Attaching a SAP session that another fairyfly process already uses (a CLI `session attach`, the tray, the link,
  a second MCP client) no longer breaks that process's default connection with `SESSION_TARGET_CHANGED`. The saved
  connection keeps its identity when it is the same SAP session (server session key) with the same system, client
  and user; any other change still gives it a new one.
- Tray menus: the greyed-out version line now sits below "Check for updates (console)".
- libffl from the gateway's main (7c8ef53): the `LOCAL_WRITE_MODE` refusal now says "restart fairyfly with
  `--read-only` (or `FAIRYFLY_READ_ONLY=1`)" instead of "without --allow-write" (gateway #406). Only the standalone
  `ffy-link` next to a local MCP server answers it; the desktop's own link applies read-only per call.

### Screen reads send only the changes

- A repeated `gui_screen_read` of the same screen (window, transaction, title, program, screen number) answers only
  the changed, added and removed elements by id, grid rows and tree nodes (`changes_only`, default true; false for
  the whole screen). Values SAP set, not the caller, are marked `set_by_sap`; fields that only switched editable are
  folded. The first read, a new screen or a mostly changed one is answered whole. Per caller and connection, in
  memory, last three reads.
- Screen reads name the dynpro: `program` and `screen_number`.

### Trees by path, grid toolbar menus, table control rows

- `element click --tree-path "A > B > C"` (MCP `gui_element_click` `tree_path`) finds a tree node by its texts and
  opens the folders on the way; ambiguous or missing segments return the candidates.
- A tree double-click that changes nothing is retried on the node's item (`DoubleClickItem`, `ClickLink` for links).
- Tree nodes inside collapsed folders are marked `hidden` in `screen read` and left out of the markdown.
- Grid toolbar menu buttons: `--menu-item` on `.../shell/btn_<ID>` opens the dropdown and selects the entry.
- Table controls: `--row N` selects the absolute row, scrolling it into view.
- Grid reads report `grid_held` when the grid does not scroll to the requested rows.

### Blocked sessions, popups and hidden buttons

- Actions refuse with `SAP_CONNECTION_BROKEN` when SAP GUI shows its native "Connection to partner ... broken" box
  (scripting keeps returning the stale screen), with `SAP_GUI_SECURITY_PROMPT` while SAP GUI Security asks about a
  script, and with `SAP_GUI_DIALOG_BLOCKING` for any other native dialog of the session. `doctor` adds the check
  `sap_gui_dialogs`.
- Actions on a window below an open modal popup refuse with `POPUP_OPEN` instead of being silently ignored by SAP.
- `screen read` lists toolbar buttons SAP GUI moved behind "More" (`hidden_toolbar_buttons`) and, while a popup is
  open, the screen it sits on (`main_screen`).

### The read-only guard fails closed

- Exporting a list or grid to a local file still runs under `--read-only`: the ALV Export menu with Spreadsheet,
  Local File or Download, the classic list's "Save > Local File", and the answers of the export's own popups, including
  the "Export as" dialog of current SAP GUI. A popup counts as the export's own only by its program and its own
  controls (the file dialog SAPLSFES with its path and file name, for example), in English and German alike, and
  "Export as" only when its destination reads Local.
  See docs/CLI.md.
- With `--read-only` and in the MCP server's read-only mode, a button, menu entry, toolbar button or key now runs
  only when something proves it safe: a standard key or toolbar position, a safe ALV function code, a safe word in
  the session's logon language (English or German), or a screen whose title says it only displays. Before, the guard
  refused only English deny words and allowed everything else, so German buttons such as Sichern or Buchen ran.
- Commit words in English and German and Save shortcuts in tooltips ("(Ctrl+S)", "(Strg+S)", "(F11)") always refuse,
  whatever the logon language. F8 and Execute run only on report selection screens; F7 is no longer allowed by
  default; Ctrl+F (find) is.
- Refusals of unproven actions carry the rule `unclassified:<label>`. `--guard legacy` / `FAIRYFLY_GUARD=legacy`
  restores the old deny list for now.
- A standard toolbar position is judged as its function key: one that is not safe runs only when its own label
  proves it, never because the screen only displays. The display-screen rule covers plain buttons only, not menus,
  hotspots or grid function codes.
- Hotspot and list labels (a click sends F2) are judged like buttons: a classic list line or an F4 list entry is
  refused unless its text proves it safe, as `key send F2` already was.
- Popup answers dismiss only when every word of them does ("Cancel", "Nein"; not "Close period"). Commit words now
  include sending, printing, scheduling, transfer, completion and billing verbs (EN/DE). F8 and Execute on a
  selection screen are refused when the title names a commit ("Belege buchen").

## 2026.12.08

Easy start (owner decision 2026-12-08): starting with fairyfly needs no extra switches. New defaults:

- **Changes without asking are the organisation's choice for the cloud link.** At sign-up the organisation chooses
  "changes without asking" (the gateway's approval "auto", signed into each call as `grants.approval` and pushed as
  `LinkPolicy.changes_without_asking`; libffl vendored from the gateway's main, commit f0f095c). Then "Allow changes in SAP" in the link tray counts as
  on as long as the person at the PC has not chosen: the tray shows "Allow changes in SAP (on: set by your
  organisation)". The person's own choice (`link_allow_changes` "1" or "0", written when they switch it) always wins,
  so they can switch asking on; the administrator's "Always ask at the desktop" wins over everything; `--read-only` /
  `FAIRYFLY_READ_ONLY=1` refuse every change. An organisation that did not choose it, and every older gateway, keep
  asking at the desktop as before.
- **Local MCP servers start in write mode.** `fairyfly mcp`, `mcp --http` and the MCP tray no longer start read-only.
  Trade-off: an AI assistant connected to a local server can change any data the SAP user may change, without a
  question at the desktop. Turn it back off:
  - cloud link: untick "Allow changes in SAP" in the link tray (every change asks), or an administrator sets
    "Always ask at the desktop" in the fairyfly web app (always wins);
  - local MCP: `--read-only`, `mode.read_only: true` in mcp.yaml, the MCP tray's "Read-only mode" (now remembered
    across tray restarts, tray setting `mcp_read_only`), or `FAIRYFLY_READ_ONLY=1` (hard cap, also for the link).
- **SAP starts and logs on by itself.** "Allow automatic SAP startup" is on when it was never set (an explicit off
  stays off); headless commands, `fairyfly mcp` and a console `link run` start SAP unless they run with the new global
  flag `--no-sap-startup`. Turn it back off: untick "Allow automatic SAP startup" in either tray (ticking it again
  still asks), or `--no-sap-startup`. Over the link the gateway administrator must still allow startup.
- **Missing details are asked in a window, once.** In the MCP tray and the cloud link (also a console `link run`; not
  stdio or headless): `SAP_AUTOSTART_DEFAULT_MISSING` opens a window that lists the SAP Logon entries
  (`%APPDATA%\SAP\Common\SAPUILandscape.xml` with its local includes, else `saplogon.ini`; the only one preselected,
  another name can be typed) and saves the choice as `fairyfly session default NAME` does; missing or incomplete SAP
  logon details of that system during the automatic login (`CREDENTIALS_NOT_FOUND` / `CREDENTIALS_INCOMPLETE`) open a
  window for client, user, password and language, stored as `fairyfly credentials set NAME` does (Windows Credential
  Manager). The startup then continues. The password is never logged, put into a result or sent to the assistant or
  the cloud; with SSO nothing is asked. Only the local default connection, one window at a time, closed after 45 s
  without an answer (the call keeps its error code and says "answer the window on the desktop, or run <command>"),
  one window per call (a concurrent call is told at once that another window is open), and after a declined,
  unanswered or cancelled window none of that kind for 2 minutes (per process). Only for callers at this desktop
  (the link, loopback HTTP), never for a remote HTTP token or a multi-owner endpoint. A transport deadline while a
  fairyfly window is open answers `CALL_TIMEOUT` with "answer the fairyfly window", not `SAP_SERVER_NOT_RESPONDING`.
  `allow_sap_startup` is on only when absent or "1"; an unreadable `link_allow_changes` counts as off (asks).
  `CREDENTIALS_*` errors name the credential in `error.connection`; the `CREDENTIALS_NOT_FOUND` suggestion now carries
  `--user <USER> --client <CLIENT>` (without them `credentials set` refuses).
- **SAP GUI Scripting fix from the tray.** The link and MCP trays (at start, and when a call fails with `NO_SESSIONS`,
  `SAP_LOGON_NOT_RUNNING` while SAP Logon runs, `SAP_STARTUP_NOT_READY` or `SESSION_NOT_READY`) detect that client
  scripting is off or that SAP GUI's "Notify when a script attaches / opens a connection" pop-ups are on, and ask
  "Turn on SAP GUI Scripting for your Windows user and switch off the two warnings?" (No after 45 s). Yes writes HKCU
  `UserScripting=1`, `WarnOnAttach=0`, `WarnOnConnection=0`, never HKLM; restart SAP Logon afterwards. A machine where
  IT switched scripting off (HKLM) is reported, not changed; the Store build shows the steps in SAP Logon instead. The
  SAP server must still allow scripting (`sapgui/user_scripting`, SAP Basis). A No at a tray start is remembered
  (`sap_scripting_offer_declined`). The doctor's `client_registry` check now counts missing warning values as on
  (SAP's default).
- **Pair from the tray in a window.** The link tray's "Pair with the fairyfly cloud..." / "Pair again..." and the MCP
  tray's "Connect to cloud..." open a window instead of a console: the service address prefilled with
  `https://fairyfly.io`, the QR code, the code and the number, and a Yes/No account check (No is the default and saves
  nothing). It closes once paired and the link starts by itself. `fairyfly link pair` in a console keeps working.
- **Every refusal says what to do next**, in plain words: `SAP_AUTOSTART_*`, `SAP_LOGIN_REQUIRED`, `CREDENTIALS_*`,
  `NO_SESSIONS` / `SAP_LOGON_NOT_RUNNING` and the read-only refusals (`READ_ONLY_REFUSED`,
  `TOOL_UNAVAILABLE_READ_ONLY`: who switched read-only on and how to switch it back; a read-only HTTP token is named as
  the cause). The MCP server instructions no longer say read-only is the default.

Compatibility: no error code changed. `--allow-write` (`mcp`, `link run`), `mode.allow_write` and
`--allow-sap-startup` are still accepted and have no effect. `--read-only --allow-write` is no longer refused
(read-only wins), and `mode.read_only: true` with `mode.allow_write: true` in one mcp.yaml is a `CONFIG_CONFLICT`
warning instead of an error. A desktop that never touched the two tray switches gets the new behaviour on update.
libffl's `LOCAL_WRITE_MODE` text still says "restart fairyfly without --allow-write" (vendored; a gateway follow-up).

## 2026.11.25

SAP GUI gaps found while an agent wrote an ABAP report in SE38 (#158):

- `gui_element_fill` writes the ABAP editor (the source code-based editor of SE38/SE24/SE80, GuiShell `AbapEditor`):
  the whole source is replaced, read back and compared (`FILL_NOT_APPLIED` when it differs). In display mode it is
  refused with `ELEMENT_READ_ONLY` (the control would take text that SAP drops). Other GuiShell controls answer
  `UNSUPPORTED_CONTROL` instead of a bare `EXCEPTION`.
- Combo box and radio button fills read the result again after the write: choosing an entry rebuilds the screen and
  the old control answered nothing, so fills reported an empty `key` or no `selected`. A combo box that does not show
  the written key is `FILL_NOT_APPLIED`, not success.
- A screen read with tabs on a popup with a nested tabstrip (SE38 > Utilities > Settings) no longer fails with
  `TAB_RESTORE_FAILED` and no data: nested tabs are read while their page is shown, every strip is put back outer
  first and checked, and a strip that still shows another tab answers the data with `tab_restore_failed` and a warning.
- Menu paths match without a trailing `...`/`…` (`Utilities/Settings...`); `MENU_ITEM_NOT_FOUND` names the failing
  segment, the entries there, the closest ones and the screen.
- `gui_screen_find` / `screen find --text-contains` finds controls by their visible text or tooltip.

Live check `tests/integration/sap_gui_gaps_live.ps1`.

## 2026.11.22.1

- A SAP GUI call that never returns (#155, second variant) is answered at its deadline instead of with a bare
  `CALL_TIMEOUT`: `SAP_SERVER_NOT_RESPONDING` when SAP GUI still reacts and waits for the SAP server (never restarted),
  `SAP_GUI_NOT_RESPONDING` with the reason when the frontend is frozen and may not be restarted, and `SAP_GUI_RESTARTED`
  when it was frozen and fairyfly ended it under the same rules as the hung-GUI restart; the next call prepares the
  session again. stdio, HTTP and the link. Live check `tests/integration/blocked_call_live.ps1`.

## 2026.11.22

- A hung SAP GUI (open, not busy, but ignoring input) is detected instead of reported as success (#155): `gui_key_send`
  and `gui_transaction_start` report `screen_changed`; three navigations in a row that change nothing give
  `SAP_GUI_UNRESPONSIVE` with the evidence. fairyfly first recovers without ending anything (Cancel to a native SAP
  dialog, close the popup, `/n`, F12; `SAP_GUI_RECOVERED`) and, only with automatic SAP startup allowed, for the local
  default, without a pending desktop approval and once per episode, ends this logon session's SAP GUI and prepares the
  session again (`sap_gui_restarted`, `unsaved_input_lost`). New MCP write tool `gui_session_restart` (scope
  `session.restart`) for the same restart on request. Live check `tests/integration/hung_gui_live.ps1`.

## 2026.11.15

- A saved logon credential without SAP user or client (editing a `fairyfly:<name>` entry in the Windows Credential
  Manager window drops the client) is refused with `CREDENTIALS_INCOMPLETE` and a `fairyfly credentials set` repair
  command before anything is typed into the logon screen. Automatic login used to fill an empty client and then fail
  with the misleading `SAP_LOGIN_GUARD_UNAVAILABLE`, which the tray's `link.log` now explains (the missing system,
  client or user, or the data directory). `credentials list` warns on such entries and `fairyfly doctor` has a
  `saved_credentials` check (counts only).
- Development builds are marked: a build not made from its release tag `vYYYY.MM.DD[.N]` shows `<base>-dev+<short commit>`
  (e.g. `2026.11.09-dev+268d4b9`) in `fairyfly --version`, the trays, `fairyfly doctor` (check and field `version`), the
  first line of the tray logs, the audit records, MCP `serverInfo` and the version the link reports to the gateway
  (Admin › Desktops). Releases, the MSI/MSIX package versions and the numeric file version are unchanged.
- Corporate proxies (on top of the Windows proxy settings of #149): fairyfly also reads the **browser proxy policies**
  of Edge and Chrome (`HKLM`, else `HKCU` `\Software\Policies\Microsoft\Edge` / `\Google\Chrome`: `ProxyMode`,
  `ProxyServer`, `ProxyPacUrl`, `ProxyBypassList`, the `ProxySettings` JSON policy, legacy `ProxyServerMode`) and
  Firefox (`HKLM\Software\Policies\Mozilla\Firefox\Proxy`, else the same under `HKCU` as the user's own setting, else
  `distribution\policies.json` of an install folder from HKLM / Program Files). The order: fairyfly policy > your
  fairyfly setting > `HTTPS_PROXY`/`NO_PROXY` (never while the fairyfly policy exists) > browser policy (Edge, Chrome,
  Firefox; `system` hands over) > Windows settings. A PAC script (or detection) of one of these that fails hands over to
  the next source, with a warning `PAC <url> failed (<reason>), using next source: <source>`. A browser policy's proxy
  server counts as explicit (Windows login, stored Basic); its PAC script follows the PAC trust rule; a `policies.json`
  that a non-administrator can change gets no credentials at all (warned), and one behind a link or junction is not
  read. `HTTPS_PROXY` therefore no longer overrides a proxy you set for fairyfly; it still overrides browser policies and
  the Windows settings, and its `user:password` goes only to its own route.
- New `fairyfly proxy show|set|test|reset`: modes Auto, Manual (`host:port` + exceptions), PAC (URL) and Direct, saved
  per user (`HKCU\Software\DataZoo\fairyfly\tray`, `proxy_*`). `proxy test` connects to the gateway through the route
  (HTTPS `GET /health` and the link's WebSocket upgrade), also for a setting not saved yet. IT can set and lock it:
  `HKLM\SOFTWARE\Policies\DataZoo\fairyfly` `ProxyMode`, `ProxyServer`, `ProxyBypass`, `ProxyPacUrl`
  (`PROXY_SETTING_LOCKED`). https:// and SOCKS proxies, credentials, control characters and non-http(s) PAC addresses
  are refused.
- Link tray: **Network / proxy...** opens a window with the mode, its fields, the route in plain words ("via ... from
  ..., Windows login: yes"), **Test connection**, Save and Cancel; locked ("Set by your administrator") under the
  fairyfly policy. A saved change (also from the CLI or a new policy) reconnects the running link at once, no restart.
- `fairyfly doctor` in a console has a `proxy` check (setting, route, source, trust, warnings, connection test;
  `PROXY_TEST_FAILED` warns); over MCP (`gui_doctor`) only `proxy: configured|direct|failing`, fast and without host
  names.
- Proxy error messages say `proxy from the proxy settings (fairyfly proxy show)` instead of `from Windows proxy
  settings`; the `proxy: <host> -> ...` log line is the route in plain words.

## 2026.11.09

- Local tokens with a T-code allowlist (`mcp token create --tcode`) refuse `gui_element_click` on the Save button
  (`tbar[0]/btn[11]`, in any window and id spelling) and on menu bar items (any id with an `mbar` segment) with
  `TCODE_DENIED`, also as a `gui_batch` item: the same two rules as the cloud gateway (fairyfly-gateway #251). The
  decision is libffl's own `check_call`, not a copy. `--allow-navigation` lifts both locally, as it lifts
  `gui_menu_select` and Ctrl+S; the gateway always refuses them under a transaction list.
- Cloud link (libffl synced from gateway v2026.11.08.4, including #251): the desktop applies the same click rules to
  linked calls under a transaction list, and refuses `gui_screen_capture` as a batch item.
- Filling a grid cell (`element fill` on an ALV grid) echoes the value the grid now shows instead of a fixed
  `[REDACTED]`. The row is read back after the edit and judged by the screen-read rules: credential-named columns
  (now also `PASSW`, `KENNW`, `XUBCODE`) and NAME/VALUE rows naming a credential stay redacted, and a row that cannot
  be read back, or whose anchor cell changed, gives `[REDACTED: could not verify ...]`. Password fields are unchanged.

## 2026.11.07

- New MCP tool `gui_batch_read`: up to 20 read-only tool calls in one round trip, with the step format of `gui_batch`
  (`include_result`, `bind`/`ref`, `expect`/`when`, `result_mode`). Its items may only be `gui_session_list`,
  `gui_screen_read`, `gui_screen_find`, `gui_screen_capture`, `gui_menu_list`, `gui_element_get`,
  `gui_credentials_list` and `gui_doctor`; screen reads must pass `no_tabs=true` (a named `tab` is refused too) and
  `gui_element_get` must not set `activate_tab`, since selecting SAP tabs is no read. Any other step (navigation,
  clicks, fills, keys, popups, menus, session or connection changes, nested batches) refuses the whole call with
  `BATCH_NOT_READ_ONLY` before any item runs. It is annotated read-only (`readOnlyHint: true`, `destructiveHint:
  false`), listed in read-only mode and needs the `batch` scope. `gui_batch` is unchanged and stays annotated
  destructive; its description points to `gui_batch_read` for reads. AI directories (Anthropic's Claude directory,
  OpenAI's) refuse one tool that mixes reads and writes.
- Cloud link (libffl from gateway #214, including #216): the link checks `gui_batch_read`'s steps like `gui_batch`'s
  (grants, screenshots, transaction lists, the same read-only and tab rules), and `gui_connection_list` with `cleanup`
  other than false counts as a change (it deletes connection files): it needs a write grant and the desktop's approval.

## 2026.11.06

- Microsoft Store package: the `fairyfly.exe` execution alias is declared by the Tray application (with
  `desktop4:SupportsMultipleInstances="true"`, which MakeAppx requires for a console alias) instead of a hidden `Cli`
  application with `AppListEntry="none"`, which Partner Center refuses as a "headless app". `fairyfly` in a terminal
  works as before; it now runs as `<family>!Tray`, the application whose toasts it already used. MSI and winget
  packages are unchanged.

## 2026.10.31.3

- Both tray modes ask for confirmation before enabling automatic SAP startup. Declining preserves the setting; disabling remains immediate, consistent with SAP writes.

- `screen read --compact` leaves out grid and table columns that are empty in every returned row and names them in one
  line (`_Columns empty in all rows hidden: STATE_INFO_DISP, ..._`; JSON/TOON: `hidden_empty_columns`). SM50's work
  process list now fits a console line per row. A paged read (`--offset` > 0 or `next_offset`) keeps every column, so
  all pages have the same columns. Output without `--compact` is unchanged.
- Windows consoles show SAP texts correctly: fairyfly switches the console's output code page to UTF-8 for its run (and
  restores it afterwards, also on Ctrl+C or when the window is closed, unless another program changed it meanwhile), so umlauts and non-breaking spaces no longer turn into mojibake such as `τá` in cmd.exe on
  code page 437/850. Screen-read text also shows SAP's non-breaking, narrow and zero-width spaces as plain spaces
  (HTML viewer pages, grid cells).
- Approval notification and window name filled fields by their screen label: "SE16 – fill Table Name, then press
  Enter", several "fill 3 fields (Order Type, Sales Organization, Distribution Channel)"; without a label the field
  name without its type prefix (`DATABROWSE-TABLENAME`), never the element id. The approval window's steps add the
  name: "Table Name (DATABROWSE-TABLENAME)", as do two fields with the same label. Labels are shown as one clean line
  (control, bidi and zero-width characters removed, at most 40 bytes) and read from the field's own window.
- `screen read --only buttons|fields|editable|f4_fields|tables`: the MCP tool's `only`, with the same values and
  meaning (dropped grids and trees under `suppressed`); MCP now runs the CLI through `--only`. The `--only-*` flags
  remain as the older spelling.

## 2026.10.31.2

- Place **Allow automatic SAP startup** directly below the SAP permissions checkbox in both tray modes, with normal checkbox styling. The status line remains first and bold.

## 2026.10.31.1

- CLI, MCP and link tasks can start the local default SAP session on demand using stored credentials or SSO.
- Tray modes share an off-by-default **Allow automatic SAP startup** setting; headless modes use `--allow-sap-startup`. Configure the local entry with `fairyfly session default NAME`.
- Link startup also requires the gateway administrator's signed permission. Disabled or unavailable startup returns instructions for correcting the local or gateway setting.
- Reuse authenticated sessions and matching login windows; recover closed automatically prepared sessions while preserving explicit targets, identities, scopes and leases.
- Failed or uncertain credential submissions are blocked per SAP account across callers and transports until verified recovery. Failed launches cannot repeatedly open extra windows.
- Startup batches stop before actions that require observing the newly prepared screen. Workflow instructions recommend starting with a compact screen read.

## 2026.10.31

- Microsoft Store package requires Windows 10 22H2 (10.0.19045) or later.
- MSI and Store package use separate toast activators, so approvals work with both installed.
- MCP tray: Restart right after Stop is no longer lost; the tray never reaches a destroyed server.


### Microsoft Store: Windows 10 22H2 or later

- The MSIX package's `TargetDeviceFamily` `MinVersion` is now 10.0.19045.0 (Windows 10 22H2) instead of 10.0.17763.0
  (Windows 10 1809): the Store offers fairyfly only on the Windows versions it is tested on. `MaxVersionTested` stays
  10.0.26100.0. The MSI and winget package are unchanged.
- CI: the manifest test checks `MinVersion` and that `MaxVersionTested` is not below it
  ([docs/MSIX.md](docs/MSIX.md)).

### Approval notifications: one toast activator per package

- The MSI and the Microsoft Store (MSIX) package now answer the notification centre through different COM classes:
  the MSI keeps `{DAAF1065-EF17-4CFF-B3D2-EFAF70594959}` (its Start-menu shortcut and HKCU registration), the Store
  package's manifest declares `{17C79966-EDD0-4906-9F80-49A822C45334}`. With one class for both, an MSI and a Store
  fairyfly installed side by side (or the MSI's tray and the Store's `fairyfly link run`) both registered it, COM gave
  an Approve/Deny click in the notification centre to either link, the other one dropped it (its nonce did not match)
  and the approval timed out (denied). Both values live in `src/include/tray/tray_contract.h`; `toast_identity()`
  picks the build's.
- `fairyfly-tray.exe -Embedding` (COM starting the activator's server) no longer opens the menu of a link tray that is
  already running. COM only starts it while no process holds the class, i.e. that tray's link has not run yet and has
  no question to answer.
- CI: the manifest test compares the manifest's CLSID with `kToastActivatorClsidMsix`, the MSI shortcut's with
  `kToastActivatorClsidMsi`, and checks that the two differ; unit tests check both parse and differ, and the quiet COM
  start. Clicking toasts with both packages installed is a VM check ([docs/MSIX.md](docs/MSIX.md)).

### MCP tray: Restart right after Stop is no longer lost

- In `fairyfly mcp --tray --http`, a Restart chosen while a Stop was still shutting the server down went to a server
  that no longer listened for it, and the tray stayed stopped. The runner now starts the server again once the stopped
  run has returned, as it already did for Start (`src/mcp/http_tray_runner.cpp`).
- Tests: the flaky "restart while stopped" unit test (failed once in CI on PR #131) waited for a flag that turns false
  before the server has returned; it now waits for the runner to hold no server, and a new test holds the server in
  its shutdown to cover the Restart in that window deterministically.
- The tray no longer reaches a destroyed server: `run_mcp_http` destroyed the server before the runner dropped its
  reference, so a status poll, Stop, Restart or "Allow changes" from the tray in that window used freed memory. The
  server now calls `HttpRunHooks::on_control_end` before it is destroyed and the runner drops it there, under its lock
  (crew review of #135; unit test with a fake that counts calls after the end).

## 2026.10.30.1

- Add compact references, guarded summary batches, and timing diagnostics for faster SAP workflows.
- Prefer bounded current/named-tab reads; document guarded F4 searches and page-only table filtering.
- Verify SE16 generated selection screens before accepting E4/035 notices; correct filtered row counts.
- Add an MSIX replacement helper and live SAP acceptance runners.


### Releases attach the unsigned Microsoft Store package (MSIX)

- `release.yml` has a job `build-msix`: from the tagged commit it builds the Store configuration
  (`FAIRYFLY_PACKAGE=msix`), runs the unit tests, checks `fairyfly --version` against the tag and packs the
  **unsigned** `fairyfly-<msixversion>.msix` (for example `fairyfly-2026.10.2900.0.msix` for `v2026.10.29`). The
  release attaches it next to `fairyfly.msi` and lists it in `SHA256SUMS`. The Store signs what is submitted, so the
  package is not Authenticode-signed by us (the job has no environment, no Azure login, no signtool and checks the
  package is `NotSigned`); the test-signed copy and its certificate of `build.yml` never go into a release.
- The release fails unless the package version is `msix_version.ps1` of the tag (`vYYYY.MM.DD[.N]` ->
  `YYYY.MM.(DD*100+N).0`) and strictly above the MSIX version of every earlier published release (Partner Center
  refuses a version that does not rise): `packaging/check_msix_version.ps1`, tested in
  `packaging/tests/Test-VersionScripts.ps1` with same-day `.N`, month and year boundaries.
- The packing steps moved into `packaging/msix/New-MsixPackage.ps1`, which `build.yml` (`build-windows-msix`) and the
  release both run. `build-windows-msix` also runs the release's MSIX version check as a dry run with the tag
  `v<fairyfly --version>` (the ordering against the published releases is a warning there); `build.yml` now has a
  read-only token. The release job checks the attached MSIX against the hash `build-msix` took.
- The MSI, its signing and the winget manifests are unchanged. [docs/MSIX.md](docs/MSIX.md#store-submission) says
  which release asset to upload in Partner Center.

### Approval notifications in the Microsoft Store package

- The Microsoft Store (MSIX) build shows the cloud link's approval toasts as the package's tray application,
  `DataZoo.fairyfly_73q587949tsjt!Tray` (from `GetCurrentApplicationUserModelId`), whose manifest declares the toast
  activator. It no longer writes the MSI's AUMID and COM registration to HKCU (they landed in the package's private
  hive, so a click on Approve/Deny in the notification centre could not reach the tray) and does not set the MSI's
  AUMID on its process. A Store build started outside its package shows no toast; the approval window asks. The MSI is
  unchanged.
- The link registers the toast activator as it starts, not at its first toast, so a click that makes Windows start the
  tray (`fairyfly-tray.exe -Embedding`) is delivered instead of waiting for a COM timeout.
- `fairyfly doctor` has a new check `approval_notifications` with the AUMID the toasts use (warn: a Store build without
  its package identity).
- CI: the manifest test compares the manifest's toast activator CLSID, COM server argument and application id with
  the code's (`src/include/tray/tray_contract.h`); the MSIX install check verifies the tray's AUMID with `Get-StartApps`
  and `fairyfly doctor`. Clicking a toast is checked by hand on a VM ([docs/MSIX.md](docs/MSIX.md)).

### Configurable local audit retention (audit.retention_days)

- New key `audit.retention_days` in `mcp.yaml`, with `FAIRYFLY_MCP_AUDIT_RETENTION_DAYS` and
  `fairyfly mcp --audit-retention-days` (flag > environment > `mcp.yaml`). Unset or `0` keeps the audit trail
  forever, as before; values other than 0 and 7..36500 are refused (`CONFIG_INVALID_VALUE`, `CONFIG_FLAG_INVALID`,
  `CONFIG_ENV_INVALID`).
- With N set, `fairyfly mcp` (every transport and the tray) and `fairyfly link run` delete whole monthly files
  `%USERPROFILE%\.fairyfly\audit\YYYY-MM.jsonl` (and `YYYY-MM.migrated.jsonl`) whose month ended and that were last
  written more than N days ago, at their start and once a day. Never the current month, the file being appended to,
  a custom audit file, a file another process has open (retried the next day), or during a pending data directory
  move. A required audit trail honours the retention too, but only while it can record it.
- Never links or reparse points, never when the clock is more than 40 days past the newest trail file.
- Write before delete: an `audit.prune_intent` record (`prune_candidates`) comes first; nothing is deleted when it
  cannot be written. `fairyfly mcp doctor` warns (`audit_retention`) when a required trail has a retention: there
  is no managed configuration layer, so a user-level retention also prunes a required trail.
- Every deletion is recorded in the trail itself: `cmd: "audit.pruned"`, `audit_source: "retention"`, the file names
  (never their content), `retention_days`, and `prune_failed` / `AUDIT_PRUNE_INCOMPLETE` for refused deletes.
  Recommendation for IT and details: [docs/CLI.md](docs/CLI.md#audit-retention).

### Data directory moved to %USERPROFILE%\.fairyfly (Microsoft Store on Windows 10)

- fairyfly keeps its per-user data in `%USERPROFILE%\.fairyfly` instead of `%LOCALAPPDATA%\fairyfly`: the audit trail
  (`audit\YYYY-MM.jsonl`), the logs (`logs\mcp.log`, `link.log`), `mcp.yaml`, the cloud link pairing (`link\`), saved
  connections (`sessions\`) and the `mcp setup` files (`mcp-setup.json`, `run\`, the exported certificate). The same
  for the MSI and the Microsoft Store package on every Windows version. `FAIRYFLY_DATA_DIR` moves it elsewhere;
  `FAIRYFLY_CACHE_DIR`, `FAIRYFLY_AUDIT_FILE` and `FAIRYFLY_MCP_CONFIG` still override their own file.
- Why: verified live 2026-10-29 on Windows 10 (19045), a Store-installed fairyfly's writes into a new folder under
  `%LOCALAPPDATA%` land in `%LOCALAPPDATA%\Packages\DataZoo.fairyfly_73q587949tsjt\LocalCache\Local\…`, invisible to
  Explorer, editors and admins and deleted on uninstall; the manifest's `ExcludedDirectories` only works on Windows 11.
  The user profile outside AppData is not virtualized anywhere.
- The first start of this version moves the old folder: it is copied to a staging folder next to the new one and
  renamed into place, under a lock shared by the tray and the CLI. The old folder is never deleted; it gets a note
  `MOVED-TO-USERPROFILE-.fairyfly.txt`. Audit records are merged record by record (none lost, none duplicated), an
  interrupted move starts over, an existing `%USERPROFILE%\.fairyfly` is never overwritten. A Store fairyfly also
  moves its package's private copy of the old folder. If the new folder cannot be written, the old data stays as it
  is and `--audit-required` fails closed with `AUDIT_UNAVAILABLE`. Details: [docs/DATA_DIR.md](docs/DATA_DIR.md).
- The move is retried until every old folder is merged (a Store package's private copy is merged at its first
  packaged start even when an MSI fairyfly moved first). The newest `link\state.json` wins when the old folders hold
  two pairings. Conflicts are printed, logged by the trays, recorded in `.data-dir.json`, and shown by `fairyfly doctor`
  (`data_dir`) and `link status` (`data_dir_conflicts`). After a failed move the link uses the old pairing for that run.
- No temp-folder or current-directory fallback for the data directory or the saved connections any more: without a
  profile (and, on Windows, without the Profile known folder) they fail closed (`DATA_DIR_UNAVAILABLE`,
  `AUDIT_UNAVAILABLE` when the audit trail is required).
- MSIX manifest: `virtualization:ExcludedDirectories` and the restricted capability `unvirtualizedResources` are
  removed (nothing fairyfly writes is under AppData any more); `runFullTrust` is the only capability left.
- The MSI's uninstall cleanup (`fairyfly-tray.exe --uninstall`) still removes registry values only, never the data
  folder (unit-tested).

### SAP Logon started after fairyfly: found at the next call; no embedded SAP GUI, no hanging GetObject("SAPGUI")

- Live 2026-10-28 (Windows 10, MSIX 2026.10.2800.0; the MSI behaves the same): the link tray started at Windows logon,
  before SAP Logon. Its first call found no SAPGUI entry in the running object table and fell back to creating an
  embedded `SapGui.ScriptingCtrl.1` inside the tray (`gui_doctor`: com_engine "initialized successfully"), and kept
  that engine for the life of the process: after SAP Logon was started and logged on, `gui_session_list` still saw
  0 connections, and every other process that asked for SAP GUI scripting (`fairyfly session list`, a VBScript
  `GetObject("SAPGUI")`) hung until the tray was killed; restarting SAP Logon did not help.
- fairyfly never starts a SAP GUI scripting engine of its own any more: the `SapGui.ScriptingCtrl` fallback is gone
  for every mode (CLI, stdio, HTTP, link). Without SAP Logon a call fails with `SAP_LOGON_NOT_RUNNING` (launch) or
  "SAP Logon (saplogon.exe) is not running on this desktop". `ComGuiApplication::set_embedded_fallback_allowed` and
  `mcp/sap_gui_hosting.h` are removed.
- SAP Logon is looked up again before every call (`AutomationEngine::refresh_application`, from
  `CommandRegistry::execute_active_command` and, before its checks, `CommandDispatcher::call_tool`): a tray or server
  started before SAP Logon finds it at the next call, and after SAP Logon was restarted the old GuiApplication and the
  session bound to it are released (COM identity of the GuiApplication changed) instead of being used forever.
- `doctor`/`gui_doctor` check `com_engine` now reports what is there at that moment: "SAP Logon is not running" (fail)
  when there is no SAPGUI entry, "SAP Logon is running, but its scripting engine is not available" when scripting
  does not answer, and passes only with SAP Logon's own scripting engine ("Connected to SAP Logon's scripting
  engine"). `active_sessions` is checked only then.
- COM apartment: each SAP GUI thread enters its single-threaded apartment once (`ensure_thread_apartment`, at the
  first SAP GUI call) and leaves it only when the thread ends. `ComGuiApplication` no longer calls
  `CoInitializeEx`/`CoUninitialize`, so dropping SAP Logon's objects never ends the apartment that other objects of
  the thread (the cached UI Automation instance of the HTML viewer reader) live in.
- Without SAP Logon, `session list`, `session attach` and every command on a saved connection answer
  `SAP_LOGON_NOT_RUNNING` (with a hint), and saved connections are kept instead of being pruned as dead; the doctor's
  `com_engine` check carries `code: SAP_LOGON_NOT_RUNNING`.
- A saved connection without a SAP server session key is no longer re-bound by its position (`/app/con[0]/ses[0]`)
  after SAP Logon was replaced inside a running tray or server: it is used only when the session there has the same
  SAP system, client and user as recorded, otherwise the call answers `SESSION_TARGET_CHANGED` ("attach the SAP
  session again").
- One SAP Logon lookup per MCP call, also for a whole `gui_batch` (link, stdio and HTTP dispatchers); the log says
  "SAP GUI scripting engine changed" only when SAP Logon was really replaced.

### Uninstalling the MSI ends the running fairyfly; `link status` follows the link process

- Live 2026-10-29 (Windows 10 19045): `msiexec /x` of the per-user MSI 2026.10.28 exited 0 and removed the files and
  the Run value, but the link tray (pid 2892) kept running from the deleted fairyfly.exe; `taskkill /im fairyfly.exe`
  without `/f` did not end it either. The Microsoft Store tray then started and ended by itself, because the orphan held
  the single-instance guard. The MSI's close step now runs the starter carried in the MSI itself (a Binary-table copy
  of fairyfly-tray.exe, so an upgrade does not depend on the old installed one) with the install folder: it asks the
  trays of that folder to quit as from their menu, waits up to 10 s and then terminates whatever of that folder still
  runs (fairyfly.exe and fairyfly-tray.exe, also `fairyfly mcp` for an assistant). A fairyfly.exe of another folder,
  such as the Store package, is not touched (not `util:CloseApplication`, which matches by file name only;
  `packaging/tests/Test-WxsClose.ps1`). CI installs the MSI, starts the tray and `fairyfly mcp`, uninstalls and checks
  that the tray was asked to quit, nothing of the folder still runs and a copy elsewhere still does. Each process is
  opened once; its executable is read from that handle and the same handle is waited on and terminated, so a pid
  reused in between is never touched. The close step runs on install and upgrade, not on a repair or modify.
- The trays treat `WM_CLOSE` (`taskkill` without `/f`) like their menu's Quit. It used to destroy only the hidden
  window, and the link ran on without a tray.
- A tray start that finds its single-instance guard held looks at the holder (its window, its executable): this
  installation's tray opens its menu as before; a tray whose fairyfly.exe no longer exists (an uninstalled MSI up to
  2026.10.28 left it running) is asked to quit and this start takes over, or names the PID to end in Task Manager when
  it does not quit within 10 s (when another tray of this installation wins the race, its menu opens); another
  installation's tray (MSI beside the Store package) is named in a message box
  and the log instead of the start ending without a word.
- Live 2026-10-29: with no fairyfly process alive, `fairyfly link status` printed `"link": "connected"`: it trusted the
  status file until its heartbeat was 60 s old (up to 75 s after the link died). The status file now also records the
  link's executable and start time, and `link status`, `link pause|resume` and the trays check that process: ended, or
  its pid taken by another program (another start time; the executable only decides when a start time is missing,
  so a renamed or updated exe still counts), means `"link": "not running"` at once, and `link status` adds `last_seen` (the
  state, time and pid the link last wrote). A live link whose heartbeat is stale (hung) still reads "not running" as
  before.

### Microsoft Store (MSIX): the package is built in CI, with the Partner Center identity

- The MSIX identity defaults to fairyfly's Partner Center product identity: `DataZoo.fairyfly`,
  `CN=05AB657A-5AC7-43BC-A7F1-92AAD620BCCC`, PublisherDisplayName `DataZoo` (package family name
  `DataZoo.fairyfly_73q587949tsjt`, Store ID 9N5TSPSX6Q0V). The three CMake cache variables stay overridable; the
  placeholders and their warning are gone.
- Logos for the package (`packaging/msix/Assets`: Square44x44, Square150x150, Wide310x150, StoreLogo), drawn by
  `assets/generate_icons.py` like the app icon.
- `packaging/msix/New-MsixLayout.ps1` stages the package layout from the MSI's own file list (`packaging/fairyfly.wxs`),
  so both installers ship the same files; it refuses a manifest executable the MSI does not ship, a missing build
  output and a missing logo (`packaging/msix/tests/Test-MsixLayout.ps1`).
- CI (`build-windows-msix`) packs `fairyfly-<msixversion>.msix` with `MakeAppx` (unsigned, for the Store submission;
  artifact `fairyfly-msix`) and a copy signed with a self-signed certificate made fresh per run whose Subject is the
  Publisher (artifact `fairyfly-msix-testsigned`, with the public `.cer`; for sideload tests only). It installs the
  test-signed package with `Add-AppxPackage`, runs `fairyfly` through the execution alias and removes it.
  [docs/MSIX.md](docs/MSIX.md) describes the sideload test on a VM and the later Store submission. Nothing is submitted
  to the Store, and the MSI is unchanged.

## 2026.10.28 (2026-10-28)

### Screen read: `only` says which read-only fields it left out; actions notice a replaced SAP session

- Live 2026-10-28 (SU01 Display Users, Logon Data tab): `gui_screen_read` with `tab=tabpLOGO only=fields` (and
  `no_tabs=true only=fields`) returned "Elements: 0" without a word, although the tab shows 26 read-only fields.
  The tab path filtered correctly: `only=fields` lists changeable input fields (ERR-073: read-only captions are not
  inputs), and a display screen has none. `only=fields` and `only=editable` now report the read-only fields they
  dropped in `suppressed` (`read_only_fields`, `read_only_field_ids`, counted once across the top level and the
  tabs) with a note in Markdown and JSON: "4 read-only field(s) not included with only=fields; use no filter ...".
  `no_tabs` keeps its meaning (do not select the other tabs); the selected tab's page is part of the base read.
  `read_only_field_ids` lists at most 50 ids (`read_only_field_ids_truncated`; the count stays complete).
- Live 2026-10-28: connection 1 was saved for `/app/con[0]/ses[0]`; SAP was ended and logged on again. `gui_key_send
  enter` then reported success (5 ms, no effect) and only the next `gui_screen_read` noticed that connection 1 had
  closed. Every state-changing action (key, transaction, click incl. grid/tree, fill, F4, popup close, menu select;
  `fields` with `then_key` once per call) now reads the SAP server session key at the saved path after the action:
  a readable key that differs from the saved one gives `SESSION_CHANGED` (outcome unknown, read the screen before
  repeating, never retried on another session; the action's own answer is kept as `action_result`); an unreadable
  key (a round trip or a logoff in progress) keeps the result with `session_check: "inconclusive"` and a warning; a
  session that is gone (the action may have closed it, `/nex`) keeps the result and adds `session_closed`. A session
  replaced before the action was already refused (INVALID_CONNECTION) by the key check of the connection lookup.
  Reads and actions on a replaced default connection re-attach alike
  (unit-tested with the fakes; not yet verified live).

### Cloud link: a call SAP GUI does not answer is named, and the diagnostic tools no longer wait behind it

- Live 2026-10-27: `gui_screen_read` (SU01, tab `tabpLOGO`) never returned because SAP GUI stopped answering
  scripting. Every later call, also `gui_doctor` and `gui_session_list`, waited 126 s behind it and failed with
  "fairyfly is busy: the call did not start within 126 s", and the link tray stayed teal.
- `gui_doctor` and `gui_session_list` over the link no longer queue behind a call that has run 10 s or longer: they
  answer `SAP_GUI_NOT_RESPONDING` (isError, `structuredContent.error` with `running_tool`, `connection`,
  `elapsed_ms`, `started`, `hint`) from the link's own queue, at once or after waiting up to 10 s, and never run
  later. fairyfly still makes no second COM call into SAP GUI from another thread.
- Any other call that does not start in time names the blocking call: "...did not start within 126 s; SAP GUI has
  not answered gui_screen_read on connection 0 for 183 s (started 20:27:21)", with the hint (a hidden SAP dialog;
  ending the SAP session releases it). The hanging call's own timeout says `SAP_GUI_NOT_RESPONDING` instead of
  "did not start".
- Once the running call is 60 s old, a new call fails like that at once instead of waiting its whole time limit
  in one of libffl's four local call slots (four such waiters kept every further call out, the diagnostic tools too).
- A call the gateway cancelled while it still waited in the queue no longer runs later: before, a `gui_element_fill`
  queued behind a hung call ran in SAP once the hidden dialog was closed, although its caller had been told it
  failed. The main thread now skips it (cancelled, nothing ran), like a call whose caller timed out.
- A change (destructiveHint) whose caller gets `SAP_GUI_NOT_RESPONDING` while it runs is told that it may still be
  applied once SAP answers, so the screen is read before a retry (no double fills).
- The hint, here and in the tray, names a long-running step (e.g. a report started with F8) besides a hidden dialog:
  a legitimate call over 60 s turns the tray amber too, and back when it finishes.
- The link tray turns amber after 60 s with a menu line and tooltip naming the call, and one notice; it turns teal
  again when the call returns (status file `stuck_call`, `src/link/main_thread_tools.*`). docs/LINK.md
  "What runs where".

### Configuration: one source for flags, defaults, setup and tray settings

- `fairyfly mcp` refuses a flag value that the key table does not allow (range or allowed values) with
  `CONFIG_FLAG_INVALID` (exit 2; `mcp config show` exits 1, `mcp doctor` lists it). Before, the value was dropped
  from the configuration but still reached the server, e.g. `--call-timeout-ms 1` despite the 1000 ms minimum.
- The defaults of `fairyfly mcp` exist once, in the server options: the key table, `mcp config show`, the template
  and the `--help` texts read them, and `--format`/`--transport` check against the key table's allowed values.
- `mcp setup` reads an existing `mcp.yaml` with the server's own parser, so `tls: True` or `port: 08443` counts as
  the value the server would use (before, only the literal text `true` did).
- The names of the trays' saved settings (`link_allow_changes`, `link-autostart-defaulted`) are kept in one table
  in `tray.h`, and one function creates "Allow changes in SAP" from the settings. A unit test fails when a source
  file spells one of these names, or the settings key, anywhere else.
- The MCP tray's "Open audit folder" opens the folder of `audit.file` from `mcp.yaml` when it is set, which is the
  folder the server writes to.
- `mcp setup` no longer has its own YAML reader: it uses the server's parser, keeping the valid values of a file
  it only compares. Only `src/config/mcp_config.cpp` parses YAML, and a unit test fails when another file does.
- List defaults come from the server options too. Each list key says once what an empty list means (`any`, `all`,
  `none`), for the template and for `--help`, and no `mcp` option's help text states a default in other words.
### MCP tray: a Start right after Stop is no longer lost; the doctor unit test no longer touches SAP GUI

- `mcp --tray --http`: a tray Start that arrived while the stopped server was still shutting down was dropped
  (the runner still held the inner control and took it for "already running"), so the server stayed stopped. The
  runner now remembers that Start and runs again once the server has returned.
- The unit test of `doctor` used the real automation engine and enumerated the SAP GUI of the machine over COM; with
  SAP Logon open, depending on what earlier tests in a random order left in COM, that call could block the whole run.
  It now uses the fake engine (whose `application_info` is now scripted) and also checks the reported sessions.
  Found by running the full suite in random order; 6 seeds that hung or failed before now pass.
- The unit tests reset the process-wide DISPID cache before every test case (a Catch2 listener in `test_main.cpp`):
  a fake `GuiTextField` without `Changeable` left a cached miss that made the next test's read-only field writable,
  which failed the MSIX CI run whenever the two tests ran in that order.

### Audit: string request ids without JSON quotes

- A tool call's `request_id` was written as JSON, so a string id came out quoted (`"\"e5dd9093.…\""`). Found live on
  a cloud link call: the gateway's ids are strings, and the local record could not be matched with the gateway's
  audit as [docs/LINK.md](docs/LINK.md) says. String ids are now recorded as they are, numbers as their digits.

### Microsoft Store (MSIX): build option and manifest template (preparation)

- CMake option `FAIRYFLY_PACKAGE=msi|msix` (default `msi`, unchanged). An `msix` build does not update itself:
  `fairyfly update check|apply` answer `UPDATE_MANAGED_BY_STORE` without asking GitHub, the trays have no
  "Check for updates" item and no background check. It writes no HKCU Run value (`--install-autostart` answers
  `TRAY_AUTOSTART_PACKAGED`), because the package starts the link tray through its StartupTask.
- `packaging/msix/AppxManifest.xml.in` (tray + CLI with the `fairyfly.exe` execution alias, StartupTask, toast
  activator, `%LOCALAPPDATA%\fairyfly` excluded from virtualization), rendered at configure time with the
  Partner Center identity from CMake cache variables (placeholders until then). The MSIX version is
  `YYYY.MM.(DD*100+N).0` (`packaging/msix_version.ps1`).
- [docs/MSIX.md](docs/MSIX.md): what fairyfly writes at run time and what MSIX virtualization does with each write,
  and what is left before a Store submission.

### Link audit trail: a closed "Change Password" menu entry no longer drops the screenshot

- Live on SU01 → Logon data, the closed menu entry `wnd[0]/mbar/menu[0]/menu[8]` ("Change Password") counted as a
  password field without a position, so every screenshot of that screen was dropped. SAP answers the geometry of a
  closed menu entry with -1 everywhere; that answer (`Field::not_drawn`, set only when all four reads succeed) now
  excuses menus alone. A menu entry with a position is blurred like any field (SAP can fill a caption from a program
  field), and one whose geometry could not be read still drops the shot.

### Fixed

- COM errors and logs print an HRESULT as Windows documents it (`0x80020009`), not as a signed number
  (`0x-7FFDFFF7`); for example "SendVKey invoke failed", "OpenConnection failed: hr=..." and the screenshot errors.

### No hand-written function over 150 lines (2026-10-25 code review)

- `CommandDispatcher::execute_call` (794 lines with the re-attach from 2026.10.25.2) is the admission
  (`admit_call`, `admit_live_session` over a `CallState`), then `execute_call` (100 lines), `invoke_and_finish` (93)
  and `run_invocation` (127) nested along their scopes, plus named checks for the lease, the screen guard, the
  owner attach/launch/login and the image cap. `run_mcp` (HTTP: `serve_http`), `HttpEndpoint::dispatch`,
  `ComAutomationEngine::launch_connection` and `run_setup` are split as well; the only longer functions left are the
  tool catalog and the element registries (tables).
- A timing test of the object tree parser compares against a plain JSON parse in the same run (it failed on a busy
  machine).

### Shorter functions, shared tree and tab steps (2026-10-25 code review)

- The two tree readers share the item texts, the data columns and the nesting by path, which no longer asks SAP
  for every node's path a second time. `read_tab` and `read_with_tabs` share their tab steps.
- The response redaction has one classify loop instead of ten copies, with its 13 patterns unchanged. The
  screenshot capture makes one `HardCopy` call, and the error of a failed capture keeps what it had already
  recorded.
- `handle_login`, `handle_click`, `run_mcp`, `run_mcp_doctor`, `run_batch`, the dispatcher's owner checks, the
  HTTP route admission, `ComGuiApplication::create`, `run_link`, `MakeTeardownPlan` and the Markdown and grid
  renderers are split into named parts.
- New tests: the logon under an owner guard through the real handler, the collection walks through their callers,
  the screenshot paths through a fake window, and the doctor's check order and setup query.

### Typed views and shorter functions (2026-10-25 code review)

- `ComGuiElement` keeps its general methods (59 -> 34); trees, grids and toolbars are typed views
  (`as_tree`, `as_grid`, `as_toolbar`). One `TreeNodeTexts` recovers an empty node text from its columns for the
  screen reader, the table extractor and `element get --list-nodes`.
- `HttpEndpoint::dispatch`, `run_link`, `read_tab`, `launch_connection`, `MakePlan`, the dispatcher's
  `execute_call` and `traverse_element_tree` are split into named parts; `Stopwatch` measures the actions.
- An `mcp` command no longer leaves the tray's runner factory registered after it returns (it referred to
  `run_cli`'s locals). New tests: the config commands, `run_mcp`'s start refusals, the session worker's admission
  and flags, the audit trail's screen source, the engine's launch, fill, click and transaction.

### Tests and seams (2026-10-25 code review)

- The setup probes take their HTTP transport (tested without WinHTTP), and `ComAutomationEngine` its SAP GUI
  application object: its fill, click, transaction and read actions are tested against a scripted SAP GUI.
- One validation path for a fill field (CLI, MCP, fields list); the CLI keeps its error order.
- `traverse_element_tree` and `ElementMetadataExtractor::extract` are split into named stages.
- The rare unit-test failure was a wall-clock bound under load; sleep-ordered tests wait for an event instead;
  the environment guard tests run in 0.16 s instead of 20 s.

### Setup and process handles (2026-10-25 code review)

- `mcp setup` and `mcp teardown` share their gates (dry run, nothing to do, read-only, consent, elevation) and their
  step bookkeeping; messages and exit codes are unchanged.
- Win32 handles are owned by one `UniqueHandle`: the PowerShell runner no longer leaks its pipes when a step in
  between fails, and three local handle types are gone.

### One way to call SAP GUI's COM objects (2026-10-25 code review)

- `SapGuiObject`'s six setter/invoker bodies are one `invoke_checked()`, and about 60 hand-built `DISPPARAMS` went
  into `com::invoke`/`safe_invoke` (arguments in reading order, the named put argument); a guard test keeps it so.
- Tree node keys, the tree context-menu text, toolbar button ids, `StartTransaction`'s T-code and `FindById`'s id are
  passed to SAP GUI as UTF-8; they went through the ANSI code page before (a non-ASCII value could arrive garbled).

### Link runtime and tray structure (2026-10-25 code review)

- The link's process-wide stop flags, abandoned-thread count and standing approval are one `LinkRuntime`; the
  link tray's "Allow changes in SAP" switch is tested with an in-memory approval.
- Both trays share the start sequence, the open/console/detached-start actions and the UI thread's lifetime
  (`UiThread`). The MCP server's tray moved to `tray/mcp_tray.h`, so `tray/tray.h` no longer depends on `mcp/`.
- `docs/ARCHITECTURE.md` has a Threads section.

### One environment writer, one tray contract (2026-10-25 code review)

- Environment variables are written through `config::set_process_env`/`unset_process_env` and read through the
  wide API: a value outside the ANSI code page (for example a user profile path with an umlaut in `LOCALAPPDATA`)
  now arrives intact. `FAIRYFLY_*` names are spelled only in `config/environment.h` (guard test).
- The names the tray starter shares with the trays and the link (window class, messages, Run values, registry
  keys, the notification AUMID and CLSID) live in `tray/tray_contract.h` (guard test).
- Tray tooltips are cut at 127 UTF-16 units between characters, with an ellipsis, in both trays (a byte cut could
  split an umlaut of an organisation or account name). The link states are named once; `link run` restores the
  previous Ctrl+C handler when it returns; the unused tray clipboard is gone.

### Fewer copies in the handler, engine, screen filter and trays (2026-10-25 code review)

- `@active` paths resolve through one helper; click, fill and F4 build their ELEMENT_NOT_FOUND answer through one
  tested function; the screen filter scans a grid's rows once; both trays build their menus from the same entries.
- `screen read --output markdown` variants without a screen hierarchy (`--dump-object-tree`, `--no-children`)
  render generically again, with all their fields (a regression of the explicit render kinds).

### Dispatcher and HTTP endpoint in named steps (2026-10-25 code review)

- `CommandDispatcher::execute_call` has its admission checks (`admission_refusal`) and its post-call transaction
  re-check (`recheck_transaction`) as named steps; the owner-mode predicate, the listing deadline check and the
  row visibility test are written once. The HTTP endpoint re-authenticates through one function instead of three
  copies.

### Screen Markdown in sections (2026-10-25 code review)

- `ScreenMarkdownFormatter::format` (728 lines) is one function per section (header, grid layout, menu bar,
  buttons, status, form, tabs, tables, ABAP source, other content, summary), checked byte for byte against 34
  recorded screens. The grid layout and the menu bar share one menu renderer.

### CommandHandler split; doctor checks testable; explicit result rendering (2026-10-25 code review)

- `cli_handler.cpp` (2,815 lines) is split: screen filters (`screen_filter.cpp`), the doctor
  (`cli_handler_doctor.cpp` on top of `doctor_checks.cpp`: Win32 probes plus pure, unit-tested judges) and output
  formatting (`output_format.cpp`).
- How a result renders as Markdown is part of its command's row in the command table (`screen read`,
  `screen find`, `doctor`); `format_output` no longer guesses it from the keys of the result.

### Element metadata state per screen read (2026-10-25 code review)

- The table/tree cache and the `--skip-trees` option of the element metadata extractor belong to one screen read
  instead of being process-wide statics that every reader had to reset by hand.

### CommandHandler gets its engine injected (2026-10-25 code review)

- `CommandHandler` takes its automation engine and connection store from outside (the default constructor still
  builds the real ones), and asks the engine for SAP GUI scripting (`SapGuiScripting`: session, keys, popups,
  menus, grid cells, read-only peeks) instead of 23 downcasts to the COM engine. A fake engine now tests the
  handlers without SAP GUI: read-only refusals before SAP is asked, connection resolution, error passing, keys and
  popups.

### One spelling of a SAP identity (2026-10-25 code review)

- "SID/CLIENT/USER" is built by `sap_identity()` / `SessionTarget::identity()` and looked up by `identity_listed()`
  instead of 15 hand-written concatenations and two separate matchers; `RateLimiter` is one budget of the keyed
  limiter instead of a second sliding-window implementation.

### One table for the mcp.yaml keys (2026-10-25 code review)

- Each key of `mcp.yaml` names its `fairyfly mcp` options and the server option it sets in the key table; the flag
  map and `apply_config` are derived from it instead of being two more hand-kept tables. The precedence
  (flag > environment > `mcp.yaml` > default) is implemented once (`resolve_layers`); `merged_layers` and the audit
  settings use it.

### Tool classification in the command table (2026-10-25 code review)

- What a tool is (global control, targetless, listing, session system, lease-capable, worker-bound, screen-bound,
  acts on the open transaction, returns screen data) is a trait of its row in `command_table.cpp`. Routing,
  authorization, leases, the session worker, owner-mode batches and the untrusted-data header read it there
  instead of nine hand-written lists in seven files.

### Tests: shared support, no fixed sleeps, faster (2026-10-25 code review)

- `tests/unit/support/`: `TempDir` (removed also when a test fails; replaces five helpers and 12 inline
  directories that were left behind on a failure), `eventually`, `spec_of`, `EnvGuard`; tests use `Result::ok`.
- Waiting on a condition instead of fixed sleeps in the HTTP queue, disconnect and executor-pool tests; the worker
  fixture's slow call takes 600 ms instead of 2 s. A unit run takes about 40 s (84 s before this review).
- Tests that asserted nothing are gone; the redaction tests moved to `test_sensitive_data.cpp`, the read-only
  guard tests to `test_read_only_guard.cpp`.

### One definition for shared constants and command-line quoting (2026-10-25 code review)

- The default ports (8383, 8443), the protocol versions (one table that says which are spoken over stdio and over
  HTTP), the bearer challenge and the `ffy_` token prefix are each defined once (`mcp/constants.h`,
  `auth/token_store.h`); help texts and the server banner are built from them.
- Windows command-line quoting is one header (`text/command_line.h`) for the SAP shortcut launcher, the tray and
  fairyfly-tray.exe, tested against `CommandLineToArgvW`.
- HTTP failures outside JSON-RPC are built by one function: the transport's ones are now JSON-escaped, and every
  one carries `Cache-Control: no-store`.

### One way to build an error result (2026-10-25 code review)

- `Result::fail(code, message[, suggestions])` and `Result::set_error(...)` replace about 230 hand-built error
  results (status, code, message, suggestions set field by field) and seven private copies of the same factory.
  `set_error` keeps a result's data, diagnostics, duration and extra error fields, so outputs are unchanged.

### Shared string and UTF-8 helpers (2026-10-25 code review)

- One `lower_ascii` / `upper_ascii` / `trim` / `iequals` / `is_loopback_host` (`string_utils.h`) instead of about
  25 private copies; ASCII only, independent of the C locale.
- One UTF-8 <-> UTF-16 module (`text/utf8.h`) replaces nine hand-written converters, with two explicit policies.
  Strict (throws) for everything a decision or an identity depends on: SAP strings, credential targets, user
  names and passwords, setup's account names, URL prefixes, SDDL and the elevated command line, PowerShell
  parameters, the tray's command lines, environment, registry and mutex names. Lossy (never throws, U+FFFD) only
  for text people read: logs, window titles, tooltips, balloons, menus, console output.
- Malformed UTF-8 in a connection name, user name or password is now refused (`INVALID_CONNECTION_NAME`,
  `INVALID_ARGUMENT`, `INVALID_PASSWORD`) instead of being replaced. Before, two malformed names could share one
  Credential Manager entry, and a password could change before it reached SAP.
- COM member names in log lines are UTF-8 now (they went through the ANSI code page). Tray tooltips no longer
  throw on a UTF-8 sequence cut at the length limit.

### Dead code removed (2026-10-25 code review)

- About 730 lines that nothing called: the old copy of the element metadata extractor in the automation engine
  (the live one is `ElementMetadataExtractor`), `TreeFormatter`, the no-op `ConfigManager`/`SessionManager` stubs,
  `retry.h`, unused free COM helpers, a placeholder tree-text helper, and `name()`/`description()` on every
  command (help comes from the command table). `CommandBase` owns the subcommand pointer and the default
  `was_invoked()` that 17 commands repeated. Tests that duplicated others are gone.

### Review fixes (2026-10-25 code review)

- `mcp.yaml`'s `audit.enabled`, `audit.required` and `audit.file` (and `FAIRYFLY_MCP_AUDIT_*`) are applied to the MCP
  server (stdio, HTTP and tray). They were validated and documented but ignored, so `audit.required: true` did
  nothing. On/off and the file: flag > environment > `mcp.yaml` > default.
- "Required" is monotonic: once `--audit-required`, `FAIRYFLY_AUDIT=required`, `audit.required: true` or
  `FAIRYFLY_MCP_AUDIT_REQUIRED=true` asks for it, no disable switches it off. Before, `--no-audit` beat
  `FAIRYFLY_AUDIT=required`.
- `auth.token_prefix` is removed (it was never applied; tokens always start with `ffy_`). A file that still has it
  gets the usual "unknown key (removed: ...)" warning.
- A result no command set reports `INTERNAL_NO_STATUS` instead of "not implemented … Phase 1 scaffolding".
- The unit tests that attach to a live SAP GUI session (and could select tabs in it) are tagged `[.][live]` and no
  longer run by default; the two slow http.sys timeout tests are tagged `[.][slow]`. The unit run takes about 48 s
  instead of 84 s.

### One reader for environment variables

- `FAIRYFLY_READ_ONLY` and the other switches are read by one shared reader (`config::Environment`). They are on
  for `1`, `true`, `yes` or `on` in any case, everywhere. Before, `mcp config` and `mcp setup` accepted only some
  spellings: with `FAIRYFLY_READ_ONLY=Yes` the MCP server refused changes while `mcp setup` would change the
  machine and `mcp config` reported no hard cap.
- `FAIRYFLY_DIAG` and `FAIRYFLY_PROBE_ALL` follow the same rule (they took only `1`). `FAIRYFLY_AUDIT` and
  `FAIRYFLY_UPDATE_CHECK` are switched off by `0`, `false`, `no` or `off` in any case (`OFF` or `no` left the tray's
  update check on). `mcp.yaml` booleans use the same spellings.
- The cloud link and its tray read them the same way too (`FAIRYFLY_READ_ONLY`, `FAIRYFLY_LINK_GATEWAY`,
  `FAIRYFLY_LINK_FORBID_DEFAULT_STATE`).

### Tray: the running version

- Both trays (the link tray and the local MCP server's tray) show the running version, greyed out, above **Check for
  updates**, e.g. "fairyfly 2026.10.25.1".

## 2026.10.27 (2026-10-27)

### Releases: code signing with Microsoft Artifact Signing (ready, off until configured)

- `release.yml` signs with `azure/artifact-signing-action` v2.0.0 (pinned to its commit) after an OIDC `azure/login`:
  no client secret, the Entra federated credential is bound to the environment `release-signing`. It signs every exe
  of the build (`fairyfly.exe`, `fairyfly-tray.exe`), builds the MSI around the signed exes and signs the MSI, all
  with RFC 3161 time stamps. The winget manifests and `SHA256SUMS` are made from the signed files, and the release job
  checks that what it publishes is what was verified.
- Signing is switched on by the repository **variable** `AZURE_SIGNING_ACCOUNT` (with `AZURE_SIGNING_PROFILE`,
  `_ENDPOINT`, `_CLIENT_ID`, `_TENANT_ID`, `_SUBSCRIPTION_ID`; a partial set fails the release), no longer by the secret
  `AZURE_SIGNING_CLIENT_SECRET`. Without it the release is unsigned as before; `REQUIRE_SIGNING=true` makes that an
  error. The one-time Azure and GitHub setup is in [docs/SIGNING.md](docs/SIGNING.md).
- New `packaging/sign/Test-Signature.ps1` checks every signed file and fails the release unless the embedded
  signature is valid and trusted (`Get-AuthenticodeSignature`, `signtool verify /pa`), time-stamped, and made by the
  updater's pin (exactly one `O=DataZoo GmbH` and one `C=DE`, read from `CMakeLists.txt`). Before, only the exes were
  checked, with `signtool verify /pa` alone (any trusted signer, no time stamp needed), and the MSI not at all. Its
  tests (`signing.yml`, no secrets) refuse an unsigned file, a self-signed certificate, a missing time stamp and a
  wrong `O=`/`C=`, and accept a valid signature; the workflow also runs actionlint.
- Only the tagged commit is built and signed: the manual run has no tag input any more (`gh workflow run release.yml
  --ref vYYYY.MM.DD`), the build and sign jobs refuse a run whose `github.ref` is not `refs/tags/<tag>`, and every job
  checks out `github.sha`. All actions in `release.yml` are pinned to commit SHAs, and WiX is installed by
  `packaging/sign/Install-Wix.ps1` from a SHA-512-pinned package, before the Azure login. `Test-ReleaseWorkflow.ps1`
  (signing.yml) guards these rules.
- docs/SIGNING.md: the Entra credential is a flexible federated credential bound to `release.yml` on `v*` tags
  (`job_workflow_ref`), the `release-signing` environment needs a required reviewer, and a tag ruleset (the `gh api`
  command is documented, not applied) reserves `v*` tags to admins.

### winget: manifests on schema 1.12.0, with PrivacyUrl and the copyright years

- The manifests of `DataZoo.fairyfly` (packaging/winget/templates) use manifest schema 1.12.0, the version
  microsoft/winget-pkgs recommends (1.10.0 is the oldest it still accepts), add `PrivacyUrl` (the privacy statement in
  docs/SECURITY.md) and carry the exe's copyright, `Copyright (c) 2025-2026 DataZoo GmbH`.
- `packaging/winget/tests/Test-WingetTemplates.ps1` (any pwsh 7, run by winget.yml) checks the templates against the
  winget-pkgs rules: schema header and version, required fields, ShortDescription and tag limits, https URLs,
  `PrivacyUrl`, no `Agreements`, Publisher/PackageName/Copyright equal to the MSI and the exe.

### `fairyfly update apply`: the publisher is pinned (security)

- A release must be signed by `O=DataZoo GmbH, C=DE` (organisation and country of the signer's certificate, compared
  normalised, not the whole subject). Until now an unsigned installation accepted an executable validly signed by
  *any* publisher whose `SHA256SUMS` in the same release matched, and a signed installation compared the full
  certificate subject, so a new address in a re-validated certificate would have blocked every update. A signer
  other than the pinned one is refused with `UPDATE_SIGNER_UNEXPECTED` (it replaces `UPDATE_SIGNER_CHANGED`).
- A signature that is present but does not verify (expired without a time stamp, revoked, tampered) is refused with
  `UPDATE_SIGNATURE_INVALID` also with `--allow-unsigned`; it was taken as "unsigned" before.
- Unchanged: `SHA256SUMS` is mandatory, a signed installation never takes an unsigned release, and an unsigned
  installation (the releases up to 2026.10.x are unsigned) takes an unsigned release only with `--allow-unsigned`; the
  result now carries a `warning` that nothing proves who built it.
- Forks set their own publisher with the CMake options `FAIRYFLY_UPDATE_SIGNER_ORGANIZATION` and
  `FAIRYFLY_UPDATE_SIGNER_COUNTRY` ([docs/SIGNING.md](docs/SIGNING.md#updates)).

### Cloud link and stdio MCP: re-attach without a verified SAP user only for reads

- A closed default connection is re-attached for a change (a write or destructive tool such as `gui_element_click`,
  `gui_key_send`, `gui_element_fill`, `gui_batch`) only when the only open SAP session has the same SAP system,
  client and logged-on user that the saved connection recorded.
- A connection file of an older version (no system, client or user recorded), one saved before anybody logged on,
  or an open session where nobody is logged on (the SAP logon screen) is re-attached for read-only tools only; the
  note in the result says so. A change keeps `INVALID_CONNECTION` (or `SESSION_TARGET_CHANGED`) with the hint
  "attach the SAP session again (gui_session_attach) and retry". Found live: after a tray restart an old connection
  file was re-attached to a session on the logon screen (`A4H/000/`) instead of the previous `A4H/001/DEVELOPER`.

## 2026.10.25.2 (2026-10-25)

### Cloud link and stdio MCP: a closed default connection is re-attached

- After the link tray or SAP Logon restarted, the first tool call no longer fails with `INVALID_CONNECTION:
  Connection N session no longer exists` when exactly one SAP GUI session is open: fairyfly re-attaches the saved
  default connection to that session, runs the call and says so in the result ("re-attached to the only open SAP
  session"). Over the link this happens inside the approved call, so a change is approved once, not twice.
- The same holds for a default set by an earlier `gui_session_attach` (until now `SESSION_TARGET_CHANGED` after SAP
  Logon restarted). It applies only when that session is gone; a default that now names another live session is
  still refused with `SESSION_TARGET_CHANGED`.
- Only for the implicit default connection, and only when the open session is the same SAP system, client and user
  as the closed one. A saved connection now records them (`system`, `client`, `user` in `fairyfly.N.con`); for an
  older file without them the only open session is used and a warning is logged.
- Unchanged: an explicit `connection`, no or several open sessions, another system/client/user, and the HTTP endpoint
  still get `INVALID_CONNECTION` (or `SESSION_TARGET_CHANGED`).

## 2026.10.25.1 (2026-10-25)

### Cloud link: "Allow changes in SAP" is the approval (approval model v2)

- **Allow changes in SAP** in the link tray no longer switches between read-only and write mode. It is the standing
  approval at this desktop: on, the cloud's changes run without asking; off (the default), every change asks with the
  notification and a yes approves that one change. Changes are possible either way; they still need the organisation's
  grant.
- The switch is saved for the Windows user and stays as it is after a restart or an update.
- The approval window's **Don't ask again** (was: for 5 minutes) approves the change and turns on **Allow changes in
  SAP**.
- When the organisation requires approval (fairyfly.io settings: "Always ask at the desktop", gateway v0.5.8), the
  switch and the checkbox are greyed out ("Approval is required by your administrator") and every change asks. The
  saved switch comes back when the organisation lets the user decide again.
- libffl synced from the gateway (v0.5.8): every cloud change asks this desktop, whatever the gateway's grant says
  about approval; the audit tells `standing` (ran under **Allow changes in SAP**) from `approved`.
- No notification for a change fairyfly refuses anyway (`--read-only`, `FAIRYFLY_READ_ONLY`).
- Keys are named in the approval: "press Save (Ctrl+S)" instead of "press 11".
- `link run --allow-write` is still accepted and has no effect.
- A cloud call gets write rights only for the change approved at this desktop (or by **Allow changes in SAP**),
  whatever the gateway's grant says about approval; any other call runs read-only.

### MCP: navigation is annotated read-only

- `gui_transaction_start`, `gui_session_attach` and `gui_element_f4` now carry `readOnlyHint: true` (with
  `destructiveHint: false`, as before). They change no SAP data: they open a transaction's start screen, attach to an
  open session (saving a local connection file) and open the F4 value help. Gemini Enterprise asks the user to
  confirm every tool without `readOnlyHint: true`, so it no longer asks before each navigation step; after updating,
  reload the connector's custom actions in Gemini Enterprise. Annotations are hints for clients only: the read-only
  guard, token scopes, T-code allowlists and the cloud link's desktop approval are unchanged. `gui_connection_list`
  (cleanup deletes saved connection files) and `gui_popup_close` (vkey 0 confirms) stay not read-only.

### Cloud link: approval follow-ups (fairyfly #36)

- "Don't ask again for 5 minutes" covers exactly the assistant it was given for. It was keyed by the assistant's
  name cut to 24 characters, so a yes for Claude Code (`https://claude.ai/oauth/claude-code-…`) also approved every
  other client whose id starts with `https://claude.ai/oauth/` (same account, 5 minutes). It now uses the whole client
  id (libffl `ApprovalPrompt::client_id`), and the approval window shows all of it.
- A click on Approve in the window that arrives after the 45 s are up, or after the screen locked, is no longer
  taken as a yes (and remembers nothing): the window notices the deadline only every 200 ms.
- The same for the notification: when Deny (or Approve) in the notification comes before a click in the open approval
  window, the notification's answer counts. A Deny there is no longer overruled by Approve with "Don't ask again" in
  the window, and the window's tick remembers nothing.
- Closing a popup with F12 (Cancel, the default) or Shift+F3 no longer asks for approval. `gui_popup_close` stays
  annotated as no change; over the cloud link only a key that confirms the popup (vkey 0, Enter) asks.

## 2026.10.25 (2026-10-25)

### Cloud link: the gateway learns why a change was refused

- The link reports each approval's outcome to the gateway (libffl from fairyfly-gateway #121, approval/1): approved,
  remembered ("Don't ask again"), denied, expired or locked. The assistant gets APPROVAL_DENIED, APPROVAL_EXPIRED or
  APPROVAL_LOCKED instead of one generic refusal, and the gateway's audit records the outcome.
- An unanswered approval expires after 45 s (was 90 s), so the answer reaches the assistant before its MCP client
  gives up.

## 2026.10.24.2 (2026-10-24)

### Cloud link: changes are approved at this desktop

- There is no phone approval any more (fairyfly-gateway #115): a change an AI assistant makes through the cloud link
  is approved by the person at the desktop where SAP GUI runs. The link shows a Windows notification
  "<assistant> wants to change SAP: VA02 - fill 3 fields, then save" with **Approve**, **Deny** and **Details**; it
  stays on screen until answered and can be answered from the notification centre too.
- **Details** (or a click on the notification) opens the approval window: the assistant by name ("Claude", not
  "https://claude.ai/oauth/", which follows in brackets), the account it acts for, the SAP system, client and
  transaction, every step numbered (the standard toolbar's buttons named, "click Save (...btn[11])") and a countdown.
  **Deny** is the default button and Esc.
- Every change asks; a yes approves that change only. There is no blanket "allow SAP changes for the next 5 minutes"
  any more: only the window's **Don't ask again for 5 minutes**, unticked by default, approves further changes of the
  same assistant for the same account without asking (never while the screen is locked).
- No answer in 90 s, a locked screen, a disconnected or non-interactive session: denied. Several questions are asked
  one after another, never together. Each decision is in the log.
- The old Yes/No box is gone, and with it its bug: after its 60 s it stayed open although the change was already
  denied. With notifications off for fairyfly the approval window opens at once.
- The Start-menu entry carries fairyfly's AppUserModelID (`DataZoo.fairyfly`) and the notifications' COM activator;
  an uninstall removes their registration.
- The tray's and `link run`'s texts say "at this desktop" instead of "or the phone".

### Security

- `link pair` checked the gateway address by string prefix, so `http://localhost.evil.example`,
  `http://127.0.0.1@evil.example`, `http://localhost:80@evil.example` or `http://127.0.0.1.nip.io` sent pairing
  traffic to another host without TLS. The address is now parsed (with the same strict parser the HTTP and WebSocket
  clients use): `https://` is required, plain `http://` only for exactly `localhost`, `127.0.0.1` or `[::1]` (optional
  port, no userinfo). This holds for `--gateway`, `FAIRYFLY_LINK_GATEWAY` and the typed address; the link address the
  gateway hands out at pairing must be `wss://` (`ws://` only to those hosts), and `link run` / `link status` refuse a
  stored pairing with another one (`LINK_STATE_INSECURE`).
- One link per pairing now holds for every spelling of the pairing file: the lock name comes from the file's final
  path (junctions, symbolic links, subst drives and 8.3 short names resolved, Unicode case folded), not from the path
  text, so a second `link run` through a junction, a short name or a non-ASCII case difference is refused too.

### Releases

- The MSI version is now `(YYYY-2000).MM.(DD*100+N)`: `2026.10.25` is `26.10.2500`, `2026.10.25.1` is `26.10.2501`.
  Windows Installer ignored the 4th field of the old `26.10.24.1`, so a `26.10.24` MSI silently replaced an installed
  `26.10.24.1`; a same-day downgrade is now refused ("A newer version of fairyfly is already installed."). The
  released `26.10.23`, `26.10.24` and `26.10.24.1` MSIs upgrade to the new versions as before, and a rebuilt MSI of
  the installed version still replaces it. Add/Remove Programs and the winget `DisplayVersion` show the new number.
  A same-day release number is now 1 to 99 (`set_version.ps1`, `msi_version.ps1`, `New-WingetManifest.ps1`).
- The release workflow's tag check is case-sensitive (`packaging/check_release_tag.ps1`, covered by
  `packaging/tests/Test-VersionScripts.ps1`): a tag such as `V2026.10.24.1`, which the updater never takes, is
  refused, as it is by `msi_version.ps1` and `New-WingetManifest.ps1`. It and the configure check also limit the same-day
  release number to 1..99 like the MSI version (the updater still reads tags up to `.65535`).
- Configuring checks that the version is a real date (`cmake/calendar_version.cmake`, with the updater's leap-year
  rules): a hand-edited `2026.2.30` or `2026.02.30` fails with a clear message. Covered by `Test-VersionScripts.ps1`.

### Cloud link

- The link tray no longer stops with "The cloud link stopped (exit code 2)" when a console `link run` for the same
  pairing starts just before the tray's own link: it shows its notice, waits and connects once the console link
  ends. `link run` refused with `LINK_ALREADY_RUNNING` now exits with code 3 (other refusals stay 2).

### Trays: starting like a Windows app

- The Start-menu entry **fairyfly** no longer flashes a console window: it starts `fairyfly-tray.exe`, a small
  Windows program installed next to `fairyfly.exe`, which starts the tray without a console (`fairyfly.exe` is a
  console program; Explorer opened a console for it before the tray hid itself). The Run values for "Start with
  Windows" use it too.
- The link tray's menu has **Start with Windows** (a check mark). It is turned on once, at the first start from the
  Start menu or the installer; after that only the menu changes it. A Run value of an older version that started
  `fairyfly.exe` directly is moved to `fairyfly-tray.exe`, its options kept.
- Starting a tray that already runs (Start menu again) opens its menu at the icon instead of the "already running"
  message box.
- Either mouse button opens a tray's menu; its first line, in bold, is the status (left-click showed a balloon).
- Icons: the cloud link tray is teal, the local MCP server's tray violet, so both can be told apart side by side.
  States are a badge (amber: warnings or paused, red: error) or a faded mark (stopped), no longer a recoloured mark.
- `fairyfly.msi`: asks running trays to quit before it replaces or removes the files (no reboot because of a running
  tray), starts the tray after an interactive install (`LAUNCHAPP=0` turns that off; never with `/qn`), and an
  uninstall removes the trays' Run values of its folder and their settings.

## 2026.10.24.1 (2026-10-24)

### Releases

- A second release on the same day is possible: version `YYYY.MM.DD.N` (N = 1, 2, ...), tag `vYYYY.MM.DD.N`, e.g.
  `2026.10.24.1`. `fairyfly update check|apply` orders `2026.10.24 < 2026.10.24.1 < 2026.10.25` (three-part tags keep
  working; malformed ones such as `v2026.10.24.0` or `v2026.10.24.01` are refused). The exe's version information
  carries N as its 4th field, the MSI version is `26.10.24.1` and replaces an installed `26.10.24` (and is replaced by
  the next day's MSI), the winget package version is `2026.10.24.1`. `packaging/set_version.ps1` sets the version in
  `version.h`, `CMakeLists.txt` and `vcpkg.json`; configuring fails when they differ.

### Cloud link: pairing and one link per pairing

- `link pair` without `--gateway` and `FAIRYFLY_LINK_GATEWAY` asks for the service with `https://fairyfly.io`
  filled in: Enter accepts it, or edit it (in a console the address stands in the input line; from a pipe it is
  shown in brackets and an empty answer takes it). `--gateway` and `FAIRYFLY_LINK_GATEWAY` still decide without a
  question.
- `link run` (also the link tray's link) holds a per-pairing lock while it serves; a second link for the same pairing
  state is refused with `LINK_ALREADY_RUNNING` instead of fighting the first over the connection. The link tray
  waits (with a notice) while a console link serves its pairing and connects once that one ends.
- `link pair`'s `next` no longer says `fairyfly link run` when the link tray is running (it connects by itself) or a
  link for this pairing already runs (restart it to use the new pairing).

## 2026.10.24 (2026-10-24)

### Fill a whole screen in one call

- `gui_element_fill` takes `fields` (up to 50 `{element, value}` entries of one screen, grid cells and checkboxes
  too) and an optional `then_key` (`enter` or `f8`), CLI `fairyfly element fill --fields <json|@file> [--then-key
  enter|f8] [--keep-going]`. Every field runs through the same checks as a single fill (read-only, selection-input
  and `--tcode` token rules per field); the key is pressed only on the main window and only when every field
  succeeded. Save, Back and Cancel stay separate calls. The audit trail records `--fields` as `<redacted>`.
- `gui_screen_read` with `only=editable` lists empty input fields with their ids (no longer compact by default), so a
  blank entry screen can be filled. The tool descriptions, `gui_batch` and the server instructions point the model to
  the one-call fill; a second single-field fill within two minutes returns a hint to use `fields`.
- Cloud link (libffl from gateway v0.5.5): every step of a `gui_batch` is checked on the desktop too (granted, not
  dangerous, not nested, transactions per step); a batch or screen fill that writes needs write mode and one approval.

### Update

- `fairyfly update` failed for every release download with "Failed to read connection": github.com's redirect to a
  release asset now carries a ~9 KB `Content-Security-Policy` header, above cpp-httplib's 8 KiB limit. The limit is
  raised to 64 KiB. A dropped connection on a download host is now retried like an HTTP error.

### Start menu and trays

- The Start-menu entry "fairyfly (tray)" did nothing: it ran `mcp --tray`, which refuses to start without the HTTP
  transport (`TRAY_REQUIRES_HTTP`) and printed that to a console that closed at once (found on a Windows 10 VM with
  2026.10.23). The entry is now **fairyfly** and starts the cloud link tray (`fairyfly link run --tray`). An MSI or
  winget upgrade removes the old entry; `fairyfly update apply` only replaces the exe, so after it the old entry stays
  (it now shows the `TRAY_REQUIRES_HTTP` message): install the MSI once, or delete the entry. Pins of the old entry
  on the taskbar or Start have to be pinned again.
- The link tray no longer refuses an unpaired desktop (`LINK_NOT_PAIRED`). It starts with a grey icon and a notice,
  offers **Pair with the fairyfly cloud...** (`link pair` in a console) and starts the link as soon as the pairing is
  saved.
- The link tray's menu has **Start local MCP server**: it starts the MCP server in its own tray
  (`fairyfly mcp --tray --http`). While that tray runs, the item is checked and disabled (single-instance guard
  `Local\fairyfly-tray`).
- Startup errors of `mcp --tray` and `link run --tray` (`TRAY_REQUIRES_HTTP`, an invalid config file, a failed relaunch,
  a tray window that cannot be created) are shown in a message box when no shell console would show them (Start
  menu, autostart, started from the link tray).
- When the taskbar is not there yet (an autostart right after logon) a tray keeps running and adds its icon later,
  instead of ending; notices wait for the icon, and after 60 s without one a message box says so. A second start
  from the Start menu says "already running" in a message box. Consoles opened from a tray no longer inherit
  `FAIRYFLY_TRAY_CHILD`.
- `fairyfly.msi`: `AllowSameVersionUpgrades`, so a rebuilt MSI of the same version replaces the installed one instead
  of being installed beside it.
- CI (`winget.yml`): after the unelevated install it starts the Start-menu shortcut the way Explorer does (new console,
  its working directory, an isolated `LOCALAPPDATA`) and requires the tray to be running 10 s later. It also upgrades
  the 2026.10.23 MSI and checks that "fairyfly (tray)" is gone.

### Cloud link: audit trail with screenshots

- `fairyfly link run` supports the gateway's per-desktop audit trail (docs/LINK.md, "Audit trail"; announces
  `trail/1` and `trail-blur/1`). While an admin has it on, every step an AI assistant takes on this desktop is
  recorded with a short description, screenshots of the SAP window before and after it, and the field changes
  (old → new) of steps that change SAP.
- Password fields are always, bank fields (IBAN, account number, bank key, SWIFT/BIC, card numbers, account holder)
  by default filled solid on the screenshots before they leave the desktop, and their values masked (`••••`) in the
  field changes. A screenshot whose sensitive field cannot be located is not sent.
- The person at the desktop sees it: a console line in `link run`, an entry and a balloon in the link tray and the
  `mcp --tray` Cloud link submenu, and `audit_trail` in `fairyfly link status`.
- `link pair` and `link run` print the state file they use first; `FAIRYFLY_LINK_FORBID_DEFAULT_STATE=1` makes every
  `link` verb refuse the default state in `%LOCALAPPDATA%\fairyfly\link\` (tests and test installations).
- `tests/integration/link_trail_live.ps1`: live check on a separate test pairing (blurring of the current SAP
  screen, notice, status, recorded steps through a gateway).

## 2026.10.23 (2026-10-23)

### Cloud link (`fairyfly link`)

- New noun `link` (`pair`, `status`, `run`, `pause`, `resume`, `unpair`; docs/LINK.md):
  - It connects this desktop to the fairyfly cloud gateway, outbound only, so AI assistants connected there can use
    the SAP GUI.
  - `link run` serves the calls through fairyfly's own MCP dispatcher in-process, with the same read-only, family
    and policy guards as `mcp`, plus the gateway's per-call grant.
  - Changes need the person's approval on the desktop or on the phone.
  - Calls are audited with `audit_source: "link"`.
- Pairing shows a QR code and a number; nothing is saved before the person at the desktop confirms the account and
  organisation shown.
- `link pause` / `link resume`: a paused link is disconnected, so the AI assistant cannot reach the desktop until it is
  resumed. The running link follows a marker file next to the pairing state and writes its status beside it.
- Tray (`mcp --tray`): a **Cloud link** submenu with the pairing, the link state, Connect/Pair again, Start link,
  Pause/Resume and a health check.
- `tests/integration/link_live.ps1`: a live check through a real gateway (read call, audit, pause, resume).
- What the console shows:
  - The pairing QR code reaches a Windows console intact whatever its code page (`WriteConsoleW`; it used to come
    out as mojibake in cp437/1252 consoles). Where block characters cannot be shown it falls back to ASCII;
    `--qr-style auto|blocks|ascii` overrides that.
  - `link pair` prints `Contacting <gateway>…` at once.
  - `link run` prints its connection state (connected, lost and reconnecting, paused, resumed, stopped).
  - Ctrl+C stops both within a second.
  - `link pair|status|pause|resume|unpair` no longer attach to SAP GUI before they start.
- `fairyfly update check|apply`: updates from the project's GitHub releases, verified against `SHA256SUMS` and the
  Authenticode signer (a signed installation only accepts the same signer) before `fairyfly.exe` is replaced (the old
  one stays as `fairyfly.exe.old`). The tray checks once in the background (`FAIRYFLY_UPDATE_CHECK=0` turns it off)
  and has a "Check for updates" item.
- `fairyfly.msi`: a per-user installer (`packaging/fairyfly.wxs`, WiX 5): `%LOCALAPPDATA%\Programs\fairyfly`, the
  user's `PATH` and a Start-menu entry for the tray. The CI installs and uninstalls it; releases carry it, signed when
  signing is configured, and list it in `SHA256SUMS`.
- winget: manifests for `DataZoo.fairyfly` (schema 1.10.0, `Scope: user`, `ElevationRequirement:
  elevationProhibited`) rendered per release by `packaging/winget/New-WingetManifest.ps1` from the MSI (SHA-256 and
  ProductCode through the Windows Installer API) and attached to each release. CI (`winget.yml`) validates them and
  installs and uninstalls fairyfly with `winget` from an unelevated process on Windows Server 2022.
- `third_party/libffl`: the link protocol library, vendored from the gateway (`scripts/sync_libffl.py`). It adds
  OpenSSL to the vcpkg dependencies.

## 2026.10.05 (2026-10-05)

First published release. It also contains everything listed under 2026.09.30 below, which was prepared but never tagged.

### Parallel sessions

- Owner-mode HTTP `gui_screen_read`: `structuredContent` held only `screen_guard`, and Claude Code, which hands `structuredContent` to the model when present, saw every screen read as empty (found while rehearsing the multi-agent README demo). A Markdown result now carries the screen text in `structuredContent.text` next to `screen_guard`.
- Owner-mode endpoints no longer fall back to an embedded SAP GUI when SAP Logon is not running. The fallback (`SapGui.ScriptingCtrl` created inside the tray) opened windows that the session workers, which attach through the running object table, could never reach: agents logged on, then every call failed with `OWNER_IDENTITY_UNKNOWN`. The tray and its workers now switch the fallback off, and `gui_session_launch` answers `SAP_LOGON_NOT_RUNNING` with a hint (passed through the owner-mode refusal, because it reveals nothing about other sessions). If SAP Logon runs but its scripting engine does not answer, the error says so instead. The CLI and the stdio server keep the fallback.
- `tests/integration/demo/`: scripts and runbook for the README demo. `prepare.ps1` creates one read-only token per agent and starts the tray (owner mode, SAP Logon started if needed); `launch_agents.ps1` starts one Claude Code agent per scenario in a themed Windows Terminal, each agent opens and logs on to its own SAP GUI window, and the script places every window above its agent by following the MCP audit trail; `cleanup.ps1` undoes it. Recording with VirtualBox's own recording function is described in the runbook.

### Fixes from the Codex live bug hunts (2026-10-03)

- `--read-only` no longer lets a click on the Yes/OK button of a popup through (found live: Yes on the SU01 Delete Users dialog deleted the user); popup buttons are allowed only when they dismiss or navigate, also in the `@active/...` id form. Clicking a check box or radio button of a selection screen stays allowed under `--read-only` (documented decision).
- `element click` on a check box toggles it (it only ever checked it); `element fill` accepts true/false/1/0/yes/no/on/off/x for check boxes and radio buttons and the key or the displayed text for combo boxes (`INVALID_ARGUMENT` lists the available entries); the fill/click result reports `selected`, `key` and `display_value`.
- Grid paging: `screen read --offset N` on a lazily loading ALV grid (SM21, 2,732 rows) returned empty pages until something scrolled the grid there; the reader now scrolls to the rows a window needs and restores the scroll position. The first far scroll can cost SAP up to a minute once.
- Classic lists: the header row is the row the data rows align with, not the busiest row, so the SE16 result for TVARVC is a table again.
- `screen capture --format base64 --file` writes the file; a date-format hint taken from the field's previous text no longer produces a warning (it may be an earlier rejected input); error and hint polish (`TAB_NOT_FOUND` carries `tab_id` and `reason`, the inactive-tab hint names the tab id, `element get` answers `ELEMENT_NOT_FOUND`).
- USR02 credential-hash columns OCOD1-OCOD5, PWDSALT and PWDHISTORY (also table-qualified names such as `USR02-OCOD1`) are redacted like BCODE.

### Bulk screen reader (default)

- `screen read` can read the whole screen tree with one `GuiSession.GetObjectTree` call: `FAIRYFLY_SCREEN_READER=auto|bulk|legacy` (hidden `--tree-reader` overrides per read). **Bulk is the default** (`auto`): the output shape does not change (no `diagnostics` block unless a mode is chosen explicitly or the read had to fall back) and `FAIRYFLY_SCREEN_READER=legacy` restores the per-element reader. The output (`data.*`) is identical to the per-element reader on 18 live screens and 7 recorded fixtures; on Bigfox the 12 screen reads of the 10-task workload took 8.4 s legacy and 5.4 s bulk (-35%, whole workload -15%). Only 12 vetted properties are requested; `Selected` is never requested because it makes SAP GUI raise `RPC_E_SERVERFAULT` (and probably crashed SAP Logon), `AccLabel` and `Selected` are read per element. Password fields are blanked right after parsing, the raw tree is never logged. `auto` falls back to the per-element reader on any problem and reports why in `diagnostics.screen_reader`; `bulk` returns `OBJECT_TREE_UNAVAILABLE`; a server fault or three invalid answers in a row switch the bulk path off for the process. `--probe-all`, `screen find` and structure-less reads stay on the per-element reader.
- Diagnostics (hidden): `screen read --dump-object-tree` prints the raw, unredacted tree and `FAIRYFLY_BULK_FAULT=unsupported|garbage|wrongroot|fault|exception` injects tree failures; both need `FAIRYFLY_DIAG=1`.
- Shared, tested implementations of the display-text/redaction decisions and the plain-element metadata (`display_text_policy`, `element_metadata_builder`) now serve both readers.

### Performance (speed round 3)

- `transaction start` no longer sleeps a blind 100 ms after `SendCommand`/`StartTransaction`; `wait_for_completion` checks `Busy` immediately and polls every 20 ms (`SESSION_POLL_INTERVAL_MS`). The unused `ComGuiSession::send_vkey` was removed.
- HTML viewer reads (`read_html_viewer_text`) have a 300 ms budget (50 ms poll), retry only while the UI Automation document is missing or empty (a Codex review pointed out that a browser window may not have created its document yet), and reuse one `IUIAutomation`. `content_available` is unchanged on SM21 and RZ11 (it was already false there); a window-class gate for the generic shell probe exists but is off (`kGateGenericHtmlProbe`).
- DISPID lookup: a validated process-wide `Type` DISPID and type-first resolution for fresh wrappers; `Changeable` is read once per wrapper and `DisplayedText` misses on GuiShell are cached. Status bar reads need 5 round trips (3 with a known window id; message id/number only when a message exists). Dead response serialisation in `run_cli` removed.
- `tests/integration/compare_builds.ps1 -FullCompare` deep-compares elements, hierarchy, tabs and status bar between two builds; `-Screens` no longer clobbers the session id.
- Measured on Bigfox (10 Basis tasks, 45 invocations, best of 3, debug logging off): 26.5 s to 21.9 s (-17%); screen content identical on 18 screens.

## 2026.09.30 (2026-10-02)

### Added (release engineering)

- `LICENSE`: Business Source License 1.1 (licensor DataZoo GmbH, same terms as DataZooDE/erpl), `THIRD_PARTY_NOTICES.md`, README sections "Download", "License" and "Code signing" (including a privacy statement).
- Version information resource in `fairyfly.exe` (`ProductName fairyfly`, `ProductVersion` equal to `fairyfly --version`), checked in CI.
- `release.yml`: tag-triggered build and test, optional Azure Artifact Signing, GitHub release with `SHA256SUMS`; `docs/SIGNING.md` (the free SignPath Foundation programme is not available for a non-OSI licence); `.github/CODEOWNERS`.

### Changed

- Remote MCP, stateless era aligned with the published 2026-07-28 specification (verified 2026-10-02): a request is modern when `_meta` (prefixed `io.modelcontextprotocol/protocolVersion` or plain) says 2026-07-28 or later, the method is `server/discover` or the `MCP-Protocol-Version` header is 2026-07-28. Modern requests must carry `MCP-Protocol-Version` (equal to the body), `Mcp-Method` and, for `tools/call`/`resources/read`/`prompts/get`, `Mcp-Name` (with `=?base64?...?=` decoding); otherwise HTTP 400 with JSON-RPC -32020 naming the header, before any tool runs. Modern unknown methods, `ping` and `logging/setLevel` answer 404 with -32601; modern results carry `_meta["io.modelcontextprotocol/serverInfo"]`; prefixed and plain `_meta` keys that disagree are 400 -32602. Legacy (2025-06-18, 2025-11-25) requests are unchanged. Clients that sent 2026-07-28 requests without these headers now get 400.

### Added

- Verb-level token scopes for the remote MCP endpoint: next to the family scope (`session`) a token can carry `<family>.<verb>` (`session.list`, `session.attach`, `screen.read`, `element.get`, ... one tool each; the valid verbs are generated from the command table, `gui_doctor` and `gui_batch` stay family-only). A call is allowed with the tool's family, its exact verb scope or `*`; `tools/list` and `gui_batch` items follow the same rule, `SCOPE_DENIED` now reads `token 'x' lacks scope 'session.disconnect' (or 'session')`. New error code `UNKNOWN_SCOPE` (unknown verb of a known family). The default scope of `mcp token create` is now `session.list,session.attach,connection.list,screen` (read-only), so a default token can no longer launch, log in or disconnect; existing tokens keep their family scopes unchanged. `--scope` input is case-insensitive.
- Remote MCP token option `--allow-selection-input` (needs `--tcode` and a read-only token; shown by `token list`, kept by `rotate`): the token may type into plain selection fields with `gui_element_fill`, but only on the initial screen of the transaction it started with `gui_transaction_start` (program and screen number recorded per token), never into grid cells, the command field or password/credential fields, and never commit (the read-only guard stays for every other action). New refusal codes `INPUT_NOT_ALLOWED`, `INPUT_SCREEN_DENIED`, `INPUT_TARGET_DENIED`; audit records of allowed fills carry `input_allowed: true` (never the value). SAP facts now also read `Info.Program` and `Info.ScreenNumber`.

- Remote MCP listener on http.sys (the Windows HTTP Server API) with in-kernel TLS: `fairyfly mcp --http --tls` serves HTTPS on the certificate bound by setup; the server runs unelevated and holds no private key.
- `fairyfly mcp setup` (certificate, URL ACL, TLS binding, optional firewall rule; self-elevates once; `--dry-run`, `--print-runbook`, `--yes`, verified by a real TLS round trip), `fairyfly mcp teardown` and `fairyfly mcp cert export`; `fairyfly mcp doctor` extended with elevation, URL ACL, TLS binding, certificate, firewall, port and TLS handshake checks.
- Config keys `server.tls` and `server.allow_ip`; flags `--tls/--no-tls`, `--allow-ip` and the flag-only `--insecure-http`.
- Server-level IP allow-list (`--allow-ip`, addresses or CIDR blocks, loopback always allowed): other peers get 403 `ADDRESS_NOT_ALLOWED` before anything else is checked.
- `mcp client-config` prints https URLs and the certificate trust hints (curl `--cacert`, `NODE_EXTRA_CA_CERTS`, `certutil`).

### Screen read

- `--text-contains` across tabs reports `tabs_searched`, `tabs_skipped` (`not_expanded`, `not_requested`, `busy_timeout`, `not_found`, `error`) and a `text_filter_note` (`0 matches in tabs [A]; tabs not expanded: [B, C] (use tab=...)`, also a Markdown line) when a tab was not searched or nothing matched, instead of a silent empty result. `--tab` still reads only that tab.
- `element fill` result: `value` is the value read back from the control (max 200 characters; credential fields keep `[REDACTED: reason]` and `value_redacted: true`), new `field` object (`type`, `max_length`, `numerical`, `required`, `input_kind`, `format_hint`, `format_hint_source`, `value_normalized`, `format_warning`; never a rejection) and `status_bar` / `status_message` only when the bar changed during the fill (a stale message from the previous action is no longer echoed).
- New error code `ELEMENT_ON_INACTIVE_TAB` (`element get`, `element click`, `element fill`; fields `tab_id`, `tab_text`, `tab_strip_id`, `hint`) and `element get --activate-tab` (MCP `activate_tab`), which selects the tab, reads the element and restores the previous tab (`tabs_activated`, `tabs_restored`).
- `element get` and `screen find` (JSON, Markdown, TOON) add `tooltip` for GuiButton, GuiTab, GuiCheckBox and GuiRadioButton, and `text` in `element get` when it differs from `value`; absent when empty.
- `screen capture`: the crop is always in native window pixels and applied before `--scale` (stated in the CLI help and the MCP tool text); the result reports `native_size`, `crop`, `crop_clamped` and `output_size`; a crop completely outside the window is `INVALID_ARGUMENT` with the native size; every crop goes through the processing path.
- `session list` and `session attach` report `server_time: null` / `server_time_source: "unavailable"` (per session in the list), `server_time_summary`, `server_time_note`, `client_time` and `client_utc_offset`: the scripting API exposes no SAP server clock, the PC clock is given as a labelled stand-in.
- `screen read --offset N` / MCP `offset`: grid and table reads can start at any row; the table JSON gets `offset`, `returned`, `total`, `next_offset` and `exposed_rows`, trailing empty padding rows are trimmed (`empty_rows_trimmed`) and the Markdown header explains `Total Rows`, `Visible Rows (viewport)` and `Returned Rows`.
- `--text-contains` filters the rows of grids and table controls (`rows_matched` / `rows_total`).
- The `only` selectors report the grids and trees they dropped (`suppressed`, plus a Markdown note); new `--only-tables` / `only=tables`.
- Redaction markers say why (`[REDACTED: field name matches password pattern]`); credential state flags such as `PASSWORD_EXT_PWD_STATE`, role names and profile names are no longer hidden for the words they contain.
- Fewer COM round trips: grid cells are not read when an `only` selector discards all grids, table-control columns and `--tab` strip lookups use one enumeration instead of an index loop.

### Changed

- cpp-httplib is removed; plain HTTP remains available on loopback for development and tests.
- The trusted-proxy mechanism is removed: `X-Forwarded-*` and `X-Fairyfly-Proxy-Secret` are ignored, the client address is the socket peer address (token `--ip` and audit `remote_addr` use it), the "proxy secret not set" warning and the `auth.proxy_secret_source` key are gone. A leftover Credential Manager entry `fairyfly:fairyfly-mcp-proxy` is unused and can be deleted.
- `server.host` is the URL prefix host: `127.0.0.1` (default), `+` (all interfaces) or a host name; `localhost` is treated as `127.0.0.1`. Plain HTTP on a non-loopback host is refused unless `--insecure-http` is given.

### Security

- Action status: a fresh type-W status message that asks for confirmation (EN/DE: "Press ENTER to continue", "Confirm ...", "Bestätigen Sie ...", "weiter mit Enter") after a submitting action is no longer reported as success; the result is an `ACTION_OUTCOME_UNVERIFIED` error with the message, `needs_confirmation: true` and a hint to send Enter if intended. Other W messages stay success with `warning: true`.

- Redaction: the "credential state name" exemption (`PASSWORD_EXT_PWD_STATE`, `Password status`, ...) now applies to input fields only when the field is known to be display-only, is not a password field and its value looks like a state label; a changeable or unknown-changeability field with such a name (and every fill echo) stays redacted. Display-only state fields (SU01 display) are still shown; labels, grid and report cells keep the exemption.

- Remote MCP over HTTP: `Mcp-Method` / `Mcp-Name` headers that are present are now validated against the body for legacy (2025-xx) requests too (400 + -32020, no provider call), and an `MCP-Protocol-Version` header naming a served version that differs from the body `_meta` protocol version is rejected in every era. Absent headers stay accepted on legacy requests.

- Documentation and tool texts: the `gui_element_fill` descriptions no longer claim that values are echoed nowhere (the result echoes the value read back, except for credential fields); `mcp token create --help`, docs/MCP.md and docs/MCP_REMOTE.md state that Enter/F8 EXECUTE a selection, so a token with `--allow-selection-input` must only list transactions whose execution is read-only.
- `element get --activate-tab` / `activate_tab`: the previously selected tab is recorded before each selection and restored through a scope guard on every exit path (read errors, wait failures, exceptions); a failing restore is reported as `tabs_restored: false` with `restore_error` (also on the error result of a failed read).
- Selection input: the guard lift of an authorized `gui_element_fill` now comes with handler-level live validation (`CommandHandler::set_selection_input_only`, restored on every path): the live control must be a changeable `GuiTextField`/`GuiCTextField` whose id, name, live label and tooltip name no credential (never password fields, combo boxes, check boxes, grid cells, ...), and the live program + screen number are re-read right before `SetText` and must equal the recorded initial screen, which also closes the window between the pre-call check and the write.
- Selection input (`--allow-selection-input`) hardening: the recorded initial screen is bound to the connection of the `gui_transaction_start` as well (a fill on another connection is `INPUT_SCREEN_DENIED`) and is cleared by the first later call of the token whose facts are empty or show another screen, so typing is only possible between the start and the first navigation (returning with F3 no longer re-enables it).
- Remote MCP T-code allowlist hardening: for a token with `--tcode`, `gui_menu_select` is denied and `gui_key_send` accepts only enter, f4, f8 and the page keys unless the token was created with the new `--allow-navigation` (only valid with `--tcode`, shown by `token list`). After every screen-acting call the transaction is read again; a token that ended outside its allowlist gets `tcode_left_allowlist` in the result (and the audit record) and its next screen call is denied until an allowed `gui_transaction_start` succeeds. Tokens without `--tcode` are unchanged.
- Codex review round 7: (1) selection input binds typing to the connection id and SAP session the `gui_transaction_start` actually used (taken from its result and the facts lookup, also under automatic single-connection resolution); an unknown or different connection/session on either side is `INPUT_SCREEN_DENIED`. (2) The live control check reads Type, Id, Name, Changeable, labels and tooltips strictly: a failed read refuses with `INPUT_TARGET_DENIED` naming the property instead of turning into an empty string; members a control type does not have (AccLabel, a left label, tooltips) stay empty and allowed. (3) Credential-state values are shown only when they are empty, a short number/date/time, or made of words from a fixed EN/DE state vocabulary (`Production Password`, `locked`, `gesperrt`); the length/whitespace heuristic is gone, so a 7-character secret in a `PASSWORD_*_STATE` display field stays redacted. (4) A present `MCP-Protocol-Version` header must equal the body `_meta` version in every era (400 -32020), also when the header version is unsupported; an unsupported header alone is still -32022. (5) A confirmation-like W status after a submitting action is `ACTION_OUTCOME_UNVERIFIED` (`needs_confirmation`) even when its text equals the previous message, and question-style prompts (EN/DE: "Do you want to", "Continue? (Y/N)", "Moechten Sie", "fortfahren", "trotzdem", ...) count as confirmation prompts.

## 0.2.0

Breaking release: a hard switch to a noun/verb CLI and `gui_<noun>_<verb>` MCP tool names, with no compatibility aliases. See [docs/CLI.md](docs/CLI.md#migrating-from-the-flat-commands) for the full old-to-new tables.

### Changed (breaking)

- CLI restructured into groups: `session` (list, attach, launch, login, disconnect), `connection list`, `screen` (read, find, capture), `menu` (list, select), `element` (get, click, fill, f4), `key send`, `popup close`, `transaction start`, `credentials` (unchanged), and the root verbs `doctor` and `batch`. The old flat commands (`list`, `attach`, `launch`, `login`, `disconnect`, `connections`, `get`, `click`, `fill`, `press_f4`, `send-key`, `close`, `tcode`, `screen menu`) are removed.
- `serve` is now `mcp`. `fairyfly mcp [options]` starts the stdio MCP server; `mcp` has an optional subcommand (`mcp tools [--markdown]` prints the tool table).
- MCP tools renamed from `sap_*` to `gui_<noun>_<verb>` (for example `sap_click` is `gui_element_click`, `sap_tcode` is `gui_transaction_start`). Old names are unknown tools.
- `fairyfly batch` lines use the new command paths; `mcp` inside `batch` returns `MCP_UNAVAILABLE` (was `SERVE_UNAVAILABLE`).
- Audit records: `cmd` is the CLI path (`element click`, `session attach`, ...); server lifecycle records use `cmd: "mcp"`. `redact_argv` recognises the `element fill` shape.
- Error hints and generated Markdown hints name the new commands.

### Added

- Command table (`src/command_table.*`) as the single source for CLI paths, root help sections, tool names, tool families and the audit command.
- Root `--help` grouped by section (SESSION, CONNECTION, SCREEN, MENU, ELEMENT, KEY, POPUP, TRANSACTION, CREDENTIALS, MCP SERVER, SYSTEM, GLOBAL FLAGS). Global options also work after the noun/verb (`fairyfly screen read --read-only`).
- `mcp --tools <families>` restricts the exposed tool families (unknown family: exit code 99, `UNKNOWN_FAMILY`).
- `mcp tools [--markdown]` prints the tool table; docs/MCP.md embeds it and a unit test keeps it in sync.
- `ToolSpec::family` and `ServeOptions::families` (additive changes to the MCP types contract).
- Unit tests for the command table, help completeness, global-option fallthrough, the `--tools` filter and the removed command names.

## 0.1.0

Initial release: SAP GUI automation CLI (attach, launch, login, tcode, click, fill, get, screen read/find/capture, batch, credentials, audit trail) and the stdio MCP server.
