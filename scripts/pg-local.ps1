param(
    [ValidateSet("start", "stop", "status", "reset")]
    [string]$Action = "start"
)

$ErrorActionPreference = "Stop"

$PgBin = "C:\Program Files\PostgreSQL\17\bin"
$InitDb = Join-Path $PgBin "initdb.exe"
$PgCtl = Join-Path $PgBin "pg_ctl.exe"
$Psql = Join-Path $PgBin "psql.exe"
$PgIsReady = Join-Path $PgBin "pg_isready.exe"

if (-not (Test-Path $PgCtl)) {
    throw "PostgreSQL 17 binaries not found at $PgBin"
}

$BaseDir = Join-Path $env:LOCALAPPDATA "paystream"
$PgData = Join-Path $BaseDir "pgdata"
$PgLog = Join-Path $BaseDir "pg.log"
$Port = 5432
$DbUser = "paystream"
$DbPass = "paystream"

$env:PGPASSWORD = $DbPass

function Test-PortReady {
    & $PgIsReady -h 127.0.0.1 -p $Port -q 2>$null
    $ok = ($LASTEXITCODE -eq 0)
    $global:LASTEXITCODE = 0
    return $ok
}

function Test-PayStreamCluster {
    try {
        $out = & $Psql -h 127.0.0.1 -p $Port -U $DbUser -d paystream -tAc "SELECT 1;" 2>$null
        if ($LASTEXITCODE -eq 0 -and ($out -join "").Trim() -eq "1") {
            return $true
        }
    } catch {
        return $false
    }
    return $false
}

function Ensure-PayStreamDatabasesAndExtensions {
    $dbExists = (& $Psql -h 127.0.0.1 -p $Port -U $DbUser -d postgres -tAc "SELECT 1 FROM pg_database WHERE datname='paystream';" 2>$null) -join ""
    if ($dbExists.Trim() -ne "1") {
        & $Psql -h 127.0.0.1 -p $Port -U $DbUser -d postgres -c "CREATE DATABASE paystream OWNER $DbUser;" | Out-Null
    }

    $testDbExists = (& $Psql -h 127.0.0.1 -p $Port -U $DbUser -d postgres -tAc "SELECT 1 FROM pg_database WHERE datname='paystream_test';" 2>$null) -join ""
    if ($testDbExists.Trim() -ne "1") {
        & $Psql -h 127.0.0.1 -p $Port -U $DbUser -d postgres -c "CREATE DATABASE paystream_test OWNER $DbUser;" | Out-Null
    }

    foreach ($db in @("paystream", "paystream_test")) {
        & $Psql -h 127.0.0.1 -p $Port -U $DbUser -d $db -c "CREATE EXTENSION IF NOT EXISTS pg_stat_statements;" | Out-Null
    }
}

function Initialize-LocalCluster {
    New-Item -ItemType Directory -Force -Path $BaseDir | Out-Null
    if (Test-Path (Join-Path $PgData "PG_VERSION")) {
        return
    }

    $pwFile = Join-Path $BaseDir "pgpass.tmp"
    [System.IO.File]::WriteAllText($pwFile, "$DbPass`n", [System.Text.UTF8Encoding]::new($false))
    try {
        & $InitDb -D $PgData -U $DbUser --auth=scram-sha-256 --pwfile=$pwFile --encoding=UTF8 --locale=C
        if ($LASTEXITCODE -ne 0) {
            throw "initdb failed with exit code $LASTEXITCODE"
        }
    } finally {
        Remove-Item -Force -ErrorAction SilentlyContinue $pwFile
    }

    $confPath = Join-Path $PgData "postgresql.conf"
    $extraConf = @"

# PayStream local Windows settings
port = $Port
listen_addresses = '127.0.0.1'
max_connections = 200
shared_preload_libraries = 'pg_stat_statements'
pg_stat_statements.track = all
log_line_prefix = '%m [%p] '
"@
    Add-Content -Path $confPath -Value $extraConf -Encoding UTF8
}

function Start-LocalCluster {
    if (Test-PortReady) {
        if (Test-PayStreamCluster) {
            Ensure-PayStreamDatabasesAndExtensions
            Write-Host "PostgreSQL 17 is already running on port $Port and serving PayStream."
            return
        } else {
            throw "Port $Port is already occupied by another PostgreSQL instance that does not accept user '$DbUser'."
        }
    }

    Initialize-LocalCluster

    & $PgCtl -D $PgData -l $PgLog -w -t 30 start
    if ($LASTEXITCODE -ne 0) {
        throw "pg_ctl start failed with exit code $LASTEXITCODE. Check $PgLog"
    }

    Ensure-PayStreamDatabasesAndExtensions
    Write-Host "Started local PostgreSQL 17 cluster at $PgData on port $Port (databases: paystream, paystream_test; extension: pg_stat_statements)."
}

function Stop-LocalCluster {
    $pidFile = Join-Path $PgData "postmaster.pid"
    if (-not (Test-Path $pidFile)) {
        Write-Host "Local PostgreSQL cluster at $PgData is not running."
        return
    }
    $pgPid = (Get-Content $pidFile -ErrorAction SilentlyContinue | Select-Object -First 1)
    if ($pgPid -and ($pgPid -as [int]) -and -not (Get-Process -Id ([int]$pgPid) -ErrorAction SilentlyContinue)) {
        Write-Host "Removing stale postmaster.pid (PID $pgPid not running)."
        Remove-Item -Force -ErrorAction SilentlyContinue $pidFile
        return
    }
    & $PgCtl -D $PgData -m fast -w -t 30 stop
    if ($LASTEXITCODE -ne 0) {
        throw "pg_ctl stop failed with exit code $LASTEXITCODE"
    }
    Write-Host "Stopped local PostgreSQL 17 cluster."
}

switch ($Action) {
    "start" {
        Start-LocalCluster
    }
    "stop" {
        Stop-LocalCluster
    }
    "status" {
        if (Test-PortReady) {
            $ready = Test-PayStreamCluster
            Write-Host "PostgreSQL port $Port ready=true, paystream_accessible=$ready"
        } else {
            Write-Host "PostgreSQL port $Port ready=false"
        }
    }
    "reset" {
        Stop-LocalCluster
        if (Test-Path $PgData) {
            Remove-Item -Recurse -Force $PgData
        }
        Start-LocalCluster
    }
}
