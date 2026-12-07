# Build C1-AQM firmware from a plain CLI (ESP-IDF v6.1.1, Windows PowerShell 5.1).
#
# Why this script:
#   1) IDF's export.sh refuses to run under MSys/MinGW (Git Bash).
#   2) Calling python directly from PS swallows/packages its output as ErrorRecord.
#   So: export the toolchain env through idf_tools.py (captured via Start-Process
#   redirection), then run idf.py the same way.
#   NOTE: keep this file ASCII-only -- PS 5.1 reads BOM-less UTF-8 as ANSI and
#   non-ASCII text inside strings can break parsing.
#
# Usage (from any directory):
#   powershell -NoProfile -ExecutionPolicy Bypass -File D:\ESP32_Projcet\ESP32_project\tools\build.ps1
#   powershell ... -File ...\tools\build.ps1 -Port COM4 flash monitor
#   powershell ... -File ...\tools\build.ps1 "build"
#
# Full log: build\build.log  (hand this file to the assistant when a build fails)

param(
    [string]$Port = '',
    [Parameter(ValueFromRemainingArguments = $true)][string[]]$IdfArgs = @('build')
)

$ErrorActionPreference = 'Continue'
Remove-Item Env:MSYSTEM -ErrorAction SilentlyContinue
Remove-Item Env:MSYS    -ErrorAction SilentlyContinue

# idf.py itself honours ESPPORT; setting it keeps the arg list simple.
if ($Port) { $env:ESPPORT = $Port }

$env:IDF_PATH            = 'D:\ESP32_IDF\frameworks\v6.1.1\esp-idf'
$env:IDF_TOOLS_PATH      = 'D:\ESP32_IDF'
$env:IDF_PYTHON_ENV_PATH = 'D:\ESP32_IDF\python_env\idf6.1_py3.11_env'
$py = 'D:\ESP32_IDF\python_env\idf6.1_py3.11_env\Scripts\python.exe'

if (-not (Test-Path $py)) {
    Write-Host "IDF python venv not found: $py" -ForegroundColor Red
    exit 1
}

$proj   = Split-Path -Parent $PSScriptRoot
$logDir = Join-Path $proj 'build'
if (-not (Test-Path $logDir)) { New-Item -ItemType Directory -Path $logDir | Out-Null }
Set-Location $proj

# ---- 1. toolchain environment (idf_tools.py export) ----
$envTxt = Join-Path $env:TEMP 'aqm_idf_env.txt'
$envErr = Join-Path $env:TEMP 'aqm_idf_env.err'
Start-Process -FilePath $py `
    -ArgumentList @("`"$env:IDF_PATH\tools\idf_tools.py`"", 'export', '--format', 'key-value') `
    -NoNewWindow -Wait -PassThru `
    -RedirectStandardOutput $envTxt -RedirectStandardError $envErr | Out-Null

$toolLines = @(Get-Content -Path $envTxt -ErrorAction SilentlyContinue | Where-Object { $_ -match '=' })
if ($toolLines.Count -eq 0) {
    Write-Host "idf_tools.py export produced no output. stderr:" -ForegroundColor Red
    Get-Content -Path $envErr -ErrorAction SilentlyContinue | Select-Object -First 20 | Write-Host
    exit 1
}

foreach ($line in $toolLines) {
    if ($line -match '^([A-Za-z0-9_]+)=(.*)$') {
        $name  = $Matches[1]
        $value = $Matches[2].Replace('%PATH%', $env:PATH)
        Set-Item -Path "Env:$name" -Value $value
    }
}
# idf.py reads this directly; when unset, idf_component_manager raises a TypeError.
if (-not $env:ESP_IDF_VERSION) { $env:ESP_IDF_VERSION = '6.1' }

Write-Host ("== toolchain: {0} vars, ESP_IDF_VERSION={1}, PATH has xtensa={2}" -f `
    $toolLines.Count, $env:ESP_IDF_VERSION, ($env:PATH -match 'xtensa')) -ForegroundColor DarkGray

# ---- 2. build (redirect to files, then print the tail) ----
$outLog = Join-Path $logDir 'build_stdout.tmp'
$errLog = Join-Path $logDir 'build_stderr.tmp'
Write-Host ("== idf.py {0}  (cwd: {1})" -f ($IdfArgs -join ' '), $proj) -ForegroundColor Cyan

$p = Start-Process -FilePath $py `
    -ArgumentList (@("`"$env:IDF_PATH\tools\idf.py`"") + $IdfArgs) `
    -NoNewWindow -Wait -PassThru `
    -RedirectStandardOutput $outLog -RedirectStandardError $errLog

$finalLog = Join-Path $logDir 'build.log'
Get-Content -Path $outLog -ErrorAction SilentlyContinue | Set-Content -Path $finalLog -Encoding utf8
Get-Content -Path $errLog -ErrorAction SilentlyContinue | Add-Content -Path $finalLog -Encoding utf8
Remove-Item $outLog, $errLog -ErrorAction SilentlyContinue

Get-Content -Path $finalLog -Encoding utf8 | Select-Object -Last 40
Write-Host ("== exit={0}, full log: {1}" -f $p.ExitCode, $finalLog) -ForegroundColor Cyan
exit $p.ExitCode
