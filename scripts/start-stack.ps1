param(
    [switch]$IncludeDashboard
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

Write-Host "[1/5] Ensuring local PostgreSQL 17 is running..."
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
        $existingPid = Get-Content $pidFile -ErrorAction SilentlyContinue
        if ($existingPid -and (Get-Process -Id $existingPid -ErrorAction SilentlyContinue)) {
            Write-Host "$Name already running (PID $existingPid)."
            return
        }
    }

    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $FilePath
    $psi.Arguments = ($ArgumentList -join " ")
    $psi.WorkingDirectory = $WorkingDirectory
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.CreateNoWindow = $true
    foreach ($k in $EnvVars.Keys) {
        $psi.EnvironmentVariables[$k] = $EnvVars[$k]
    }

    $outLog = Join-Path $LogDir "$Name.out.log"
    $errLog = Join-Path $LogDir "$Name.err.log"

    $proc = Start-Process -FilePath $FilePath -ArgumentList $ArgumentList -WorkingDirectory $WorkingDirectory `
        -RedirectStandardOutput $outLog -RedirectStandardError $errLog -PassThru -WindowStyle Hidden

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
                return $true
            }
        } catch {
            Start-Sleep -Milliseconds 500
        }
    }
    throw "Timed out waiting for $Name at $Url"
}

# Start Simulator if entrypoint exists
$SimEntry = Join-Path $RootDir "simulator\src\index.ts"
if (Test-Path $SimEntry) {
    Write-Host "[2/5] Starting simulator on :4001..."
    Start-ManagedProcess -Name "simulator" -FilePath "cmd.exe" -ArgumentList @("/c", "npx tsx src/index.ts") -WorkingDirectory (Join-Path $RootDir "simulator")
    Wait-ForHttp -Name "simulator" -Url "http://127.0.0.1:4001/readyz"
} else {
    Write-Host "[2/5] simulator/src/index.ts not yet implemented; skipping."
}

# Build and start C++ Core API & Worker if core/CMakeLists.txt exists
$CoreDir = Join-Path $RootDir "core"
$CoreBuildDir = Join-Path $CoreDir "build"
$CoreExe = Join-Path $CoreBuildDir "paystream_core.exe"
$CoreCMake = Join-Path $CoreDir "CMakeLists.txt"

if (-not (Test-Path $CoreExe) -and (Test-Path $CoreCMake)) {
    Write-Host "[3/5] Configuring and building C++ core (paystream_core.exe)..."
    & cmake -S $CoreDir -B $CoreBuildDir -G "MSYS Makefiles" `
        -DCMAKE_MAKE_PROGRAM="C:/msys64/usr/bin/make.exe" `
        -DCMAKE_CXX_COMPILER="C:/msys64/mingw64/bin/g++.exe" `
        -DCMAKE_BUILD_TYPE=Release
    if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }
    & cmake --build $CoreBuildDir -j
    if ($LASTEXITCODE -ne 0) { throw "cmake build failed" }
}

if (Test-Path $CoreExe) {
    Write-Host "[3/5] Starting core-api on :8080..."
    Start-ManagedProcess -Name "core-api" -FilePath $CoreExe -ArgumentList @("--mode", "api", "--port", "8080") -WorkingDirectory $RootDir
    Wait-ForHttp -Name "core-api" -Url "http://127.0.0.1:8080/readyz" -TimeoutSeconds 60

    Write-Host "[4/5] Starting core-worker on :8081..."
    Start-ManagedProcess -Name "core-worker" -FilePath $CoreExe -ArgumentList @("--mode", "worker", "--port", "8081") -WorkingDirectory $RootDir
    Wait-ForHttp -Name "core-worker" -Url "http://127.0.0.1:8081/readyz" -TimeoutSeconds 60
} else {
    Write-Host "[3/5] core/build/paystream_core.exe not yet built; skipping."
}

# Start Gateway if entrypoint exists
$GwEntry = Join-Path $RootDir "gateway\src\index.ts"
if (Test-Path $GwEntry) {
    Write-Host "[5/5] Starting gateway on :3000..."
    Start-ManagedProcess -Name "gateway" -FilePath "cmd.exe" -ArgumentList @("/c", "npx tsx src/index.ts") -WorkingDirectory (Join-Path $RootDir "gateway")
    Wait-ForHttp -Name "gateway" -Url "http://127.0.0.1:3000/readyz"
} else {
    Write-Host "[5/5] gateway/src/index.ts not yet implemented; skipping."
}

if ($IncludeDashboard -and (Test-Path (Join-Path $RootDir "dashboard\src\main.tsx"))) {
    Write-Host "Starting dashboard on :5173..."
    Start-ManagedProcess -Name "dashboard" -FilePath "cmd.exe" -ArgumentList @("/c", "npm run dev -- --port 5173") -WorkingDirectory (Join-Path $RootDir "dashboard")
}

Write-Host "PayStream stack startup complete."
