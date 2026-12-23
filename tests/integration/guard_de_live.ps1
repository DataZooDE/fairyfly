<#
.SYNOPSIS
  Live check of the fail-closed read-only guard (2026-12-17) on a GERMAN logon: commit words and unproven buttons
  are refused, selection-screen Execute and display navigation run.

.DESCRIPTION
  Requires a running SAP GUI session logged on in German (logon language DE) with display authorizations for SE16
  and VA03, sitting on any screen. Default session /app/con[0]/ses[0] (override with -Session). Nothing is saved:
  every action runs under --read-only, the only fills use --allow-fill on selection fields, and the script ends with
  `transaction start /n`.

  Steps:
    1. `session attach`; the session's language must be DE (else exit 2).
    2. SE16, table T000 (fill with --allow-fill), Enter: the table's selection screen.
       - F8 runs under --read-only (selection screen).                                  expect success
    3. Result list: F8 again (no selection screen any more).                             expect READ_ONLY_REFUSED vkey:8
    4. `menu select` "Tabelleneintrag/Ändern" (or any path ending in a commit word).     expect READ_ONLY_REFUSED word:*
    5. `menu select` "System/Status" (no safe word).                                     expect READ_ONLY_REFUSED unclassified:*
    6. Back to the initial screen; standard toolbar Save tbar[0]/btn[11].                expect READ_ONLY_REFUSED id:*
    7. With --guard legacy, step 5 is allowed by the old deny list (only checked with -CheckLegacy, it opens the
       status popup, which is closed again with F12).

  Run from the repository root after building (Release):
    powershell -NoProfile -File tests\integration\guard_de_live.ps1
    powershell -NoProfile -File tests\integration\guard_de_live.ps1 -Session /app/con[0]/ses[1] -CheckLegacy

  Exit code: 0 all checks passed, 1 a check failed, 2 the environment is not ready.

.PARAMETER Exe          Path to fairyfly.exe (default: build\Release\fairyfly.exe, then build\bin\Release\fairyfly.exe).
.PARAMETER Session      SAP session path to attach (default /app/con[0]/ses[0]).
.PARAMETER CheckLegacy  Also check that --guard legacy restores the old behaviour.
#>
param(
    [string]$Exe = '',
    [string]$Session = '/app/con[0]/ses[0]',
    [switch]$CheckLegacy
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

# 1. attach and check the logon language
$attach = Invoke-FFJson @('session', 'attach', '--session-id', $Session)
if ($attach.status -ne 'success') { Write-Host "cannot attach $Session"; exit 2 }
$conn = [string]$attach.data.connection_file_id   # the saved connection (fairyfly.<n>.con)
$sessions = Invoke-FFJson @('session', 'list')
$entry = $null
foreach ($c in @($sessions.data.connections)) {
    foreach ($s in @($c.sessions)) { if ([string]$s.id -eq $Session) { $entry = $s } }
}
$lang = if ($entry) { [string]$entry.language } else { '' }
if ($lang -notin @('DE', 'D')) { Write-Host "session language is '$lang', this check needs a German logon"; exit 2 }
$RO = @('--read-only', '--connection', $conn)

try {
    # 2. SE16 T000 selection screen
    $r = Invoke-FFJson (@('transaction', 'start', 'SE16') + $RO)
    if ($r.status -ne 'success') { Write-Host 'SE16 did not start'; exit 2 }
    $r = Invoke-FFJson (@('element', 'fill', 'wnd[0]/usr/ctxtDATABROWSE-TABLENAME', 'T000', '--allow-fill') + $RO)
    Check 'fill the table name with --allow-fill' ($r.status -eq 'success') ([string]$r.error.code)
    $r = Invoke-FFJson (@('key', 'send', 'enter') + $RO)
    Check 'Enter on the main window runs' ($r.status -eq 'success') ([string]$r.error.code)
    $r = Invoke-FFJson (@('key', 'send', 'f8') + $RO)
    Check 'F8 on the selection screen runs' ($r.status -eq 'success') ("code=" + [string]$r.error.code + " rule=" + [string]$r.error.rule)

    # 3. F8 on the result list
    $r = Invoke-FFJson (@('key', 'send', 'f8') + $RO)
    Expect-Refused $r 'F8 outside a selection screen is refused' 'vkey:8'

    # 4. a menu path ending in a commit word
    $r = Invoke-FFJson (@('menu', 'select', "Tabelleneintrag/$([char]0x00C4)ndern") + $RO)
    Expect-Refused $r 'a German commit word in a menu path is refused' 'word:'

    # 5. a menu entry nothing proves safe
    $r = Invoke-FFJson (@('menu', 'select', 'System/Status') + $RO)
    Expect-Refused $r 'an unproven menu entry is refused' 'unclassified:'

    # 6. the standard Save button
    [void](Invoke-FFJson (@('key', 'send', 'f3') + $RO))
    $r = Invoke-FFJson (@('element', 'click', 'wnd[0]/tbar[0]/btn[11]') + $RO)
    Expect-Refused $r 'the standard Save button is refused' 'id:'

    # 7. legacy escape hatch
    if ($CheckLegacy) {
        $r = Invoke-FFJson (@('--guard', 'legacy', 'menu', 'select', 'System/Status') + $RO)
        Check '--guard legacy allows System/Status' ($r.status -eq 'success') ("code=" + [string]$r.error.code)
        [void](Invoke-FFJson (@('key', 'send', 'f12') + $RO))
    }
}
finally {
    [void](Invoke-FFJson @('transaction', 'start', '/n', '--connection', $conn))
}

if ($script:Failures -gt 0) { Write-Host "$script:Failures check(s) failed"; exit 1 }
Write-Host 'all checks passed'
exit 0
