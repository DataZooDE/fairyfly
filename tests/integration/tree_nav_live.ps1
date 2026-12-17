<#
.SYNOPSIS
  Live check of tree paths, the grid toolbar menu and table control rows (2026-12-17).

.DESCRIPTION
  Requires a running SAP GUI session on the SAP Easy Access screen (SESSION_MANAGER, the user menu or SAP menu tree
  visible) with display authorizations for SE16N and, with -Order, VA03. Default session /app/con[0]/ses[0]. Nothing
  is saved; the script ends with `transaction start /n`.

  Steps:
    1. `session attach`.
    2. Easy Access tree: `element click <tree> --tree-path <TreePath> --tree-action select`.  expect success, walked_keys
    3. The same path with a last segment that matches nothing.                              expect TREE_PATH_NOT_FOUND + candidates
    4. `screen read`: nodes under collapsed folders carry hidden: true (reported, not failed: depends on the menu).
    5. SE16N, table T000, F8: the result ALV. Under --read-only, Export > "Spreadsheet" is judged by its entry:
       expect READ_ONLY_REFUSED (an export is not proven safe); without --read-only -MenuEntry opens the
       dropdown and selects the entry (only with -RunExport, it opens a save dialog that is closed with F12).
    6. With -Order: VA03 <Order>, Enter: `element click <items table control> --row 0`.          expect success

  The default TreePath is for a German logon ("Werkzeuge > ABAP Workbench > Übersicht"); for English pass
  -TreePath "Tools > ABAP Workbench > Overview".

  Run from the repository root after building (Release):
    powershell -NoProfile -File tests\integration\tree_nav_live.ps1
    powershell -NoProfile -File tests\integration\tree_nav_live.ps1 -TreePath "Tools > ABAP Workbench > Overview" -Order 4711

  Exit code: 0 all checks passed, 1 a check failed, 2 the environment is not ready.

.PARAMETER Exe        Path to fairyfly.exe (default: build\Release\fairyfly.exe, then build\bin\Release\fairyfly.exe).
.PARAMETER Session    SAP session path to attach (default /app/con[0]/ses[0]).
.PARAMETER TreePath   Path in the Easy Access tree, " > " between the node texts.
.PARAMETER Order      A sales order to open in VA03 for the table control check (skipped when empty).
.PARAMETER RunExport  Really select the export entry (without --read-only).
#>
param(
    [string]$Exe = '',
    [string]$Session = '/app/con[0]/ses[0]',
    [string]$TreePath = "Werkzeuge > ABAP Workbench > $([char]0x00DC)bersicht",
    [string]$Order = '',
    [switch]$RunExport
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

$script:Failures = 0
function Check([string]$Name, [bool]$Ok, [string]$Detail = '') {
    if ($Ok) { Write-Host "PASS  $Name" }
    else { Write-Host "FAIL  $Name $Detail"; $script:Failures++ }
}

function Invoke-FFJson([string[]]$FfArgs) {
    $out = & $Exe @FfArgs '--output' 'json' 2>$null | Out-String
    try { return $out | ConvertFrom-Json } catch { return [pscustomobject]@{ status = 'unparsable'; raw = $out } }
}

$Tree = 'wnd[0]/usr/cntlIMAGE_CONTAINER/shellcont/shell/shellcont[0]/shell'
$Grid = 'wnd[0]/usr/cntlRESULT_LIST/shellcont/shell'

$attach = Invoke-FFJson @('session', 'attach', $Session)
if ($attach.status -ne 'success') { Write-Host "cannot attach $Session"; exit 2 }
$conn = [string]$attach.data.connection_id
$C = @('--connection', $conn)

try {
    # 2. a tree path
    $r = Invoke-FFJson (@('element', 'click', $Tree, '--tree-path', $TreePath, '--tree-action', 'select') + $C)
    if ($r.status -ne 'success' -and [string]$r.error.code -eq 'ELEMENT_NOT_FOUND') {
        Write-Host 'the Easy Access tree is not on the screen'; exit 2
    }
    Check "tree path '$TreePath' selects a node" ($r.status -eq 'success' -and @($r.data.walked_keys).Count -ge 2) `
        ("code=" + [string]$r.error.code + " segment=" + [string]$r.error.segment)

    # 3. a missing segment
    $r = Invoke-FFJson (@('element', 'click', $Tree, '--tree-path', "$TreePath > NoSuchNodeXYZ", '--tree-action', 'select') + $C)
    Check 'a missing segment returns TREE_PATH_NOT_FOUND with candidates' `
        ([string]$r.error.code -eq 'TREE_PATH_NOT_FOUND') ("code=" + [string]$r.error.code)

    # 4. hidden nodes (informational)
    $read = Invoke-FFJson (@('screen', 'read', '--no-tabs') + $C)
    $hidden = ($read | ConvertTo-Json -Depth 40 | Select-String -Pattern '"hidden":\s*true' -AllMatches).Matches.Count
    Write-Host "INFO  $hidden tree node(s) marked hidden"

    # 5. SE16N T000 and the Export menu
    $r = Invoke-FFJson (@('transaction', 'start', 'SE16N') + $C)
    if ($r.status -ne 'success') { Write-Host 'SE16N did not start'; exit 2 }
    [void](Invoke-FFJson (@('element', 'fill', 'wnd[0]/usr/ctxtGD-TAB', 'T000') + $C))
    [void](Invoke-FFJson (@('key', 'send', 'enter') + $C))
    [void](Invoke-FFJson (@('key', 'send', 'f8') + $C))
    $r = Invoke-FFJson (@('--read-only', 'element', 'click', "$Grid/btn_&MB_EXPORT", '--menu-item', 'Spreadsheet') + $C)
    Check 'under --read-only an export menu entry is refused' ([string]$r.error.code -eq 'READ_ONLY_REFUSED') `
        ("code=" + [string]$r.error.code + " rule=" + [string]$r.error.rule)
    $r = Invoke-FFJson (@('element', 'click', "$Grid/btn_&MB_EXPORT", '--menu-item', 'NoSuchEntryXYZ') + $C)
    Check 'an unknown menu entry returns MENU_ITEM_NOT_FOUND with candidates' `
        ([string]$r.error.code -eq 'MENU_ITEM_NOT_FOUND' -and @($r.error.candidates).Count -gt 0) ("code=" + [string]$r.error.code)
    [void](Invoke-FFJson (@('key', 'send', 'f12') + $C))
    if ($RunExport) {
        $r = Invoke-FFJson (@('element', 'click', "$Grid/btn_&MB_EXPORT", '--menu-item', 'Spreadsheet') + $C)
        Check 'Export > Spreadsheet runs' ($r.status -eq 'success') ("code=" + [string]$r.error.code)
        [void](Invoke-FFJson (@('key', 'send', 'f12', '--window', '@active') + $C))
    }

    # 6. a table control row
    if ($Order) {
        [void](Invoke-FFJson (@('transaction', 'start', 'VA03') + $C))
        [void](Invoke-FFJson (@('element', 'fill', 'wnd[0]/usr/ctxtVBAK-VBELN', $Order) + $C))
        [void](Invoke-FFJson (@('key', 'send', 'enter') + $C))
        $table = 'wnd[0]/usr/tabsTAXI_TABSTRIP_OVERVIEW/tabpT\01/ssubSUBSCREEN_BODY:SAPMV45A:4400/subSUBSCREEN_TC:SAPMV45A:4900/tblSAPMV45ATCTRL_U_ERF_AUFTRAG'
        $r = Invoke-FFJson (@('element', 'click', $table, '--row', '0') + $C)
        Check 'a table control row is selected' ($r.status -eq 'success' -and $r.data.action -eq 'select_table_row') `
            ("code=" + [string]$r.error.code)
    }
}
finally {
    [void](Invoke-FFJson (@('transaction', 'start', '/n') + $C))
}

if ($script:Failures -gt 0) { Write-Host "$script:Failures check(s) failed"; exit 1 }
Write-Host 'all checks passed'
exit 0
