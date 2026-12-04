$ErrorActionPreference = "Stop"

$ApiKey = "sk_test_m01_alpha_secret_12345"
$GatewayUrl = if ($env:GATEWAY_URL) { $env:GATEWAY_URL } else { "http://127.0.0.1:3000" }
$CoreUrl = if ($env:CORE_URL) { $env:CORE_URL } else { "http://127.0.0.1:8080" }
$SimUrl = if ($env:SIMULATOR_URL) { $env:SIMULATOR_URL } else { "http://127.0.0.1:4001" }

Write-Host "Checking core health..."
$coreHealth = Invoke-RestMethod -Uri "$CoreUrl/healthz"
$coreReady = Invoke-RestMethod -Uri "$CoreUrl/readyz"
Write-Host "core /healthz=$($coreHealth.status), /readyz=$($coreReady.status)"

$simPresent = $false
try {
    $simReady = Invoke-RestMethod -Uri "$SimUrl/readyz" -TimeoutSec 2
    Write-Host "simulator /readyz=$($simReady.status)"
    $simPresent = $true
} catch {
    Write-Host "simulator not running (skipping full E2E payment flow until M1A/M3)."
}

$gwPresent = $false
try {
    $gwReady = Invoke-RestMethod -Uri "$GatewayUrl/readyz" -TimeoutSec 2
    Write-Host "gateway /readyz=$($gwReady.status)"
    $gwPresent = $true
} catch {
    Write-Host "gateway not running (skipping full E2E payment flow until M3)."
}

if ($simPresent -and $gwPresent) {
    $headers = @{
        "Authorization"   = "Bearer $ApiKey"
        "Content-Type"    = "application/json"
        "Idempotency-Key" = "smoke-auth-" + [Guid]::NewGuid().ToString("N")
    }
    $authBody = @{
        order_reference = "smoke_ord_001"
        amount_minor    = 100000
        currency        = "INR"
        capture_method  = "MANUAL"
        payment_token   = "tok_approve"
    } | ConvertTo-Json

    $pay = Invoke-RestMethod -Method Post -Uri "$GatewayUrl/v1/payments" -Headers $headers -Body $authBody
    Write-Host "Authorized payment $($pay.id) status=$($pay.status)"

    $capHeaders = @{
        "Authorization"   = "Bearer $ApiKey"
        "Content-Type"    = "application/json"
        "Idempotency-Key" = "smoke-cap-" + [Guid]::NewGuid().ToString("N")
    }
    $captured = Invoke-RestMethod -Method Post -Uri "$GatewayUrl/v1/payments/$($pay.id)/capture" -Headers $capHeaders -Body "{}"
    Write-Host "Captured payment $($captured.id) status=$($captured.status) captured_minor=$($captured.captured_minor)"

    $refHeaders = @{
        "Authorization"   = "Bearer $ApiKey"
        "Content-Type"    = "application/json"
        "Idempotency-Key" = "smoke-ref-" + [Guid]::NewGuid().ToString("N")
    }
    $refBody = @{ amount_minor = 30000; reason = "smoke_partial_refund" } | ConvertTo-Json
    $refund = Invoke-RestMethod -Method Post -Uri "$GatewayUrl/v1/payments/$($pay.id)/refunds" -Headers $refHeaders -Body $refBody
    Write-Host "Refunded $($refund.amount_minor) status=$($refund.status)"

    $ledger = Invoke-RestMethod -Uri "$GatewayUrl/v1/payments/$($pay.id)/ledger" -Headers @{ "Authorization" = "Bearer $ApiKey" }
    Write-Host "Ledger transactions count=$($ledger.Count)"

    $today = (Get-Date).ToString("yyyy-MM-dd")
    $settle = Invoke-RestMethod -Method Post -Uri "$GatewayUrl/v1/settlements/run" -Headers @{ "Authorization" = "Bearer $ApiKey"; "Content-Type" = "application/json" } -Body (@{ settlement_date = $today } | ConvertTo-Json)
    Write-Host "Settlements generated=$($settle.Count)"

    $recon = Invoke-RestMethod -Method Post -Uri "$GatewayUrl/v1/reconciliation/run" -Headers @{ "Authorization" = "Bearer $ApiKey"; "Content-Type" = "application/json" } -Body (@{ settlement_date = $today } | ConvertTo-Json)
    Write-Host "Recon run=$($recon.id) matched=$($recon.matched_count) breaks=$($recon.break_count)"
}

Write-Host "Smoke test finished successfully."
