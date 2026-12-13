# Measures how a drive, such as a USB stick, replaces files (docs/native-format.md, "Drives without these calls").
#   .\tools\drive-test.ps1 E:
# It writes only into a new folder on that drive. The report appears line by line, and is also in
# build\drive-report-E.txt. This script deletes nothing: if the folder is left, it names it at the end.
param(
    [Parameter(Mandatory)][ValidatePattern('^[A-Za-z]:\\?$')][string]$Drive,
    [switch]$InChild
)

$ErrorActionPreference = 'Stop'
if (-not $InChild) {
    # dev-env.ps1 changes PATH and other variables. In a process of its own, they do not stay in the user's session.
    $shell = (Get-Process -Id $PID).Path
    & $shell -NoProfile -File $PSCommandPath -Drive $Drive -InChild
    exit $LASTEXITCODE
}

$repo = Split-Path -Parent $PSScriptRoot
$letter = $Drive.Substring(0, 1).ToUpperInvariant()
$file = Join-Path $repo "build\drive-report-$letter.txt"
$state = @{ Folder = $null; Writer = $null }
$code = 1
Set-Location -LiteralPath $repo
try {
    . (Join-Path $PSScriptRoot 'dev-env.ps1')
    cmake --preset dev | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'CMake could not configure the build. The drive was not tested.' }
    cmake --build --preset dev --target motrack_corpus_probe --parallel 3 | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'The test program could not be built. The drive was not tested.' }
    $probe = Join-Path $repo 'build\dev\motrack_corpus_probe.exe'
    $state.Writer = [System.IO.StreamWriter]::new($file, $false, [System.Text.UTF8Encoding]::new($false))
    $state.Writer.AutoFlush = $true
    Invoke-MoTrackUtf8 { & $probe --drive-report "${letter}:\" } | ForEach-Object {
        if ($_ -match '^Test folder: (motrack-drive-test-[0-9a-f]+)$') { $state.Folder = $Matches[1] }
        Write-Host $_
        $state.Writer.WriteLine($_)
    }
    $code = $LASTEXITCODE
    if ($code -ne 0) { $state.Writer.WriteLine("The test program ended with code $code.") }
} catch {
    Write-Host "STOPPED: $_"
} finally {
    if ($state.Writer) {
        $state.Writer.Dispose()
        Write-Host "Send back only this file: $file"
    }
    if ($state.Folder -and (Test-Path -LiteralPath "${letter}:\$($state.Folder)")) {
        Write-Host "The test folder is still there. Please delete it yourself: ${letter}:\$($state.Folder)"
    }
}
exit $code
