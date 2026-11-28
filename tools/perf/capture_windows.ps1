param(
    [string]$DataRoot = 'C:\Games\Wonders-recomp\Datas\data 1.2.1',
    [string]$Exe = 'C:\Games\Wonders-recomp\build-repo\wonder.exe',
    [string]$OutputRoot = 'C:\Games\Wonders-recomp\perf-captures',
    [int]$TargetFps = 240,
    [double]$FromSeconds = 5,
    [string]$Baseline = ''
)

$ErrorActionPreference = 'Stop'
$Exe = (Resolve-Path -LiteralPath $Exe).Path
$DataRoot = (Resolve-Path -LiteralPath $DataRoot).Path
if (Get-Process -Name wonder,wonder-launcher -ErrorAction SilentlyContinue) {
    throw 'Close wonder before starting a capture.'
}
$capture = Join-Path $OutputRoot (Get-Date -Format 'yyyyMMdd-HHmmss-fff')
New-Item -ItemType Directory -Path $capture -Force | Out-Null
$capture = (Resolve-Path -LiteralPath $capture).Path
$trace = Join-Path $capture 'frames.csv'
$log = Join-Path $capture 'game.log'
$metadata = [ordered]@{
    executable = $Exe
    executable_sha256 = (Get-FileHash -LiteralPath $Exe -Algorithm SHA256).Hash
    data_root = $DataRoot
    target_fps_for_report = $TargetFps
    started = (Get-Date -Format o)
}
$gameDll = Join-Path $DataRoot 'game\wonder_game.dll'
if (Test-Path -LiteralPath $gameDll) {
    $metadata.game_dll_sha256 = (Get-FileHash -LiteralPath $gameDll -Algorithm SHA256).Hash
}
$metadata | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $capture 'capture.json') -Encoding UTF8
$settings = Join-Path $DataRoot 'pc-settings.ini'
if (Test-Path -LiteralPath $settings) {
    Copy-Item -LiteralPath $settings -Destination (Join-Path $capture 'pc-settings.ini')
}
$launch = New-Object System.Diagnostics.ProcessStartInfo
$launch.FileName = $Exe
$launch.Arguments = '--play'
$launch.WorkingDirectory = Split-Path -Parent $Exe
$launch.UseShellExecute = $false
$launch.EnvironmentVariables['NX_DATA_ROOT'] = $DataRoot
$launch.EnvironmentVariables['NX_FRAMETRACE'] = $trace
$launch.EnvironmentVariables['NX_REPLAY_PROFILE'] = '1'
$launch.EnvironmentVariables['NX_LOG'] = $log
Write-Host "Capture: $capture"
Write-Host 'Play the same scene for at least 60 seconds, then exit the game normally.'
Write-Host 'TargetFps labels the report; select the actual FPS cap in the game settings.'
$gameProcess = [System.Diagnostics.Process]::Start($launch)
$gameProcess.WaitForExit()
if (!(Test-Path -LiteralPath $trace)) {
    throw "No frame trace was written. Check $log"
}
$reportTool = Join-Path $PSScriptRoot 'frametrace_report.py'
$reportArgs = @($reportTool, $trace, '--log', $log, '--target-fps', $TargetFps,
    '--from-s', $FromSeconds, '--json', (Join-Path $capture 'report.json'))
if ($Baseline) { $reportArgs += @('--baseline', $Baseline) }
& python @reportArgs | Tee-Object -FilePath (Join-Path $capture 'report.txt')
Write-Host "Results: $capture"
exit $LASTEXITCODE
