# Measures how a drive, such as a USB stick, replaces files (docs/native-format.md, "Drives without these calls").
#   .\tools\drive-test.ps1 E:
# It writes only into a new folder on that drive and removes it. The report is also in build\drive-report-E.txt.
param([Parameter(Mandatory)][ValidatePattern('^[A-Za-z]:\\?$')][string]$Drive)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$letter = $Drive.Substring(0, 1).ToUpperInvariant()
Push-Location $repo
try {
    . (Join-Path $PSScriptRoot 'dev-env.ps1')
    cmake --preset dev | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'CMake could not configure the build.' }
    cmake --build --preset dev --target motrack_corpus_probe --parallel 3 | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'The test program could not be built.' }
    $probe = Join-Path $repo 'build\dev\motrack_corpus_probe.exe'
    $report = Invoke-MoTrackUtf8 { & $probe --drive-report "${letter}:\" }
    $code = $LASTEXITCODE
    $file = Join-Path $repo "build\drive-report-$letter.txt"
    $report | Set-Content -LiteralPath $file -Encoding utf8
    $report | Out-Host
    if ($code -ne 0) { throw "The test stopped with exit code $code. Send back what is above." }
    Write-Host "Send back this file: $file"
} finally {
    Pop-Location
}
