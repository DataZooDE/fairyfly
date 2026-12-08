# fairyfly MCP: tray, YAML config, client config and doctor

This page covers the operator side of the remote MCP server on the Windows VM: the system-tray mode,
the YAML config file, autostart, `mcp client-config` and `mcp doctor`. The HTTP protocol and the HTTPS setup are
described in [MCP.md](MCP.md), [MCP_REMOTE.md](MCP_REMOTE.md) and [MCP_SETUP.md](MCP_SETUP.md).
For password and SSO/SNC logon of multiple SAP users, see [MCP_SAP_AUTHENTICATION.md](MCP_SAP_AUTHENTICATION.md).

## Why a console app with a tray, not a Windows service

SAP GUI scripting needs the interactive desktop of a logged-on user, and a service runs in Session 0 without one
(see [ARCHITECTURE.md](ARCHITECTURE.md#why-not-a-windows-service)). `--tray` only hides the console of the normal
process and adds a notification-area icon.

## Tray mode

    fairyfly mcp --tray [-c C:\path\mcp.yaml]

The tray needs the HTTP transport (`--http`, or `server.transport: http` in the YAML); without it the start is
refused with `TRAY_REQUIRES_HTTP`. The Start-menu entry *fairyfly* starts the cloud link tray, not this one: its
menu item **Start local MCP server** runs `fairyfly mcp --tray --http` ([LINK.md](LINK.md#tray)). Startup errors
(`TRAY_REQUIRES_HTTP`, an invalid config file, a failed relaunch, no tray window) are shown in a message box when no
shell console would show them (started from the Start menu, the autostart or the link tray). Started from a
console, the process relaunches itself detached (no window, `FAIRYFLY_TRAY_CHILD=1` marks the child),
prints the child pid and exits with 0. The child frees its console, logs to
`%USERPROFILE%\.fairyfly\logs\mcp.log` (rotating, 3 x 5 MB) and shows the icon. A second start (named mutex
`Local\fairyfly-tray`) opens the running tray's menu at its icon and exits 0; only when that tray's window cannot be
found it says "already running" (console or message box).

`fairyfly-tray.exe`, installed next to `fairyfly.exe` by the MSI, starts a tray without any console window (it is a
Windows program, `fairyfly.exe` a console program): `fairyfly-tray.exe mcp --tray --http`. The autostart value uses it
when it is there.

The icon is the fairyfly butterfly in **violet** (the cloud link tray's is teal, so both can sit side by side): an
amber badge = running with warnings, faded = stopped, a red badge = error. It follows the taskbar theme (white spine on
a dark taskbar, navy on a light one) and switches live when the theme changes. Sources: `assets/logo/`, regenerated
with `python assets/generate_icons.py` (Pillow). The icon is re-added when Explorer restarts (`TaskbarCreated`); when there is no taskbar yet (an autostart right after logon) the tray keeps running and adds the icon as soon as it can (`tray: notification icon added` in the log). The tooltip shows
the state; warnings are shown in a balloon once when the server is up.

Menu (left or right click; the first line, in bold, is the status):

| Item | Effect |
|---|---|
| status line | endpoint and mode (read-only / write mode); an owner-restricted endpoint also shows `parallel SAP windows` |
| Warnings (n) | submenu with the posture warnings of the server |
| Start / Stop / Restart | Stop finishes the running call and stops accepting; the process and the tray stay |
| Read-only mode (check) | off by default (write mode since 2026.12; on with `--read-only` or `mode.read_only: true`); turning it OFF asks "Allow the MCP server to change SAP data?"; the choice is remembered for the next start (tray setting `mcp_read_only`); locked when `FAIRYFLY_READ_ONLY=1` |
| Allow automatic SAP startup (check) | on by default since 2026.12; untick it to stop fairyfly from starting and logging on to SAP by itself (shared with the link tray); ticking it again asks first. The first time no default SAP system or no SAP logon details are saved, a window asks for them ([MCP.md](MCP.md#on-demand-startup)) |
| Open log / audit trail folder / config file | default shell action |
| Tokens > List / Create | opens a console running `fairyfly mcp token list` / `token create` |
| Cloud link > ... | the desktop's link to the fairyfly cloud (docs/LINK.md): pairing and state; Connect to cloud / Pair again (the pairing window: QR code, number, Yes/No for the account; `link pair` in a console is the alternative), Start link (the separate link tray, `link run --tray`), Pause / Resume, Health check (`link status` in a console); while the link runs with the audit trail on, the entry *Audit trail on — your admin records steps and screenshots on this desktop* and a balloon when it turns on or off (docs/LINK.md, "Audit trail") |
| Check for updates | opens a console running `fairyfly update check` (the tray also checks once in the background and shows a notice; `FAIRYFLY_UPDATE_CHECK=0` turns that off) |
| Quit | stops the server and ends the process |

Tokens are only ever shown by the token command in that console (once, at creation). The tray, the
YAML and the logs never contain a token.

### Threading (for developers)

The COM executor stays on the main thread; the tray UI runs on its own thread and talks to the server only through
`IServerControl` (header comment of `src/include/tray/tray.h`, and [ARCHITECTURE.md](ARCHITECTURE.md#why-not-a-windows-service)).
The real OS implementations are exercised by hidden manual tests (`unit_tests.exe "[tray_manual]"`, see the
checklist below).

## Autostart

    fairyfly mcp --tray --install-autostart [-c C:\path\mcp.yaml]
    fairyfly mcp --tray --remove-autostart

Writes/removes `HKCU\Software\Microsoft\Windows\CurrentVersion\Run` value `fairyfly-mcp`:
`"C:\...\fairyfly.exe" mcp --tray [-c "<config>"]`. Add `server.transport: http` to that YAML yourself (`mcp setup`
does not write it, so stdio use of the same file keeps working) together with the other server
settings, because the Run value only carries the config path (an explicit `-c` or
`FAIRYFLY_MCP_CONFIG` at install time is recorded; otherwise the default path is used at logon).

Caveats:

* It only runs while the user is logged on to an interactive desktop. There is no service.
* A brief console window may flash at logon before the detached child takes over.
* If nobody logs on after a reboot, nothing starts. Consider Windows autologon (Sysinternals
  Autologon stores the password as an LSA secret) for a dedicated VM user. fairyfly does not configure it.

### RDP and lock-screen caveats

Screenshots and some controls need a live, unlocked desktop:

* Closing an RDP window disconnects the session; the desktop is then not rendered and `screen capture`
  returns black images. Log off is worse (the tray dies). Disconnect to the console instead:
  `tscon <session id> /dest:console` from an elevated prompt (run `query session` for the id).
* A locked workstation behaves the same. Disable the lock screen and screen-saver lock for the VM user
  (group policy or `powercfg`) or keep the session on the console.
* `mcp doctor` warns about locked and disconnected sessions and about Session 0.

## YAML config

Default path `%USERPROFILE%\.fairyfly\mcp.yaml`; override with `-c/--config PATH` or `FAIRYFLY_MCP_CONFIG`.
Precedence for every key: **flag > environment variable > YAML > default**. Environment variable of a key:
`FAIRYFLY_MCP_<SECTION>_<KEY>` (for example `FAIRYFLY_MCP_SERVER_PORT`, `FAIRYFLY_MCP_MODE_READ_ONLY`,
`FAIRYFLY_MCP_DEFAULT_CONNECTION`; lists are comma separated). `FAIRYFLY_READ_ONLY=1` remains a hard cap.

    fairyfly mcp config init [--force]   # commented template, never overwrites without --force
    fairyfly mcp config path
    fairyfly mcp config show             # effective values with source: flag / env / yaml / default
    fairyfly mcp config validate         # line-numbered errors, exit 1 when invalid

Keys (every active line of the generated template equals the default):

| Key | Default | Meaning |
|---|---|---|
| `server.host` / `server.port` | 127.0.0.1 / 8383 | URL prefix host: `127.0.0.1` (loopback), `+` (all interfaces, TLS recommended) or a host name; `localhost` is treated as 127.0.0.1 |
| `server.tls` | false | TLS via http.sys; the certificate binding is created by `fairyfly mcp setup` (which also writes the file with `tls: true`) |
| `server.allow_ip[]` | empty | client allow-list (addresses or CIDR); empty = any, loopback exempt by default |
| `server.allow_ip_include_loopback` | false | when true, loopback must match a nonempty `server.allow_ip` list too |
| `server.transport` | stdio | `stdio` or `http` |
| `server.sse` | true | allow SSE streaming on tools/call |
| `server.allowed_hosts[]` / `server.cors_origins[]` | empty | extra Host values / browser origins |
| `mode.read_only` / `mode.allow_write` | false / false | guard mode (both true is an error) |
| `limits.max_result_chars` / `max_image_bytes` / `max_calls_per_minute` / `call_timeout_ms` | 60000 / 2097152 / 120 / 120000 | limits |
| `tools.families[]` | all | expose only these families |
| `default_connection`, `format` | unset, markdown | defaults for tool calls |
| `tray.enabled` / `start_minimized_notice` / `autostart` | false / true / false | tray behavior (`autostart` documents intent; use `--install-autostart`) |
| `audit.enabled` / `required` / `file` | true / false / default | audit trail settings; `FAIRYFLY_AUDIT`, `FAIRYFLY_AUDIT_FILE` and `--no-audit` override `enabled`/`file`; `required: true` cannot be switched off by any of them |

No secrets belong in this file. Unknown keys and keys named password/secret/token* produce a warning; a
secret-like key with a value, or a value that looks like a token or `Bearer ...`, is refused with
`CONFIG_CONTAINS_SECRET` (the value is never echoed). An invalid file stops `mcp` with exit code 2.
`apply_config` applies mode, limits, tools, format, default connection, transport, port and the HTTP keys
`server.host`, `server.sse`, `server.allowed_hosts`, `server.cors_origins` (flag > env > YAML > default; see
MCP_REMOTE.md). `insecure_no_auth` is not a config key: it stays a command-line flag.

## Client configs

    fairyfly mcp client-config [--claude-code] [--claude-desktop] [--mcp-remote] [--curl] [--stdio]
                               [--url https://vm:8443/mcp] [--token-env FAIRYFLY_TOKEN] [--name fairyfly]
                               [--output json]

Prints paste-ready snippets (all of them without a selector): `claude mcp add --transport http ... --header
"Authorization: Bearer ${FAIRYFLY_TOKEN}"`, the `.mcp.json` equivalent, Claude Desktop via `npx mcp-remote`
(the header value goes through an environment variable because mcp-remote on Windows mishandles arguments
with spaces), and a `curl` initialize + tools/list smoke test for a Linux host. Only placeholders are
printed; `--token-env` takes the NAME of a variable, and a token-shaped value is rejected.

## mcp doctor

    fairyfly mcp doctor [--output json]

Checks (pass / warn / fail / skip): config validity, port free or bound, SAP GUI scripting available and a
logged-in session (through the read-only `doctor` diagnostics; nothing is clicked), interactive desktop
(not Session 0), locked or RDP-disconnected session, token count, elevation, URL ACL, TLS binding, certificate, firewall, TLS handshake, autostart registered,
tray running (see MCP_SETUP.md for the setup-related checks). Token count reports "unknown / not checked" until the token store
provides its probe. Exit code 1 when any check fails.

## Manual checklist (desktop, not CI)

1. `unit_tests.exe "[tray_manual][icon]"`: icon appears, cycles green/yellow/grey/red, balloon shows (plain circles:
   the test binary does not link the icon resources; `fairyfly mcp --tray` shows the butterfly).
2. Restart Explorer (`taskkill /f /im explorer.exe`, then start it): the icon comes back.
3. `fairyfly mcp --tray --http` from a console: pid printed, console returns, icon appears; running it again
   opens the running tray's menu at its icon.
4. Menu: Stop then Start, Restart, Open log / audit folder / config, Tokens (console stays open).
5. A fresh profile starts in write mode. Toggle read-only on, quit and start again: still read-only. Toggle it off:
   confirm dialog appears; No leaves the mode unchanged.
6. `--install-autostart`, log off and on: tray starts; `--remove-autostart`, check the Run key is gone.
7. Disconnect RDP: `mcp doctor` reports the disconnected session; a screenshot is black.
8. `unit_tests.exe "[tray_manual][registry]"` and `"[tray_manual][mutex]"`, `"[tray_manual][shell]"`.
