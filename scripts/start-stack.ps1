param(
    [switch]$IncludeDashboard,
    [switch]$SkipDashboard
)

$ErrorActionPreference = "Stop"

$RootDir = Split-Path -Parent $PSScriptRoot
$PgBin = "C:\Program Files\PostgreSQL\17\bin"
$MingwBin = "C:\msys64\mingw64\bin"
foreach ($dir in @($PgBin, $MingwBin)) {
    if ((Test-Path $dir) -and ($env:PATH -notlike "*$dir*")) {
        $env:PATH = "$dir;$env:PATH"
    }
}

$LogDir = Join-Path $RootDir ".local-logs"
$PidDir = Join-Path $RootDir ".pids"
New-Item -ItemType Directory -Force -Path $LogDir, $PidDir | Out-Null

Write-Host "[1/6] Ensuring local PostgreSQL 17 is running..."
& (Join-Path $PSScriptRoot "pg-local.ps1") -Action start

function Start-ManagedProcess {
    param(
        [string]$Name,
        [string]$FilePath,
        [string[]]$ArgumentList,
        [string]$WorkingDirectory,
        [hashtable]$EnvVars = @{}
    )
    $pidFile = Join-Path $PidDir "$Name.pid"
    if (Test-Path $pidFile) {
        $existingPid = (Get-Content $pidFile -ErrorAction SilentlyContinue | Select-Object -First 1)
        if ($existingPid -and ($existingPid -as [int]) -and (Get-Process -Id ([int]$existingPid) -ErrorAction SilentlyContinue)) {
            Write-Host "$Name already running (PID $existingPid)."
            return
        }
        Remove-Item -Force -ErrorAction SilentlyContinue $pidFile
    }

    $outLog = Join-Path $LogDir "$Name.out.log"
    $errLog = Join-Path $LogDir "$Name.err.log"

    $savedEnv = @{}
    foreach ($k in $EnvVars.Keys) {
        $savedEnv[$k] = [Environment]::GetEnvironmentVariable($k, "Process")
        [Environment]::SetEnvironmentVariable($k, [string]$EnvVars[$k], "Process")
    }
    try {
        $proc = Start-Process -FilePath $FilePath -ArgumentList $ArgumentList -WorkingDirectory $WorkingDirectory `
            -RedirectStandardOutput $outLog -RedirectStandardError $errLog -PassThru -WindowStyle Hidden
    } finally {
        foreach ($k in $savedEnv.Keys) {
            [Environment]::SetEnvironmentVariable($k, $savedEnv[$k], "Process")
        }
    }

    Start-Sleep -Milliseconds 250
    if ($proc.HasExited) {
        $errTail = if (Test-Path $errLog) { (Get-Content $errLog -Tail 20 -ErrorAction SilentlyContinue) -join "`n" } else { "" }
        throw "$Name exited immediately with code $($proc.ExitCode). Stderr:`n$errTail"
    }

    Set-Content -Path $pidFile -Value $proc.Id -Encoding ASCII
    Write-Host "Started $Name (PID $($proc.Id)) -> $outLog"
}

function Wait-ForHttp {
    param([string]$Name, [string]$Url, [int]$TimeoutSeconds = 45)
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        try {
            $resp = Invoke-WebRequest -Uri $Url -UseBasicParsing -TimeoutSec 2
            if ($resp.StatusCode -eq 200) {
                Write-Host "$Name ready ($Url -> 200)"
                return
            }
        } catch {
            Start-Sleep -Milliseconds 500
        }
    }
    $errLog = Join-Path $LogDir "$Name.err.log"
    $errTail = if (Test-Path $errLog) { (Get-Content $errLog -Tail 20 -ErrorAction SilentlyContinue) -join "`n" } else { "" }
    throw "Timed out waiting for $Name at $Url`n$errTail"
}

# Start Simulator if entrypoint exists
$SimEntry = Join-Path $RootDir "simulator\src\index.ts"
if (Test-Path $SimEntry) {
    Write-Host "[2/6] Starting simulator on :4001..."
    Start-ManagedProcess -Name "simulator" -FilePath "cmd.exe" -ArgumentList @("/c", "npx tsx src/index.ts") -WorkingDirectory (Join-Path $RootDir "simulator")
    Wait-ForHttp -Name "simulator" -Url "http://127.0.0.1:4001/readyz"
} else {
    throw "simulator/src/index.ts not found."
}

# Build and start C++ Core API & Worker
$CoreDir = Join-Path $RootDir "core"
$CoreBuildDir = Join-Path $CoreDir "build"
$CoreExe = Join-Path $CoreBuildDir "paystream_core.exe"
$CoreCMake = Join-Path $CoreDir "CMakeLists.txt"

if (-not (Test-Path $CoreExe) -and (Test-Path $CoreCMake)) {
    Write-Host "[3/6] Configuring and building C++ core (paystream_core.exe)..."
    & cmake -S $CoreDir -B $CoreBuildDir -G "MSYS Makefiles" `
        -DCMAKE_MAKE_PROGRAM="C:/msys64/usr/bin/make.exe" `
        -DCMAKE_CXX_COMPILER="C:/msys64/mingw64/bin/g++.exe" `
        -DCMAKE_BUILD_TYPE=Release
    if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }
    & cmake --build $CoreBuildDir -j
    if ($LASTEXITCODE -ne 0) { throw "cmake build failed" }
}

if (Test-Path $CoreExe) {
    Write-Host "[3/6] Starting core-api on :8080..."
    Start-ManagedProcess -Name "core-api" -FilePath $CoreExe -ArgumentList @("--mode", "api", "--port", "8080") -WorkingDirectory $RootDir
    Wait-ForHttp -Name "core-api" -Url "http://127.0.0.1:8080/readyz" -TimeoutSeconds 60

    $allowHosts = if ($env:WEBHOOK_ALLOW_HOSTS) { $env:WEBHOOK_ALLOW_HOSTS } else { "localhost" }
    Write-Host "[4/6] Starting core-worker on :8081..."
    Start-ManagedProcess -Name "core-worker" -FilePath $CoreExe -ArgumentList @("--mode", "worker", "--port", "8081") -WorkingDirectory $RootDir -EnvVars @{ WEBHOOK_ALLOW_HOSTS = $allowHosts }
    Wait-ForHttp -Name "core-worker" -Url "http://127.0.0.1:8081/readyz" -TimeoutSeconds 60
} else {
    throw "core/build/paystream_core.exe not found."
}

# Start Gateway
$GwEntry = Join-Path $RootDir "gateway\src\index.ts"
if (Test-Path $GwEntry) {
    Write-Host "[5/6] Starting gateway on :3000..."
    Start-ManagedProcess -Name "gateway" -FilePath "cmd.exe" -ArgumentList @("/c", "npx tsx src/index.ts") -WorkingDirectory (Join-Path $RootDir "gateway")
    Wait-ForHttp -Name "gateway" -Url "http://127.0.0.1:3000/readyz"
} else {
    throw "gateway/src/index.ts not found."
}

# Start Dashboard unless -SkipDashboard is set
$StartDashboard = (-not $SkipDashboard) -or $IncludeDashboard
if ($StartDashboard -and (Test-Path (Join-Path $RootDir "dashboard\src\main.tsx"))) {
    Write-Host "[6/6] Starting dashboard on :5173..."
    Start-ManagedProcess -Name "dashboard" -FilePath "cmd.exe" -ArgumentList @("/c", "npm run dev -- --port 5173 --host 127.0.0.1") -WorkingDirectory (Join-Path $RootDir "dashboard")
    Wait-ForHttp -Name "dashboard" -Url "http://127.0.0.1:5173/" -TimeoutSeconds 45
} else {
    Write-Host "[6/6] Skipping dashboard startup."
}

Write-Host "PayStream stack startup complete."
