# check_link_duplicates.ps1 - V-51 link gate for /FORCE:MULTIPLE noise.
#
# The two Rust staticlibs (mermaid_ffi.lib / ratex_ffi.lib) each carry the
# same locked Rust std symbols, so the linker emits ~498 LNK4006 warnings.
# Those are expected; anything else (a first-party .cpp.obj or another
# third-party library participating in a duplicate symbol) is a real ODR
# problem that /FORCE:MULTIPLE would otherwise hide in the noise.
#
# Usage: check_link_duplicates.ps1 -Log <build log file>
# Exit 0 when every LNK4006 involves only the two Rust staticlibs; exit 1 on
# any unparsable/new duplicate or a missing log (fail closed).

param(
    [Parameter(Mandatory = $true)][string]$Log
)

$ErrorActionPreference = 'Stop'

if (-not (Test-Path -LiteralPath $Log)) {
    Write-Output "MISSING_BUILD_LOG $Log"
    exit 1
}

function Get-RustModuleKind([string]$text) {
    if ($text -match '(?i)(?:^|[\\/])mermaid_ffi\.lib\(') { return 'mermaid' }
    if ($text -match '(?i)(?:^|[\\/])ratex_ffi\.lib\(')   { return 'ratex' }
    return ''
}

# Chinese LNK4006 wording is written with \uXXXX escapes so this script stays
# pure ASCII and works under Windows PowerShell 5.1 without a UTF-8 BOM.
$lnk4006 = '^(?<first>\S+\.(?:lib\([^)]*\)|obj))\s*:\s*warning\s+LNK4006:\s*(?<sym>\S+)\s+' +
           '(?:already defined in\s+(?<secondEn>[^\s;\uff1b]+\.(?:lib\([^)]*\)|obj))\s*;\s*second definition ignored' +
           '|\u5df2\u5728\s+(?<secondCn>[^\s;\uff1b]+\.(?:lib\([^)]*\)|obj))\s*\u4e2d\u5b9a\u4e49\s*[\uff1b;]\s*\u5df2\u5ffd\u7565\u7b2c\u4e8c\u4e2a\u5b9a\u4e49)\s*$'

$total = 0
$bad = New-Object System.Collections.Generic.List[string]
foreach ($line in (Get-Content -LiteralPath $Log)) {
    if ($line -notmatch 'LNK4006') { continue }
    $total++
    $m = [regex]::Match($line, $lnk4006, [System.Text.RegularExpressions.RegexOptions]::IgnoreCase)
    if (-not $m.Success) {
        $bad.Add("UNPARSED LNK4006: $line")
        continue
    }
    $second = if ($m.Groups['secondEn'].Success) {
        $m.Groups['secondEn'].Value
    } else {
        $m.Groups['secondCn'].Value
    }
    $a = Get-RustModuleKind $m.Groups['first'].Value
    $b = Get-RustModuleKind $second
    $whitelisted = (($a -eq 'mermaid' -and $b -eq 'ratex') -or
                    ($a -eq 'ratex'   -and $b -eq 'mermaid'))
    if (-not $whitelisted) {
        $bad.Add("UNEXPECTED LNK4006: $line")
    }
}

if ($bad.Count -gt 0) {
    foreach ($entry in $bad) { Write-Output $entry }
    Write-Output "LNK4006 gate FAILED: $($bad.Count) unexpected duplicate(s) out of $total"
    exit 1
}

Write-Output "LNK4006 gate OK: $total duplicate symbol warnings, all between mermaid_ffi.lib and ratex_ffi.lib"
exit 0
