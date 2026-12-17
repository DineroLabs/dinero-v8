param(
    [Parameter(Mandatory = $true)] [string]$InstallDir,
    [Parameter(Mandatory = $true)] [string]$Fixture
)

$ErrorActionPreference = 'Stop'
# APPDATA redirects the default folder, but Qt also reads native QSettings.
# Never launch the smoke against a remembered desktop profile or a live node.
if (Get-Process -Name 'dinero-qt','dinerod' -ErrorAction SilentlyContinue) {
    throw 'Use a disposable Windows session with no Dinero processes running'
}
$settings = 'HKCU:\Software\Dinero\Dinero\data'
foreach ($key in @($settings, 'HKCU:\Software\Dinero\OrganizationDefaults\data',
                    'HKLM:\Software\Dinero\Dinero\data', 'HKLM:\Software\Dinero\OrganizationDefaults\data')) {
    if (Test-Path -LiteralPath $key) {
        $existing = (Get-Item -LiteralPath $key).GetValueNames()
        if ($existing -match '^(active_dir_after_legacy_snapshot|use_preserved_legacy_dir|pending_wallet_recovery_target|recovered_wallet_dir)_v1$') {
            throw 'Use a disposable Windows account without saved Dinero folder settings'
        }
    }
}
$temp = if ($env:RUNNER_TEMP) { $env:RUNNER_TEMP } else { [IO.Path]::GetTempPath() }
$root = Join-Path $temp ("dinero-legacy-gui-smoke-" + [guid]::NewGuid().ToString('N'))
$appData = Join-Path $root 'Roaming'
$oldDir = Join-Path $appData 'Dinero'
New-Item -ItemType Directory -Force -Path $oldDir | Out-Null

# Reproduce a no-wallet Windows installation that kept its H99,677 node data.
& $Fixture $oldDir 99677
if ($LASTEXITCODE -ne 0) { throw 'Could not prepare the old Windows data folder' }
$oldIndex = Join-Path $oldDir 'blockchain\utxo'
$before = (Get-FileHash -LiteralPath $oldIndex -Algorithm SHA256).Hash

$priorAppData = $env:APPDATA
$qt = $null
try {
    $env:APPDATA = $appData
    $qt = Start-Process -FilePath (Join-Path $InstallDir 'dinero-qt.exe') `
        -RedirectStandardOutput (Join-Path $root 'qt-stdout.log') `
        -RedirectStandardError (Join-Path $root 'qt-stderr.log') -PassThru

    Add-Type -AssemblyName UIAutomationClient
    Add-Type -AssemblyName UIAutomationTypes
    $processCondition = [System.Windows.Automation.PropertyCondition]::new(
        [System.Windows.Automation.AutomationElement]::ProcessIdProperty, $qt.Id)
    # No click, keystroke or explicit -datadir. An empty legacy index must
    # advance to the new folder on its own with the installed daemon.
    $newDir = $null
    $child = $null
    $reportedDir = $null
    $rpcFailure = $null
    $deadline = (Get-Date).AddSeconds(120)
    do {
        $qt.Refresh()
        if ($qt.HasExited) { throw "Installed Qt exited during automatic startup (exit=$($qt.ExitCode))" }
        $windows = [System.Windows.Automation.AutomationElement]::RootElement.FindAll(
            [System.Windows.Automation.TreeScope]::Children, $processCondition)
        foreach ($window in $windows) {
            if ($window.Current.Name -eq 'Update Dinero wallet data') {
                throw 'Installed Qt still asks the user to choose a data folder'
            }
        }
        $newDirs = @(Get-ChildItem -LiteralPath $appData -Directory -Filter 'Dinero-current-*')
        if ($newDirs.Count -gt 1) { throw 'Recovery created multiple current-data folders' }
        $newDir = if ($newDirs.Count -eq 1) { $newDirs[0].FullName } else { $null }
        $child = Get-CimInstance Win32_Process -Filter "ParentProcessId=$($qt.Id) AND Name='dinerod.exe'" |
            Select-Object -First 1
        # Qt may use forward slashes in its Windows command line. Ask the
        # authenticated daemon which data folder it actually opened.
        if ($newDir -and $child) {
            $cookiePath = Join-Path $newDir '.cookie'
            if (Test-Path -LiteralPath $cookiePath) {
                try {
                    $cookie = (Get-Content -Raw -LiteralPath $cookiePath).Trim()
                    $auth = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($cookie))
                    $reply = Invoke-RestMethod -Uri 'http://127.0.0.1:20998/' -Method Post `
                        -Headers @{ Authorization = "Basic $auth" } -ContentType 'application/json' `
                        -Body '{"jsonrpc":"2.0","id":"legacy-gui-gate","method":"rpc.getcontext","params":{}}' `
                        -MaximumRedirection 0 -TimeoutSec 5
                    if (-not $reply.error -and $reply.result.datadir) {
                        $reportedDir = [System.IO.Path]::GetFullPath([string]$reply.result.datadir)
                        if ($reportedDir -ieq [System.IO.Path]::GetFullPath($newDir)) { break }
                    }
                } catch {
                    $rpcFailure = $_.Exception.GetType().Name
                }
            }
        }
        Start-Sleep -Seconds 1
    } while ((Get-Date) -lt $deadline)
    $expectedDir = if ($newDir) { [System.IO.Path]::GetFullPath($newDir) } else { $null }
    if (-not $expectedDir -or -not $child -or $reportedDir -ine $expectedDir) {
        throw "Installed Qt did not use the separate folder (new=$newDir, rpc=$reportedDir, child=$($child.ProcessId), rpc_failure=$rpcFailure)"
    }
    $saved = Get-ItemPropertyValue -LiteralPath $settings -Name 'active_dir_after_legacy_snapshot_v1'
    if (-not $saved -or [IO.Path]::GetFullPath($saved) -ine $expectedDir) {
        throw 'Installed Qt did not remember the automatic selection for the next launch'
    }
    if ((Get-FileHash -LiteralPath $oldIndex -Algorithm SHA256).Hash -ne $before) {
        throw 'Old snapshot index changed during GUI recovery'
    }
    Write-Host 'Installed Qt chose and saved a separate folder automatically for empty H99677. The daemon used it and the original index was unchanged.'
} finally {
    $env:APPDATA = $priorAppData
    if ($qt) {
        Get-CimInstance Win32_Process -Filter "ParentProcessId=$($qt.Id) AND Name='dinerod.exe'" |
            ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
        $qt.Refresh()
        if (-not $qt.HasExited) { Stop-Process -Id $qt.Id -Force -ErrorAction SilentlyContinue }
    }
    # Only clear the settings written for this unique temporary profile.
    if (Test-Path -LiteralPath $settings) {
        $saved = (Get-Item -LiteralPath $settings).GetValue('active_dir_after_legacy_snapshot_v1')
        if ($saved -and [IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($saved)) -ieq $appData) {
            Remove-ItemProperty -LiteralPath $settings -Name 'use_preserved_legacy_dir_v1' -ErrorAction SilentlyContinue
            Remove-ItemProperty -LiteralPath $settings -Name 'active_dir_after_legacy_snapshot_v1'
        }
    }
}
