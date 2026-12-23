<#
.SYNOPSIS
  Live check of the list export under --read-only (2026-12-23, "program + fields"): a list is saved to a local
  file through SAP's own popups in English or German, and the answers that are not the export's stay refused.

.DESCRIPTION
  Requires a running SAP GUI session logged on in English or German (logon language EN or DE) with display
  authorization for SE16, sitting on any screen, and SAP GUI allowed to write to the local temp folder (the
  SAP GUI security dialog may ask once). Default session /app/con[0]/ses[0] (override with -Session). Every
  action runs under --read-only; the only fills use --allow-fill on the selection field and on the file dialog's
  path and file name. Nothing is written in SAP; the one local file is deleted at the end, and the script ends
  with `transaction start /n`.

  Screens and transaction: SE16, table T000, Execute: the result list (classic list or ALV list, depending on
  the user's SE16 settings). The popups are SAP's own:
    "Save list in file..." / "Liste in Datei sichern..."  program SAPLSPO5 (0100-0130), the format options
    the file dialog ("Save File", title set by the caller)  program SAPLSFES, usr/ctxtDY_PATH, usr/ctxtDY_FILENAME
    "Export as" (ALV, -CheckExportAs)                       program SAPLSALV_GUI_CUL_CONFIGURATION 1000/1500

  Steps:
    1. `session attach`; the session's language must be EN or DE (else exit 2).
    2. SE16 T000, Enter, F8: the result list.
    3. Shift+F8 on the list (not an export answer).                                   expect READ_ONLY_REFUSED vkey:20
    4. `menu select` System/List/Save/Local File (DE: System/Liste/Sichern/Lokale Datei).  expect success, popup SAPLSPO5
    5. Shift+F8 on that popup (only "Export as" takes it).                            expect READ_ONLY_REFUSED vkey:20
    6. Enter on it (Continue, the first format "Unconverted").                        expect success, the file dialog
    7. Fill the path (%TEMP%) and a unique file name with --allow-fill, Enter (Generate).  expect success, the file exists
    8. With -CheckExportAs (needs an ALV list: SE16's classic T000 list on A4H has no such menu, the step is then
       skipped): `menu select` -ExportAsMenu on the list, then Shift+F8 on "Export as" when its
       destination reads Local.                                                       expect success; F12 closes what follows

  Run from the repository root after building (Release):
    powershell -NoProfile -File tests\integration\export_live.ps1
    powershell -NoProfile -File tests\integration\export_live.ps1 -Session /app/con[0]/ses[1] -CheckExportAs

  Exit code: 0 all checks passed, 1 a check failed, 2 the environment is not ready.

.PARAMETER Exe            Path to fairyfly.exe (default: build\Release\fairyfly.exe, then build\bin\Release\fairyfly.exe).
.PARAMETER Session        SAP session path to attach (default /app/con[0]/ses[0]).
.PARAMETER SaveMenu       The menu path to the list's local-file save (default by logon language).
.PARAMETER CheckExportAs  Also check the ALV "Export as" dialog (needs an ALV list).
.PARAMETER ExportAsMenu   The menu path to "Export as" (default by logon language: List/Export/Spreadsheet...).
#>
param(
    [string]$Exe = '',
    [string]$Session = '/app/con[0]/ses[0]',
    [string]$SaveMenu = '',
    [switch]$CheckExportAs,
    [string]$ExportAsMenu = ''
)

$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
if (-not $Exe) {
    $Exe = Join-Path $repoRoot 'build\Release\fairyfly.exe'
    if (-not (Test-Path -LiteralPath $Exe)) {
        $alt = Join-Path $repoRoot 'build\bin\Release\fairyfly.exe'
        if (Test-Path -LiteralPath $alt) { $Exe = $alt }
    }
}
if (-not (Test-Path -LiteralPath $Exe)) { Write-Host "fairyfly.exe not found: $Exe"; exit 2 }
$env:FAIRYFLY_AUDIT = '0'
Remove-Item Env:FAIRYFLY_GUARD -ErrorAction SilentlyContinue

$script:Failures = 0
function Check([string]$Name, [bool]$Ok, [string]$Detail = '') {
    if ($Ok) { Write-Host "PASS  $Name" }
    else { Write-Host "FAIL  $Name $Detail"; $script:Failures++ }
}

function Invoke-FFJson([string[]]$FfArgs) {
    $out = & $Exe @FfArgs '--output' 'json' 2>$null | Out-String
    try { return $out | ConvertFrom-Json } catch { return [pscustomobject]@{ status = 'unparsable'; raw = $out } }
}

function Expect-Refused($R, [string]$Name, [string]$RulePrefix) {
    $code = if ($R.error) { [string]$R.error.code } else { '' }
    $rule = if ($R.error) { [string]$R.error.rule } else { '' }
    Check $Name (($code -eq 'READ_ONLY_REFUSED') -and $rule.StartsWith($RulePrefix)) "code=$code rule=$rule"
}

function Detail($R) { "code=" + [string]$R.error.code + " rule=" + [string]$R.error.rule }

# The active window's id and title, read through `screen read` (screen_id is the active window).
function Active-Window($RO) {
    $r = Invoke-FFJson (@('screen', 'read', '--only', 'editable') + $RO)
    $id = [string]$r.data.screen_id   # the active window: /app/con[0]/ses[0]/wnd[N]
    return [pscustomobject]@{ id = $id; title = [string]$r.data.title }
}

# 1. attach and check the logon language
$attach = Invoke-FFJson @('session', 'attach', '--session-id', $Session)
if ($attach.status -ne 'success') { Write-Host "cannot attach $Session"; exit 2 }
$conn = [string]$attach.data.connection_file_id   # the saved connection (fairyfly.<n>.con)
$sessions = Invoke-FFJson @('session', 'list')
$entry = $null
foreach ($c in @($sessions.data.connections)) {
    foreach ($s in @($c.sessions)) { if ([string]$s.id -eq $Session) { $entry = $s } }
}
$lang = if ($entry) { ([string]$entry.language).ToUpperInvariant() } else { '' }
if ($lang -in @('EN', 'E')) {
    if (-not $SaveMenu) { $SaveMenu = 'System/List/Save/Local File' }
    if (-not $ExportAsMenu) { $ExportAsMenu = 'List/Export/Spreadsheet...' }
} elseif ($lang -in @('DE', 'D')) {
    if (-not $SaveMenu) { $SaveMenu = 'System/Liste/Sichern/Lokale Datei' }
    if (-not $ExportAsMenu) { $ExportAsMenu = 'Liste/Exportieren/Tabellenkalkulation...' }
} else {
    Write-Host "session language is '$lang', this check needs an English or German logon"; exit 2
}
$RO = @('--read-only', '--connection', $conn)
$file = "fairyfly_export_live_$([DateTime]::UtcNow.ToString('yyyyMMddHHmmss')).txt"
$dir = [IO.Path]::GetTempPath()
$path = Join-Path $dir $file

try {
    # 2. SE16 T000 result list
    $r = Invoke-FFJson (@('transaction', 'start', 'SE16') + $RO)
    if ($r.status -ne 'success') { Write-Host 'SE16 did not start'; exit 2 }
    $r = Invoke-FFJson (@('element', 'fill', 'wnd[0]/usr/ctxtDATABROWSE-TABLENAME', 'T000', '--allow-fill') + $RO)
    if ($r.status -ne 'success') { Write-Host 'cannot fill the table name'; exit 2 }
    [void](Invoke-FFJson (@('key', 'send', 'enter') + $RO))
    $r = Invoke-FFJson (@('key', 'send', 'f8') + $RO)
    if ($r.status -ne 'success') { Write-Host ("F8 on the selection screen failed: " + (Detail $r)); exit 2 }

    # 3. Shift+F8 on the list
    $r = Invoke-FFJson (@('key', 'send', 'shift+f8') + $RO)
    Expect-Refused $r 'Shift+F8 on the list is refused' 'vkey:20'

    # 4. the list's local-file save
    $r = Invoke-FFJson (@('menu', 'select', $SaveMenu) + $RO)
    Check "menu $SaveMenu runs" ($r.status -eq 'success') (Detail $r)
    $w = Active-Window $RO
    Check 'the list-save popup is open' ($w.id -match 'wnd\[[1-9]\]') "window=$($w.id) title=$($w.title)"

    # 5. Shift+F8 is no answer of that popup
    $r = Invoke-FFJson (@('key', 'send', 'shift+f8', '--window', 'wnd[1]') + $RO)
    Expect-Refused $r 'Shift+F8 on the list-save popup is refused' 'vkey:20'

    # 6. Continue with the first format
    $r = Invoke-FFJson (@('key', 'send', 'enter', '--window', 'wnd[1]') + $RO)
    Check 'Enter (Continue) on the list-save popup runs' ($r.status -eq 'success') (Detail $r)

    # 7. the file dialog: path and name, Generate
    $r = Invoke-FFJson (@('element', 'fill', 'wnd[1]/usr/ctxtDY_PATH', $dir, '--allow-fill') + $RO)
    Check 'fill the file dialog path with --allow-fill' ($r.status -eq 'success') (Detail $r)
    $r = Invoke-FFJson (@('element', 'fill', 'wnd[1]/usr/ctxtDY_FILENAME', $file, '--allow-fill') + $RO)
    Check 'fill the file name with --allow-fill' ($r.status -eq 'success') (Detail $r)
    $r = Invoke-FFJson (@('key', 'send', 'shift+f8', '--window', 'wnd[1]') + $RO)
    Expect-Refused $r 'Shift+F8 on the file dialog is refused' 'vkey:20'
    $r = Invoke-FFJson (@('key', 'send', 'enter', '--window', 'wnd[1]') + $RO)
    Check 'Enter (Generate) on the file dialog runs' ($r.status -eq 'success') (Detail $r)
    Start-Sleep -Seconds 2
    Check 'the list was saved to the local file' (Test-Path -LiteralPath $path) $path

    # 8. the ALV "Export as" dialog
    if ($CheckExportAs) {
        $r = Invoke-FFJson (@('menu', 'select', $ExportAsMenu) + $RO)
        if ([string]$r.error.code -eq 'MENU_ITEM_NOT_FOUND') {
            # SE16's classic list on A4H has no such menu (its Edit/Download... is the list-save popup above)
            Write-Host "SKIP  Export as: this list has no menu '$ExportAsMenu' (pass -ExportAsMenu for an ALV list)"
        } else {
            Check "menu $ExportAsMenu runs" ($r.status -eq 'success') (Detail $r)
            $w = Active-Window $RO
            Check 'the Export as dialog is open' ($w.id -match 'wnd\[[1-9]\]') "window=$($w.id) title=$($w.title)"
            $r = Invoke-FFJson (@('key', 'send', 'shift+f8', '--window', 'wnd[1]') + $RO)
            Check 'Shift+F8 (Export to...) on Export as with destination Local runs' ($r.status -eq 'success') (Detail $r)
        }
        for ($i = 0; $i -lt 2; $i++) {
            $w = Active-Window $RO
            if ($w.id -notmatch 'wnd\[[1-9]\]') { break }
            Write-Host "      closing $($w.id) '$($w.title)'"
            [void](Invoke-FFJson (@('key', 'send', 'f12', '--window', $w.id) + $RO))
        }
    }
}
finally {
    for ($i = 0; $i -lt 3; $i++) {   # leave no popup open
        $w = Active-Window @('--connection', $conn)
        if ($w.id -notmatch 'wnd\[[1-9]\]') { break }
        [void](Invoke-FFJson @('key', 'send', 'f12', '--window', $w.id, '--connection', $conn))
    }
    [void](Invoke-FFJson @('transaction', 'start', '/n', '--connection', $conn))
    if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Force }
}

if ($script:Failures -gt 0) { Write-Host "$script:Failures check(s) failed"; exit 1 }
Write-Host 'all checks passed'
exit 0
