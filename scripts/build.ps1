param(
  [string]$ZigPath = 'zig'
)

$ErrorActionPreference = 'Stop'

$root    = Split-Path -Parent $PSScriptRoot
$srcDir  = Join-Path $root 'src'
$distDir = Join-Path $root 'dist'
$astDir  = Join-Path $root 'assets'

New-Item -ItemType Directory -Force -Path $distDir | Out-Null

$exeSrcs = @(
  (Join-Path $srcDir 'standalone_main.c'),
  (Join-Path $srcDir 'mic_capture.c'),
  (Join-Path $srcDir 'settings_http.c'),
  (Join-Path $srcDir 'llm_polish.c'),
  (Join-Path $srcDir 'secure_store.c'),
  (Join-Path $srcDir 'asr_engine.c'),
  (Join-Path $srcDir 'float_ui.c'),
  (Join-Path $srcDir 'hotkey.c'),
  (Join-Path $srcDir 'inject.c')
)
$exeOut = Join-Path $distDir 'AuraMic.exe'

Write-Output '=== Building standalone AuraMic.exe ==='
& $ZigPath cc -target x86_64-windows-gnu -municode -mwindows -O2 -Wall -Wextra -Wno-unused-parameter -std=c11 `
  -DVF_STANDALONE -I $srcDir -o $exeOut $exeSrcs `
  -luser32 -lgdi32 -ldwmapi -ladvapi32 -lwinmm -lshell32 -lole32 -lws2_32 -lcomctl32 -lwinhttp -lcrypt32
if ($LASTEXITCODE -ne 0) { throw "Failed to compile AuraMic.exe (exit $LASTEXITCODE)" }
Write-Output "[OK] Built $exeOut ($([math]::Round((Get-Item $exeOut).Length/1KB,1)) KB)"

Copy-Item -LiteralPath (Join-Path $root 'panel.html') -Destination (Join-Path $distDir 'panel.html') -Force
$icoSrc = Join-Path $astDir 'auramic.ico'
if (Test-Path -LiteralPath $icoSrc) {
  Copy-Item -LiteralPath $icoSrc -Destination (Join-Path $distDir 'auramic.ico') -Force
  Copy-Item -LiteralPath $icoSrc -Destination (Join-Path $distDir 'auramic-aemeath.ico') -Force
}
$pngSrc = Join-Path $astDir 'auramic-icon-256.png'
if (Test-Path -LiteralPath $pngSrc) {
  Copy-Item -LiteralPath $pngSrc -Destination (Join-Path $distDir 'auramic-icon-256.png') -Force
}
Write-Output "[OK] Deployed panel.html and icons to $distDir"
Write-Output '=== BUILD COMPLETE ==='
