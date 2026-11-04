# Cross-language FFI matrix runner for Windows CI and local PowerShell use.
#
#   scripts/ffi_all.ps1 [-Kirn build\Debug\kirn.exe]
param(
    [string]$Kirn = ""
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if (-not $Kirn) {
    $candidates = @(
        (Join-Path $root "build\kirn.exe"),
        (Join-Path $root "build\Debug\kirn.exe")
    )
    $Kirn = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
}
if (-not $Kirn -or -not (Test-Path $Kirn)) {
    throw "kirn.exe not found; pass -Kirn <path>"
}

Write-Host "=== cross-language FFI matrix ==="
& $Kirn ffi --doctor
if ($LASTEXITCODE -ne 0) { throw "kirn ffi --doctor failed ($LASTEXITCODE)" }

$bindgen = (& $Kirn bindgen (Join-Path $root "examples\x-ffi\bindgen.h") 2>&1 | Out-String)
foreach ($expected in @(
    "use import c:bindgen;",
    "extern fn kirn_bindgen_add(a: i64, b: i64) -> i64;",
    "extern fn kirn_bindgen_greet(who: *Char) -> *Char;",
    "extern fn kirn_bindgen_ping() -> none;"
)) {
    if ($bindgen -notmatch [regex]::Escape($expected)) {
        throw "bindgen output is missing '$expected'`n$bindgen"
    }
}
Write-Host ("PASS  {0,-20} {1}" -f "bindgen", "scalar/pointer declarations")

$fixtures = @(
    @{ file = "c_basic.kn"; expected = "42" },
    @{ file = "c_array.kn"; expected = "[2, 3, 4]" },
    @{ file = "cpp_basic.kn"; expected = "42" },
    @{ file = "rust_basic.kn"; expected = "42" },
    @{ file = "go_basic.kn"; expected = "42" },
    @{ file = "python_basic.kn"; expected = "42" },
    @{ file = "ruby_basic.kn"; expected = "42" },
    @{ file = "callback.kn"; expected = "22" },
    @{ file = "packed.kn"; expected = "42" },
    @{ file = "go_embed.kn"; expected = "42" }
)

foreach ($fixture in $fixtures) {
    $path = Join-Path $root ("examples\x-ffi\" + $fixture.file)
    $output = (& $Kirn run $path 2>&1 | Out-String).Trim()
    if ($LASTEXITCODE -ne 0 -or $output -notmatch [regex]::Escape($fixture.expected)) {
        throw "FFI fixture failed: $($fixture.file)`n$output"
    }
    Write-Host ("PASS  {0,-20} {1}" -f $fixture.file, ($output -split "`r?`n")[-1])
}

$collision = (& $Kirn run (Join-Path $root "examples\x-ffi\go_embed_collision.kn") 2>&1 | Out-String)
if ($collision -notmatch "KIRN-FFI-E0410") {
    throw "Go embed collision did not report KIRN-FFI-E0410`n$collision"
}
Write-Host ("PASS  {0,-20} {1}" -f "go embed collision", "KIRN-FFI-E0410")

$callbackMissing = (& $Kirn run (Join-Path $root "examples\x-ffi\callback_missing_attr.kn") 2>&1 | Out-String)
if ($callbackMissing -notmatch "KIRN-FFI-E0411") {
    throw "Callback without @[cb] did not report KIRN-FFI-E0411`n$callbackMissing"
}
Write-Host ("PASS  {0,-20} {1}" -f "callback attribute", "KIRN-FFI-E0411")

$bench = (& $Kirn bench (Join-Path $root "examples\x-ffi\bench_matrix.kn") 1 2>&1 | Out-String).Trim()
if ($LASTEXITCODE -ne 0) { throw "FFI benchmark failed`n$bench" }
Write-Host ("PASS  {0,-20} {1}" -f "bench_matrix.kn", ($bench -split "`r?`n")[-1])
Write-Host ("GATE RESULT: {0} FFI fixtures plus benchmark passed" -f $fixtures.Count)
