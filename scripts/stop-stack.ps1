param(
    [switch]$StopPostgres
)

$ErrorActionPreference = "Continue"

$RootDir = Split-Path -Parent $PSScriptRoot
$PidDir = Join-Path $RootDir ".pids"

if (Test-Path $PidDir) {
    Get-ChildItem -Path $PidDir -Filter "*.pid" | ForEach-Object {
        $name = $_.BaseName
        $pidVal = (Get-Content $_.FullName -ErrorAction SilentlyContinue | Select-Object -First 1)
        if ($pidVal -and ($pidVal -as [int])) {
            $proc = Get-Process -Id ([int]$pidVal) -ErrorAction SilentlyContinue
            if ($proc) {
                Write-Host "Stopping $name (PID $pidVal)..."
                & taskkill.exe /PID $pidVal /T /F 2>$null | Out-Null
            }
        }
        Remove-Item -Force -ErrorAction SilentlyContinue $_.FullName
    }
}

if ($StopPostgres) {
    & (Join-Path $PSScriptRoot "pg-local.ps1") -Action stop
}

Write-Host "PayStream stack stopped."
