param(
    [Parameter(Mandatory = $true)] [string]$ArtifactRoot
)

$ErrorActionPreference = 'Stop'
$source = '4f1f85ead799bda987e006bcdaee0e570ac243bd'
$dist = Join-Path $ArtifactRoot 'dinero-v8\dinero-v8\packaging\windows\dist'
$files = @{
    'Dinero-8.2.8-windows-x86_64-Setup.exe' = '81a2095e4ec8eb584be0889abbbd8c466d0c8655c0c174655d048bbd81c22d8e'
    'Dinero-Server-8.2.8-windows-x86_64-Setup.exe' = '6de99accbd1133812f2fe8c0439bd379016d4dcc5cf290f73a28b40a54415778'
    'dinero-v8.2.8-windows-x86_64-msvc.zip' = '9da328fa39cc0192e1b1559c2343dc596ba16138b860e60cce54e54edb3a97ca'
}
foreach ($name in $files.Keys) {
    $path = Join-Path $dist $name
    if (-not (Test-Path -LiteralPath $path)) { throw "Missing signed artifact: $name" }
    $actual = (Get-FileHash -Algorithm SHA256 -LiteralPath $path).Hash.ToLowerInvariant()
    if ($actual -ne $files[$name]) { throw "Signed artifact digest differs: $name" }
    if ($name.EndsWith('.exe') -and (Get-AuthenticodeSignature -LiteralPath $path).Status -ne 'Valid') {
        throw "Signed installer signature invalid: $name"
    }
}
Write-Host 'Three tag-source Windows artifact hashes match the pinned signed build'

$guiDir = Join-Path $env:ProgramFiles 'Dinero'
$guiInstaller = Join-Path $dist 'Dinero-8.2.8-windows-x86_64-Setup.exe'
$install = Start-Process -FilePath $guiInstaller -ArgumentList '/S' -Wait -PassThru
if ($install.ExitCode -ne 0) { throw "GUI installer exited $($install.ExitCode)" }
foreach ($name in @('dinero-qt.exe', 'dinerod.exe', 'dinero-cli.exe', 'Uninstall.exe')) {
    if (-not (Test-Path -LiteralPath (Join-Path $guiDir $name))) { throw "Installed GUI missing $name" }
}
foreach ($name in @('dinero-qt.exe', 'dinerod.exe', 'dinero-cli.exe')) {
    if ((Get-AuthenticodeSignature -LiteralPath (Join-Path $guiDir $name)).Status -ne 'Valid') {
        throw "Installed GUI signature invalid: $name"
    }
}
$version = (& (Join-Path $guiDir 'dinerod.exe') --version) -join [Environment]::NewLine
if ($LASTEXITCODE -ne 0 -or -not $version.Contains($source)) { throw 'Installed GUI daemon source does not match v8.2.8 tag' }
$catalog = Get-Content -Raw packaging/snapshot/desktop-inputs-candidate.json | ConvertFrom-Json
$manifest = Join-Path $guiDir "$($catalog.primary.filename).manifest.json"
if (-not (Test-Path -LiteralPath $manifest)) { throw 'Installed GUI missing its full-v6 snapshot manifest' }

$dataDir = Join-Path $env:RUNNER_TEMP 'dinero-v828-signed-gui'
New-Item -ItemType Directory -Force -Path $dataDir | Out-Null
$qt = Start-Process -FilePath (Join-Path $guiDir 'dinero-qt.exe') `
    -ArgumentList ('"-datadir=' + $dataDir + '"') `
    -RedirectStandardOutput (Join-Path $dataDir 'qt-stdout.log') `
    -RedirectStandardError (Join-Path $dataDir 'qt-stderr.log') -PassThru
try {
    .\scripts\ci\check_windows_installed_snapshot.ps1 -InstallDir $guiDir `
        -DataDir $dataDir -Manifest $manifest -InitialQt $qt -CatchUpMinutes 90
} finally {
    $qt.Refresh()
    if (-not $qt.HasExited) { Stop-Process -Id $qt.Id -Force -ErrorAction SilentlyContinue }
    Get-Process dinerod -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
}
$uninstall = Start-Process -FilePath (Join-Path $guiDir 'Uninstall.exe') -ArgumentList '/S' -Wait -PassThru
if ($uninstall.ExitCode -ne 0) { throw 'GUI uninstaller failed' }
Write-Host 'Signed GUI install, snapshot sync, wallet, Orchard account, restart, and uninstall passed'

$serverDir = Join-Path $env:ProgramFiles 'Dinero-Server'
$serverInstaller = Join-Path $dist 'Dinero-Server-8.2.8-windows-x86_64-Setup.exe'
$install = Start-Process -FilePath $serverInstaller -ArgumentList '/S' -Wait -PassThru
if ($install.ExitCode -ne 0) { throw "Server installer exited $($install.ExitCode)" }
foreach ($name in @('dinerod.exe', 'dinero-cli.exe', 'Uninstall.exe')) {
    if (-not (Test-Path -LiteralPath (Join-Path $serverDir $name))) { throw "Installed server missing $name" }
}
foreach ($name in @('dinerod.exe', 'dinero-cli.exe')) {
    if ((Get-AuthenticodeSignature -LiteralPath (Join-Path $serverDir $name)).Status -ne 'Valid') {
        throw "Installed server signature invalid: $name"
    }
}
$version = (& (Join-Path $serverDir 'dinerod.exe') --version) -join [Environment]::NewLine
if ($LASTEXITCODE -ne 0 -or -not $version.Contains($source)) { throw 'Installed server source does not match v8.2.8 tag' }
$serverData = Join-Path $env:ProgramData 'Dinero'
$deadline = (Get-Date).AddSeconds(180)
$ready = $false
do {
    Start-Sleep -Seconds 2
    $service = Get-CimInstance Win32_Service -Filter "Name='Dinerod'"
    if ($service -and $service.State -eq 'Running' -and $service.ProcessId -gt 0) {
        $prior = $ErrorActionPreference
        try {
            $ErrorActionPreference = 'Continue'
            $chain = & (Join-Path $serverDir 'dinero-cli.exe') "-datadir=$serverData" getblockchaininfo 2>$null
            $cliExit = $LASTEXITCODE
        } finally {
            $ErrorActionPreference = $prior
        }
        if ($cliExit -eq 0) {
            $info = $chain | ConvertFrom-Json
            if ($info.chain -eq 'mainnet') { $ready = $true; break }
        }
    }
} while ((Get-Date) -lt $deadline)
if (-not $ready) { throw 'Fresh installed server never reached mainnet RPC readiness' }
$stablePid = $service.ProcessId
Start-Sleep -Seconds 15
$service = Get-CimInstance Win32_Service -Filter "Name='Dinerod'"
if ($service.State -ne 'Running' -or $service.ProcessId -ne $stablePid) {
    throw 'Fresh installed server restarted after readiness'
}
$uninstall = Start-Process -FilePath (Join-Path $serverDir 'Uninstall.exe') -ArgumentList '/S' -Wait -PassThru
if ($uninstall.ExitCode -ne 0) { throw 'Server uninstaller failed' }
Write-Host 'Signed server install, mainnet RPC, stable service, and uninstall passed'

@{
    status = 'PASS'
    source_commit = $source
    signed_producer_run = 47043588996
    installed_gui_snapshot_wallet_orchard_restart = 'PASS'
    installed_server_mainnet_service = 'PASS'
    sha256 = $files
} | ConvertTo-Json -Depth 4 | Out-File -Encoding utf8 'signed-windows-installers-result.json'
