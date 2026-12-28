# check_fltk_patch.ps1 - verify that every Pecia hook the FLTK patch calls is
# actually present in fltk.lib.
#
# Why this exists (2026-10-23): Fl_Menu.cxx calls peciaMenuShadowShown/Hidden and
# provides an empty fallback via /alternatename. If the library was built from
# patched sources but later rebuilt from pristine ones (or vice versa), the build
# stays green, the app runs, and the feature silently disappears - the menu
# shadow went missing exactly this way. Timestamps cannot catch it: 3_patch.bat
# copies unconditionally, and a copy sets mtime to "now", so "patches newer than
# lib" is not a reliable signal.
#
# So check the OUTPUT instead: extract every pecia* extern hook declared in the
# archived .cxx files AND every pecia* member function declared in FL/*.H (the
# 1.3.5 cache / sparse line-index patch adds no extern hooks), then make sure
# every name is inside fltk.lib. Patch a new hook in and the check follows.
#
# Fail closed (V-50): extracting 0 hooks is an error, never a pass.
#
# Exit 0 = hooks found and all present, 1 = no hooks / something missing.

param(
    [Parameter(Mandatory = $true)][string]$Lib,
    [Parameter(Mandatory = $true)][string]$PatchDir
)

$ErrorActionPreference = 'Stop'

if (-not (Test-Path -LiteralPath $Lib)) {
    Write-Output "MISSING_LIB $Lib"
    exit 1
}

if (-not (Test-Path -LiteralPath $PatchDir)) {
    Write-Output "MISSING_PATCH_DIR $PatchDir"
    exit 1
}

# Collect hook names from every archived .cxx/.H of the FLTK patch:
#   * extern ... peciaXxx(...) in .cxx (also tolerate extern "C")
#   * peciaXxx(...) declarations in FL/*.H (Fl_Text_Display cache/index methods)
$hooks = New-Object System.Collections.Generic.List[string]
$files = @(Get-ChildItem -LiteralPath $PatchDir -Recurse -File -Include *.cxx, *.H)
foreach ($f in $files) {
    $text = [IO.File]::ReadAllText($f.FullName)
    foreach ($m in [regex]::Matches($text, 'extern\s+(?:"C"\s+)?[\w\*\s]*?\b(pecia[A-Za-z0-9_]+)\s*\(')) {
        $name = $m.Groups[1].Value
        if (-not $hooks.Contains($name)) { $hooks.Add($name) }
    }
    if ($f.Extension -eq '.H') {
        foreach ($m in [regex]::Matches($text, '\b(pecia[A-Za-z0-9_]+)\s*\(')) {
            $name = $m.Groups[1].Value
            if (-not $hooks.Contains($name)) { $hooks.Add($name) }
        }
    }
}

if ($hooks.Count -eq 0) {
    Write-Output "NO_HOOKS_IN_PATCH - fail closed (patch scan or archive broken)"
    exit 1
}

# One read of the archive, then a plain substring search per hook.
$bytes = [IO.File]::ReadAllBytes($Lib)
$blob  = [Text.Encoding]::ASCII.GetString($bytes)

$missing = @()
foreach ($h in $hooks) {
    if ($blob.IndexOf($h, [StringComparison]::Ordinal) -lt 0) { $missing += $h }
}

if ($missing.Count -gt 0) {
    foreach ($h in $missing) { Write-Output "MISSING_HOOK $h" }
    exit 1
}

Write-Output "OK $($hooks.Count) hooks: $($hooks -join ', ')"
exit 0
