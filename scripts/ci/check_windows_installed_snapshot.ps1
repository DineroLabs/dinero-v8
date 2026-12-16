param(
    [Parameter(Mandatory = $true)] [string]$InstallDir,
    [Parameter(Mandatory = $true)] [string]$DataDir,
    [Parameter(Mandatory = $true)] [string]$Manifest,
    [Parameter(Mandatory = $true)] [System.Diagnostics.Process]$InitialQt
)

$ErrorActionPreference = 'Stop'
$cli = Join-Path $InstallDir 'dinero-cli.exe'
$qtExe = Join-Path $InstallDir 'dinero-qt.exe'
$daemonExe = Join-Path $InstallDir 'dinerod.exe'
$manifestData = Get-Content -Raw -LiteralPath $Manifest | ConvertFrom-Json
$base = $manifestData.snapshot
if ($manifestData.network -ne 'mainnet' -or $manifestData.format_version -ne 6 -or
    $manifestData.snapshot_profile -ne 'full' -or -not $base.height -or
    $base.block_hash -notmatch '^[0-9a-f]{64}$') {
    throw 'Installed desktop manifest is missing its full-v6 mainnet base'
}

function Get-NodeRpc {
    param([string]$Method, [string[]]$Arguments = @(), [int]$TimeoutSeconds = 8)
    $prior = $ErrorActionPreference
    try {
        $ErrorActionPreference = 'Continue'
        $value = & $cli "-datadir=$DataDir" "-rpcclienttimeout=$TimeoutSeconds" $Method @Arguments 2>$null
        if ($LASTEXITCODE -ne 0 -or -not $value) { return $null }
        $text = $value -join [Environment]::NewLine
        try { return ($text | ConvertFrom-Json -ErrorAction Stop) }
        catch { return $text.Trim() }
    } finally {
        $ErrorActionPreference = $prior
    }
}

# dinero-cli's HTTP command dispatcher only exposes a small fixed command set;
# wallet.createhd is a native RPC used by the GUI, so call the installed node
# directly with the same named arguments. Never print its mnemonic response.
function New-InstalledWallet {
    $nodeInfoPath = Join-Path $DataDir 'nodeinfo.json'
    $cookiePath = Join-Path $DataDir '.cookie'
    # A daemon can serve RPC before writing nodeinfo.json (and some profiles
    # never write it). Mirror dinero-cli's local default in that case.
    $rpcUrl = [uri]'http://127.0.0.1:20998/'
    if (Test-Path -LiteralPath $nodeInfoPath) {
        $nodeInfo = Get-Content -Raw -LiteralPath $nodeInfoPath | ConvertFrom-Json
        if ($nodeInfo.rpc.url) { $rpcUrl = [uri]($nodeInfo.rpc.url) }
    }
    if ($rpcUrl.Scheme -ne 'http' -or $rpcUrl.Host -notin @('127.0.0.1', 'localhost', '::1', '[::1]')) {
        throw 'Installed node advertised a non-local wallet RPC endpoint'
    }
    $cookie = (Get-Content -Raw -LiteralPath $cookiePath).Trim()
    if (-not $cookie) { throw 'Installed node has no RPC cookie' }
    $auth = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($cookie))
    $request = @{
        jsonrpc = '2.0'
        id = 'windows-fresh-wallet-gate'
        method = 'wallet.createhd'
        params = @{ name = 'WindowsFreshInstallGate'; word_count = 12; initial_taproot_addresses = 20;
            allow_deferred_orchard = $true }
    } | ConvertTo-Json -Depth 4 -Compress
    try {
        $response = Invoke-RestMethod -Uri $rpcUrl.AbsoluteUri -Method Post `
            -Headers @{ Authorization = "Basic $auth" } -ContentType 'application/json' `
            -Body $request -TimeoutSec 1200
    } catch {
        $kind = $_.Exception.GetType().Name
        $status = if ($_.Exception -is [System.Net.WebException]) {
            [string]$_.Exception.Status
        } else { 'unavailable' }
        throw "Installed wallet RPC transport failed ($kind, status=$status)"
    }
    if ($response.error) {
        # HTTP promotes handler refusals to the top-level JSON-RPC error.
        # The node carries only the typed creation refusal and retry flag in
        # error.data; never retry from an English message or a generic -32603.
        $typed = $response.error.data.wallet_creation
        if ($typed -and $typed.error_code -in @('snapshot_bootstrap_pending', 'orchard_history_pending') -and
            $typed.retryable -eq $true) {
            return [PSCustomObject]@{ error = [string]$response.error.message;
                error_code = [string]$typed.error_code; retryable = $true }
        }
        $message = [string]$response.error.message
        if ($message.Length -gt 300) { $message = $message.Substring(0, 300) }
        throw "Installed wallet RPC refusal (rpc_code=$($response.error.code), error_code=$($typed.error_code), message=$message)"
    }
    return $response.result
}

# Use only the installed daemon's loopback RPC and cookie. The wallet binding
# and Orchard address stay in memory; the release log records only readiness.
function Invoke-InstalledWalletRpc {
    param([string]$Method, [hashtable]$Params, [int]$TimeoutSeconds = 1200)
    $nodeInfoPath = Join-Path $DataDir 'nodeinfo.json'
    $cookiePath = Join-Path $DataDir '.cookie'
    $rpcUrl = [uri]'http://127.0.0.1:20998/'
    if (Test-Path -LiteralPath $nodeInfoPath) {
        $nodeInfo = Get-Content -Raw -LiteralPath $nodeInfoPath | ConvertFrom-Json
        if ($nodeInfo.rpc.url) { $rpcUrl = [uri]($nodeInfo.rpc.url) }
    }
    if ($rpcUrl.Scheme -ne 'http' -or $rpcUrl.Host -notin @('127.0.0.1', 'localhost', '::1', '[::1]')) {
        throw 'Installed node advertised a non-local wallet RPC endpoint'
    }
    $cookie = (Get-Content -Raw -LiteralPath $cookiePath).Trim()
    if (-not $cookie) { throw 'Installed node has no RPC cookie' }
    $auth = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($cookie))
    $request = @{
        jsonrpc = '2.0'; id = 'windows-wallet-post-history-gate';
        method = $Method; params = $Params
    } | ConvertTo-Json -Depth 5 -Compress
    try {
        $response = Invoke-RestMethod -Uri $rpcUrl.AbsoluteUri -Method Post `
            -Headers @{ Authorization = "Basic $auth" } -ContentType 'application/json' `
            -Body $request -TimeoutSec $TimeoutSeconds
    } catch {
        $status = if ($_.Exception -is [System.Net.WebException]) {
            [string]$_.Exception.Status
        } else { 'unavailable' }
        throw "Installed $Method RPC transport failed ($($_.Exception.GetType().Name), status=$status, timeout=${TimeoutSeconds}s)"
    }
    if ($response.error) {
        $message = [string]$response.error.message
        if ($message.Length -gt 300) { $message = $message.Substring(0, 300) }
        $reason = [string]$response.error.data.orchard.error_code
        # A verified history download can precede the wallet replay. The
        # replay is retained after a moving-tip refusal, so a later request
        # can use it without another activation-prefix scan.
        if ($Method -eq 'wallet.orchard.createaccount' -and
            $response.error.code -eq -32603 -and
            $message -eq 'Authenticated Orchard replay source unavailable') {
            return [PSCustomObject]@{ replay_pending = $true }
        }
        throw "Installed $Method RPC refused (code=$($response.error.code), reason=$reason, message=$message)"
    }
    if ($response.result.error) {
        throw "Installed $Method refused (reason=$($response.result.error_code))"
    }
    return $response.result
}

function Get-EmbeddedDaemon {
    param([System.Diagnostics.Process]$Qt)
    Get-CimInstance Win32_Process -Filter "ParentProcessId=$($Qt.Id) AND Name='dinerod.exe'" |
        Where-Object { $_.ExecutablePath -eq $daemonExe } |
        Select-Object -First 1
}

function Wait-SelectedTip {
    param([System.Diagnostics.Process]$Qt, [int]$MinHeight, [bool]$ProveImport, [int]$Minutes)
    $started = Get-Date
    $deadline = $started.AddMinutes($Minutes)
    $nextReport = $started
    $sawImport = $false
    $last = $null
    do {
        $Qt.Refresh()
        if ($Qt.HasExited) { throw "Installed Qt exited during catch-up: $($Qt.ExitCode)" }
        if (-not (Get-EmbeddedDaemon $Qt)) {
            Start-Sleep -Seconds 5
            continue
        }
        $status = (Get-NodeRpc 'getsnapshotbootstrapstatus').snapshot_bootstrap
        if ($status.fatal) { throw "Installed snapshot became fatal: $($status.fatal_reason)" }
        $sawImport = $sawImport -or (
            $status.assumeutxo_active -and $status.snapshot_base_height -eq $base.height -and
            $status.snapshot_base_block -eq $base.block_hash)
        $last = Get-NodeRpc 'getblockchaininfo'
        if ((Get-Date) -ge $nextReport) {
            $elapsed = [int]((Get-Date) - $started).TotalSeconds
            Write-Host "Installed GUI progress after ${elapsed}s (blocks=$($last.blocks), headers=$($last.headers), imported=$sawImport)"
            $nextReport = (Get-Date).AddMinutes(1)
        }
        if ($last.chain -eq 'mainnet' -and $last.blocks -ge $MinHeight -and
            $last.blocks -eq $last.headers -and $last.initialblockdownload -eq $false -and
            ($sawImport -or -not $ProveImport)) {
            $baseHash = Get-NodeRpc 'getblockhash' @([string]$base.height)
            $peers = Get-NodeRpc 'getconnectioncount'
            if ($baseHash -eq $base.block_hash -and [int]$peers -gt 0) {
                return [PSCustomObject]@{ blocks = $last.blocks; headers = $last.headers;
                    hash = $last.bestblockhash; peers = $peers; imported = $sawImport;
                    elapsed_seconds = [int]((Get-Date) - $started).TotalSeconds }
            }
        }
        Start-Sleep -Seconds 5
    } while ((Get-Date) -lt $deadline)
    throw "Installed GUI did not catch up from H$($base.height) to H$MinHeight (last blocks=$($last.blocks), headers=$($last.headers), imported=$sawImport)"
}

function Stop-InstalledQt {
    param([System.Diagnostics.Process]$Qt)
    $Qt.Refresh()
    if ($Qt.HasExited) { throw "Installed Qt exited before it could close (exit=$($Qt.ExitCode))" }
    $child = Get-EmbeddedDaemon $Qt
    if (-not $child) { throw 'Installed Qt has no bundled daemon to close' }
    $daemon = [System.Diagnostics.Process]::GetProcessById($child.ProcessId)
    # Retain both process handles so Windows still exposes their exit codes.
    try {
        $null = $Qt.Handle
        $null = $daemon.Handle
        $windowDeadline = (Get-Date).AddSeconds(30)
        do {
            $Qt.Refresh()
            if ($Qt.HasExited) { throw "Installed Qt exited before close (exit=$($Qt.ExitCode))" }
            $closeRequested = $Qt.CloseMainWindow()
            if (-not $closeRequested) { Start-Sleep -Milliseconds 500 }
        } while (-not $closeRequested -and (Get-Date) -lt $windowDeadline)
        if (-not $closeRequested) {
            throw "Could not close the installed Qt window (title=$($Qt.MainWindowTitle), hwnd=$($Qt.MainWindowHandle))"
        }
        if (-not $Qt.WaitForExit(150000)) { throw 'Installed Qt did not close within 150 seconds' }
        if ($Qt.ExitCode -ne 0) { throw "Installed Qt did not exit cleanly (exit=$($Qt.ExitCode))" }
        if (-not $daemon.WaitForExit(5000)) { throw 'Installed Qt left its bundled daemon running' }
        if ($daemon.ExitCode -ne 0) { throw "Installed daemon stopped uncleanly (exit=$($daemon.ExitCode))" }
        $daemonLog = Join-Path $DataDir 'embedded-daemon.log'
        if (-not (Select-String -LiteralPath $daemonLog -SimpleMatch 'phase=shutdown_complete' -Quiet)) {
            throw 'Installed daemon did not record completed shutdown'
        }
        Write-Host 'Installed Qt and its bundled daemon exited cleanly'
    } finally {
        $daemon.Dispose()
    }
}

$qt = $InitialQt
try {
    # The first hosted run was still validating forward blocks at its original
    # 25-minute deadline. Budget for cold header indexing, import and catch-up.
    $fresh = Wait-SelectedTip -Qt $qt -MinHeight ([int]$base.height + 288) -ProveImport $true -Minutes 60
    Write-Host "Installed Qt reached H$($fresh.blocks) with $($fresh.peers) peers"
    # Use the same native RPC and address count as the GUI wizard. Keep the
    # returned mnemonic in memory; never print it to the release log.
    $walletStarted = Get-Date
    $walletDeadline = $walletStarted.AddMinutes(45)
    $nextWalletReport = $walletStarted
    do {
        $create = New-InstalledWallet
        if (-not $create -or $create.error_code -notin @('snapshot_bootstrap_pending', 'orchard_history_pending') -or
            $create.retryable -ne $true -or (Get-Date) -ge $walletDeadline) { break }
        if ((Get-Date) -ge $nextWalletReport) {
            $elapsed = [int]((Get-Date) - $walletStarted).TotalSeconds
            $history = (Get-NodeRpc 'getsnapshotbootstrapstatus').orchard_history
            Write-Host "Installed wallet creation awaits verified history after ${elapsed}s (code=$($create.error_code), ready=$($history.ready), verified=$($history.verified_height), target=$($history.target_height))"
            $nextWalletReport = (Get-Date).AddMinutes(1)
        }
        Start-Sleep -Seconds 15
    } while ((Get-Date) -lt $walletDeadline)
    if (-not $create) { throw 'Fresh installed Windows wallet creation returned no result' }
    $complete = $create.first_orchard_address -and $create.addresses_ready -eq $true
    $deferred = $create.orchard_deferred -eq $true -and -not $create.first_orchard_address -and
        $create.addresses_ready -ne $true
    $orchardAfterHistory = [bool]$complete
    if ($create.error -or $create.success -eq $false -or -not $create.mnemonic -or
        -not $create.first_address -or -not $create.first_p2mr_address -or
        -not ($complete -or $deferred)) {
        throw "Fresh installed Windows wallet creation failed (code=$($create.error_code), error=$($create.error), orchard_deferred=$($create.orchard_deferred), addresses_ready=$($create.addresses_ready))"
    }
    Remove-Variable create
    $walletSeconds = [int]((Get-Date) - $walletStarted).TotalSeconds
    if ($walletSeconds -gt 180) {
        throw "Fresh installed Windows wallet took ${walletSeconds}s after tip; first-run target is 180s"
    }
    if ($deferred) {
        Write-Host "Fresh installed Windows wallet with Taproot/P2MR receivers and explicit Orchard pending state was created after ${walletSeconds}s"
    } else {
        Write-Host "Fresh installed Windows wallet and all three receive address types were created after ${walletSeconds}s"
    }
    Stop-InstalledQt $qt
    $launch = @{
        FilePath = $qtExe
        ArgumentList = ('"-datadir=' + $DataDir + '"')
        RedirectStandardOutput = "$DataDir\qt-restart-stdout.log"
        RedirectStandardError = "$DataDir\qt-restart-stderr.log"
        PassThru = $true
    }
    $qt = Start-Process @launch
    $restart = Wait-SelectedTip -Qt $qt -MinHeight $fresh.blocks -ProveImport $false -Minutes 20
    Write-Host "Restarted Qt selected H$($restart.blocks) with $($restart.peers) peers"
    $wallet = Invoke-InstalledWalletRpc -Method 'wallet.getinfo' -Params @{} -TimeoutSeconds 120
    if ($wallet.wallet_name -ne 'WindowsFreshInstallGate' -or -not $wallet.has_active_wallet -or $wallet.locked) {
        throw 'Created wallet did not reopen unlocked after installed Qt restart'
    }
    Write-Host 'Created Windows wallet persisted through Qt restart'
    if ($deferred) {
        $historyDeadline = (Get-Date).AddMinutes(60)
        $nextHistoryReport = Get-Date
        do {
            $history = (Get-NodeRpc 'getsnapshotbootstrapstatus').orchard_history
            if ($history.ready -eq $true -and [int]$history.target_height -gt 0 -and
                [int]$history.verified_height -ge [int]$history.target_height) { break }
            if ((Get-Date) -ge $nextHistoryReport) {
                Write-Host "Installed Orchard history after restart (ready=$($history.ready), verified=$($history.verified_height), target=$($history.target_height))"
                $nextHistoryReport = (Get-Date).AddMinutes(1)
            }
            Start-Sleep -Seconds 15
        } while ((Get-Date) -lt $historyDeadline)
        if ($history.ready -ne $true -or [int]$history.target_height -le 0 -or
            [int]$history.verified_height -lt [int]$history.target_height) {
            throw 'Installed Orchard history did not become fully verified after wallet restart'
        }
        $binding = Invoke-InstalledWalletRpc -Method 'wallet.orchard.getwalletbinding' `
            -Params @{ wallet_name = 'WindowsFreshInstallGate' } -TimeoutSeconds 120
        if ($binding.wallet_name -ne 'WindowsFreshInstallGate' -or
            $binding.wallet_binding -notmatch '^[0-9a-f]{64}$') {
            throw 'Created wallet has no valid Orchard binding after history verification'
        }
        # The public registry requires the current wallet binding, then removes
        # it before passing the account-only payload to the implementation.
        # Verified history can still be replaying in the background. At
        # H195739 the Windows runner verified 26,624 of 45,740 blocks in
        # 1,173 seconds. Share one budget across the blocking RPC and any
        # explicit replay-pending responses. Never retry transport failures.
        $accountBudget = [TimeSpan]::FromMinutes(90)
        $accountClock = [Diagnostics.Stopwatch]::StartNew()
        Write-Host "Installed history verified through H$($history.verified_height). Waiting for wallet replay and Orchard account 0."
        $nextAccountReport = Get-Date
        do {
            $remaining = [int][Math]::Floor(($accountBudget - $accountClock.Elapsed).TotalSeconds)
            if ($remaining -lt 1) { break }
            $orchard = Invoke-InstalledWalletRpc -Method 'wallet.orchard.createaccount' `
                -Params @{ account = 0; wallet_binding = $binding.wallet_binding } -TimeoutSeconds $remaining
            if ($orchard.replay_pending -ne $true) { break }
            if ((Get-Date) -ge $nextAccountReport) {
                Write-Host 'Installed Orchard account waits for the verified wallet replay to be adopted'
                $nextAccountReport = (Get-Date).AddMinutes(1)
            }
            $pause = [int][Math]::Floor(($accountBudget - $accountClock.Elapsed).TotalSeconds)
            if ($pause -lt 1) { break }
            Start-Sleep -Seconds ([Math]::Min(10, $pause))
        } while ($accountClock.Elapsed -lt $accountBudget)
        if ($orchard.replay_pending -eq $true -or $accountClock.Elapsed -ge $accountBudget) {
            throw "Verified Orchard wallet replay was not adopted within $($accountBudget.TotalMinutes) minutes"
        }
        if ($orchard.account -ne 0 -or -not $orchard.address) {
            throw 'Deferred Orchard account 0 did not issue a receive address'
        }
        $orchardAfterHistory = $true
        Write-Host "Deferred Orchard account 0 issued a receive address after verified history ($([int]$accountClock.Elapsed.TotalSeconds)s)"
    }
    Stop-InstalledQt $qt
    [ordered]@{ primary = $base.height; base_hash = $base.block_hash;
        fresh = $fresh; cold_restart = $restart; wallet_seconds = $walletSeconds;
        orchard_deferred = [bool]$deferred; orchard_account_after_history = $orchardAfterHistory } |
        ConvertTo-Json -Depth 4 | Tee-Object -FilePath 'installed-windows-snapshot-result.json'
} finally {
    if ($qt -and -not $qt.HasExited) {
        $child = Get-EmbeddedDaemon $qt
        $null = Get-NodeRpc 'stop'
        if (-not $qt.WaitForExit(15000)) { Stop-Process -Id $qt.Id -Force }
        if ($child) { Stop-Process -Id $child.ProcessId -Force -ErrorAction SilentlyContinue }
    }
}
