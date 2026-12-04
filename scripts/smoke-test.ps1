param(
    [switch]$SkipDashboard
)

$ErrorActionPreference = "Stop"

$ApiKey = "sk_test_m01_alpha_secret_12345"
$GatewayUrl = if ($env:GATEWAY_URL) { $env:GATEWAY_URL.TrimEnd('/') } else { "http://127.0.0.1:3000" }
$CoreApiUrl = if ($env:CORE_URL) { $env:CORE_URL.TrimEnd('/') } else { "http://127.0.0.1:8080" }
$CoreWorkerUrl = if ($env:CORE_WORKER_URL) { $env:CORE_WORKER_URL.TrimEnd('/') } else { "http://127.0.0.1:8081" }
$SimUrl = if ($env:SIMULATOR_URL) { $env:SIMULATOR_URL.TrimEnd('/') } else { "http://127.0.0.1:4001" }
$DashboardUrl = if ($env:DASHBOARD_URL) { $env:DASHBOARD_URL.TrimEnd('/') } else { "http://127.0.0.1:5173" }

function Assert-True {
    param([bool]$Condition, [string]$Message)
    if (-not $Condition) {
        throw "Smoke assertion failed: $Message"
    }
}

function Assert-ServiceHealth {
    param([string]$Name, [string]$BaseUrl)
    $hz = Invoke-RestMethod -Uri "$BaseUrl/healthz" -TimeoutSec 5
    Assert-True ($hz.status -eq "ok" -or $hz.status -eq "ready") "$Name /healthz unexpected status: $($hz | ConvertTo-Json -Compress)"
    $rz = Invoke-RestMethod -Uri "$BaseUrl/readyz" -TimeoutSec 5
    Assert-True ($rz.status -eq "ok" -or $rz.status -eq "ready") "$Name /readyz unexpected status: $($rz | ConvertTo-Json -Compress)"
    Write-Host "$Name /healthz=$($hz.status), /readyz=$($rz.status)"
}

Write-Host "[1/4] Verifying health and readiness across all services..."
Assert-ServiceHealth -Name "core-api" -BaseUrl $CoreApiUrl
Assert-ServiceHealth -Name "core-worker" -BaseUrl $CoreWorkerUrl
Assert-ServiceHealth -Name "gateway" -BaseUrl $GatewayUrl
Assert-ServiceHealth -Name "simulator" -BaseUrl $SimUrl

if (-not $SkipDashboard -and $env:SKIP_DASHBOARD_CHECK -ne "true") {
    $dashResp = Invoke-WebRequest -Uri "$DashboardUrl/" -UseBasicParsing -TimeoutSec 5
    Assert-True ($dashResp.StatusCode -eq 200) "dashboard expected HTTP 200, got $($dashResp.StatusCode)"
    Write-Host "dashboard HTTP $($dashResp.StatusCode) ($DashboardUrl/)"
}

Write-Host "[2/4] Exercising end-to-end payment -> capture -> refund -> ledger flow..."
$runTag = [Guid]::NewGuid().ToString("N").Substring(0, 8)
$authHeaders = @{
    "Authorization"   = "Bearer $ApiKey"
    "Content-Type"    = "application/json"
    "Idempotency-Key" = "smoke-auth-$runTag"
}
$authBody = @{
    order_reference = "smoke_ord_$runTag"
    amount_minor    = 100000
    currency        = "INR"
    capture_method  = "MANUAL"
    payment_token   = "tok_approve"
} | ConvertTo-Json

$pay = Invoke-RestMethod -Method Post -Uri "$GatewayUrl/v1/payments" -Headers $authHeaders -Body $authBody
Assert-True ($pay.status -eq "AUTHORIZED") "Expected AUTHORIZED, got $($pay.status)"
Assert-True ($pay.amount_minor -eq 100000) "Expected amount_minor=100000, got $($pay.amount_minor)"
Write-Host "Authorized payment $($pay.id) status=$($pay.status)"

$capHeaders = @{
    "Authorization"   = "Bearer $ApiKey"
    "Content-Type"    = "application/json"
    "Idempotency-Key" = "smoke-cap-$runTag"
}
$captured = Invoke-RestMethod -Method Post -Uri "$GatewayUrl/v1/payments/$($pay.id)/capture" -Headers $capHeaders -Body "{}"
Assert-True ($captured.status -eq "CAPTURED") "Expected CAPTURED, got $($captured.status)"
Assert-True ($captured.captured_minor -eq 100000) "Expected captured_minor=100000, got $($captured.captured_minor)"
Write-Host "Captured payment $($captured.id) status=$($captured.status) captured_minor=$($captured.captured_minor)"

$refHeaders = @{
    "Authorization"   = "Bearer $ApiKey"
    "Content-Type"    = "application/json"
    "Idempotency-Key" = "smoke-ref-$runTag"
}
$refBody = @{ amount_minor = 30000; reason = "smoke_partial_refund" } | ConvertTo-Json
$refund = Invoke-RestMethod -Method Post -Uri "$GatewayUrl/v1/payments/$($pay.id)/refunds" -Headers $refHeaders -Body $refBody
Assert-True ($refund.status -eq "SUCCEEDED") "Expected refund SUCCEEDED, got $($refund.status)"
Assert-True ($refund.amount_minor -eq 30000) "Expected refund amount_minor=30000, got $($refund.amount_minor)"
Write-Host "Refunded $($refund.amount_minor) status=$($refund.status)"

$fetched = Invoke-RestMethod -Uri "$GatewayUrl/v1/payments/$($pay.id)" -Headers @{ "Authorization" = "Bearer $ApiKey" }
Assert-True ($fetched.status -eq "PARTIALLY_REFUNDED") "Expected PARTIALLY_REFUNDED after refund, got $($fetched.status)"
Assert-True ($fetched.refunded_minor -eq 30000) "Expected refunded_minor=30000, got $($fetched.refunded_minor)"

$events = @((Invoke-RestMethod -Uri "$GatewayUrl/v1/payments/$($pay.id)/events" -Headers @{ "Authorization" = "Bearer $ApiKey" }) | ForEach-Object { $_ })
Assert-True ($events.Count -ge 4) "Expected >=4 payment_events, got $($events.Count)"
Write-Host "Payment events count=$($events.Count)"

Write-Host "[3/4] Verifying double-entry ledger balance..."
$ledger = @((Invoke-RestMethod -Uri "$GatewayUrl/v1/payments/$($pay.id)/ledger" -Headers @{ "Authorization" = "Bearer $ApiKey" }) | ForEach-Object { $_ })
Assert-True ($ledger.Count -eq 2) "Expected 2 ledger txns (CAPTURE + REFUND), got $($ledger.Count)"
foreach ($txn in $ledger) {
    $debits = ($txn.entries | Where-Object { $_.direction -eq "D" } | Measure-Object -Property amount_minor -Sum).Sum
    $credits = ($txn.entries | Where-Object { $_.direction -eq "C" } | Measure-Object -Property amount_minor -Sum).Sum
    Assert-True ($debits -eq $credits) "Ledger txn $($txn.id) unbalanced: D=$debits C=$credits"
}
Write-Host "Ledger transactions count=$($ledger.Count) (all balanced)"

Write-Host "[4/4] Verifying settlement & reconciliation endpoints..."
$today = (Get-Date).ToUniversalTime().ToString("yyyy-MM-dd")
$settle = @((Invoke-RestMethod -Method Post -Uri "$GatewayUrl/v1/settlements/run" -Headers @{ "Authorization" = "Bearer $ApiKey"; "Content-Type" = "application/json" } -Body (@{ settlement_date = $today } | ConvertTo-Json)) | ForEach-Object { $_ })
Assert-True ($settle.Count -ge 1) "Expected >=1 settlement row, got $($settle.Count)"
Write-Host "Settlements generated=$($settle.Count)"

$recon = Invoke-RestMethod -Method Post -Uri "$GatewayUrl/v1/reconciliation/run" -Headers @{ "Authorization" = "Bearer $ApiKey"; "Content-Type" = "application/json" } -Body (@{ settlement_date = $today } | ConvertTo-Json)
Assert-True ($recon.status -eq "COMPLETED") "Expected recon COMPLETED, got $($recon.status)"
Write-Host "Recon run=$($recon.id) matched=$($recon.matched_count) breaks=$($recon.break_count)"

Write-Host "Smoke test finished successfully."
