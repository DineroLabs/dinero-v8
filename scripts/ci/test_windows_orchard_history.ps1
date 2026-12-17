$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\wait_windows_orchard_history.ps1"

function Test-Trace {
    param([array]$Trace, [string]$Failure = '')
    $script:tick = 0
    $script:samples = $Trace
    try {
        $result = Wait-InstalledOrchardHistory -ReadHistory {
            if ($script:tick -ge $script:samples.Count) { throw 'Exhausted history trace' }
            $row = $script:samples[$script:tick]
            if ($row.Count -gt 1) {
                [PSCustomObject]@{ verified_height = $row[1]; target_height = $row[2]; ready = $row[3] }
            }
        } -GetElapsed {
            [TimeSpan]::FromMinutes($script:samples[$script:tick][0])
        } -PollDelay { $script:tick++ }
    } catch {
        if ($Failure -and $_.Exception.Message.Contains($Failure)) { return }
        throw
    }
    if ($Failure -or $script:tick -ne ($Trace.Count - 1) -or $result.ready -ne $true) {
        throw "History trace finished incorrectly at sample $script:tick (expected error '$Failure')"
    }
}

# H198077 tag run was still advancing after 59 minutes. Require the final
# ready observation, even after the height has caught up with the target.
Test-Trace @(@(0,0,0,$false), @(8,150614,198986,$false), @(20,162002,199000,$false),
    @(32,173800,199014,$false), @(44,185019,199022,$false), @(55,194179,199028,$false),
    @(59,196077,199034,$false), @(60), @(67,199040,199040,$false), @(68,199041,199041,$true))
Test-Trace @(@(0), @(29,0,0,$true), @(30)) 'never started'
Test-Trace @(@(0,150020,200000,$false), @(10,150010,200010,$false),
    @(15,150020,200015,$false)) 'stopped advancing'
Test-Trace @(@(0,500,501,$true), @(15)) 'stopped advancing'
Test-Trace @(@(0,500,500,'true'), @(14,501,501,$true))
$slow = foreach ($minute in 0..12) { ,@(($minute * 10), (150000 + $minute), 200000, $false) }
Test-Trace $slow '120 minute limit'
Write-Host 'Installed Windows history timing tests passed'
