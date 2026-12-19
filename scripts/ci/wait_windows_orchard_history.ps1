# The history download and the wallet's subsequent replay are independent.
# A moving network target is not evidence of local verification progress.
function Wait-InstalledOrchardHistory {
    param(
        [Parameter(Mandatory = $true)] [scriptblock]$ReadHistory,
        [scriptblock]$PollDelay = { Start-Sleep -Seconds 15 },
        [scriptblock]$GetElapsed
    )
    $clock = [Diagnostics.Stopwatch]::StartNew()
    if (-not $GetElapsed) { $GetElapsed = { $clock.Elapsed } }
    $limit = [TimeSpan]::FromMinutes(120)
    $startup = [TimeSpan]::FromMinutes(30)
    $stall = [TimeSpan]::FromMinutes(15)
    $nextReport = $lastAdvance = [TimeSpan]::Zero
    $highest = 0
    while ($true) {
        $history = & $ReadHistory
        $elapsed = & $GetElapsed
        $height = [long]$history.verified_height
        $target = [long]$history.target_height
        $status = "elapsed=$([int]$elapsed.TotalSeconds)s, verified=$height, target=$target, highest=$highest, ready=$($history.ready), requested=$($history.requested), source=$($history.source_target_available), error=$($history.error)"
        if ($elapsed -ge $limit) { throw "Installed Orchard history exceeded the 120 minute limit ($status)" }
        if ($history.ready -is [bool] -and $history.ready -and $target -gt 0 -and $height -ge $target) {
            return $history
        }
        if ($height -gt $highest) {
            $highest = $height
            $lastAdvance = $elapsed
        }
        if ($highest -eq 0 -and $elapsed -ge $startup) {
            throw "Installed Orchard history never started ($status)"
        }
        if ($highest -gt 0 -and ($elapsed - $lastAdvance) -ge $stall) {
            throw "Installed Orchard history stopped advancing ($status)"
        }
        if ($elapsed -ge $nextReport) {
            Write-Host "Installed Orchard history after restart ($status)"
            $nextReport = $elapsed.Add([TimeSpan]::FromMinutes(1))
        }
        & $PollDelay
    }
}
