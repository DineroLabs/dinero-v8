# Stage all the daemon binaries + dinero-qt + Qt6 runtime via
# windeployqt, then run makensis to produce the Windows user installer.
# By default this also emits the headless operator zip via
# package-daemon-stack.ps1 so release day produces both Windows artifacts:
#
#   dist/Dinero-<VERSION>-windows-x86_64-Setup.exe
#   dist/dinero-v<VERSION>-windows-x86_64-msvc.zip
#
# Phase 3 of the v8.0.0 monorepo consolidation: defaults now point at
# the in-tree qt/ subdir build output (build-msvc-native\qt\Release)
# instead of the pre-consolidation sibling repo (..\dinero-qt). Operators
# building from a pre-v8 layout can still override via -QtBuildDir /
# -QtRepoDir to point at the old sibling-repo paths.
#
# Prerequisites (one-time per machine):
#   - Visual Studio 2022 Build Tools (provides cl.exe + nmake)
#   - Qt 6.9.x MSVC2022 64-bit at C:\Qt\6.9.x\msvc2022_64
#       (override with -QtBin if installed elsewhere)
#   - NSIS at "C:\Program Files (x86)\NSIS\makensis.exe"
#       (winget install NSIS.NSIS)
#   - The Dinero monorepo stack already built under
#       build-msvc-native\ via:
#       cmake -S . -B build-msvc-native -G "Visual Studio 17 2022" -A x64 ^
#             -DCMAKE_BUILD_TYPE=Release ^
#             -DDINERO_BUILD_QT=ON -DDINERO_BUILD_MINER=ON ^
#             -DMINER_ENABLE_CUDA=ON -DMINER_ENABLE_OPENCL=ON ^
#             -DENABLE_GPU_MINING=ON -DENABLE_GRPC=OFF ^
#             -DENABLE_HARDWARE_WALLETS=OFF ^
#             -DDINERO_ENABLE_QUIC=ON ^
#             -DCMAKE_PREFIX_PATH="C:\Qt\6.9.1\msvc2022_64"
#       cmake --build build-msvc-native --config Release ^
#             --target dinerod dinero-cli dinero-solo-miner-cli dinero-qt ^
#                      dinero-seeder dinero-miner dinero-stratum-worker ^
#                      dinero-gpu-miner dinero-wallet-cli
#
# Usage:
#   .\packaging\windows\build-installer.ps1 -Version 8.0.0
#   .\packaging\windows\build-installer.ps1 -Version 8.0.0-rc1
#   .\packaging\windows\build-installer.ps1 -QtBin "C:\Qt\6.9.2\msvc2022_64\bin"

[CmdletBinding()]
param(
    [string]$Version       = '8.0.0-dev',
    [string]$DaemonBuildDir = '',
    [string]$QtBuildDir    = '',
    [string]$QtRepoDir     = '',
    [string]$QtBin         = 'C:\Qt\6.9.1\msvc2022_64\bin',
    [string]$CudaBin       = "$env:CUDA_PATH\bin",
    [string]$VcpkgBin      = "$env:USERPROFILE\vcpkg\installed\x64-windows\bin",
    [string]$Makensis      = 'C:\Program Files (x86)\NSIS\makensis.exe',
    # DineroLabs/dinero-sv2 release-build output. Defaults to the conventional
    # sibling-repo layout (..\dinero-sv2\target\release). If the two SV2 miner
    # binaries are present, they're bundled alongside dinero-qt.exe so the
    # qt UI's SV2 Pool tab discovers them out-of-the-box. Missing -> soft-warn
    # and skip (operator cuts without a Rust toolchain still produce a valid
    # installer, just without the SV2 Pool lane).
    [string]$Sv2BuildDir   = '',
    [switch]$SkipOperatorZip,
    # AssumeUTXO primary + exact-lifecycle fallback bundled next to dinero-qt.exe.
    # Their installed names are derived from qt/src/main.cpp, preventing drift
    # between the package and the paths the GUI passes to dinerod. Source
    # precedence is explicit path > dist cache > snapshot store download.
    [string]$SnapshotFileName   = '',
    [string]$SnapshotPath       = '',
    [string]$SnapshotManifestPath = '',
    [string]$SnapshotRecentFallbackFileName = '',
    [string]$SnapshotRecentFallbackPath = '',
    [string]$SnapshotRecentFallbackManifestPath = '',
    [string]$SnapshotFallbackFileName   = '',
    [string]$SnapshotFallbackPath       = '',
    [string]$SnapshotFallbackManifestPath = '',
    [string]$SnapshotLegacyFallbackFileName = '',
    [string]$SnapshotLegacyFallbackPath = '',
    [string]$SnapshotLegacyFallbackManifestPath = '',
    [string]$SnapshotOldestFallbackFileName = '',
    [string]$SnapshotOldestFallbackPath = '',
    [string]$SnapshotOldestFallbackManifestPath = '',
    [switch]$NoSnapshot
)

$ErrorActionPreference = 'Stop'

$ScriptDir   = Split-Path -Parent $MyInvocation.MyCommand.Path
$ProjectRoot = (Resolve-Path (Join-Path $ScriptDir '..\..')).Path

# Every snapshot the builder downloads comes from the one store the catalog names.
$SnapshotStore = ([string](Get-Content -Raw (Join-Path $ProjectRoot 'packaging\snapshot\desktop-inputs-candidate.json') | ConvertFrom-Json).store).TrimEnd('/')
if (-not $SnapshotStore.StartsWith('https://')) { throw 'Snapshot catalog names no HTTPS snapshot store.' }

if (-not $DaemonBuildDir) {
    $DaemonBuildDir = Join-Path $ProjectRoot 'build-msvc-native\Release'
}
if (-not $QtBuildDir) {
    # v8 monorepo: dinero-qt is built in-tree under qt/. The Visual Studio
    # generator's multi-config output puts it at <build>\qt\Release\.
    $QtBuildDir = Join-Path $ProjectRoot 'build-msvc-native\qt\Release'
}
if (-not $QtRepoDir) {
    # v8 monorepo: qt/ is a subdir of the dinero repo, not a sibling.
    $QtRepoDir = Join-Path $ProjectRoot 'qt'
}

$Stage   = Join-Path $ScriptDir 'dist\installer-stage'
$DistDir = Join-Path $ScriptDir 'dist'

# Derive all installed filenames from the GUI's compiled-in constants.
if ((-not $SnapshotFileName -or -not $SnapshotRecentFallbackFileName -or -not $SnapshotFallbackFileName -or -not $SnapshotLegacyFallbackFileName -or -not $SnapshotOldestFallbackFileName) -and -not $NoSnapshot) {
    $qtMain = Join-Path $ProjectRoot 'qt\src\main.cpp'
    if (Test-Path $qtMain) {
        if (-not $SnapshotFileName) {
            $m = Select-String -Path $qtMain -Pattern 'kBundledSnapshotPrimary\[\]\s*=\s*"([^"]+)"' | Select-Object -First 1
            if ($m) { $SnapshotFileName = $m.Matches[0].Groups[1].Value }
        }
        if (-not $SnapshotRecentFallbackFileName) {
            $m = Select-String -Path $qtMain -Pattern 'kBundledSnapshotRecentFallback\[\]\s*=\s*"([^"]+)"' | Select-Object -First 1
            if ($m) { $SnapshotRecentFallbackFileName = $m.Matches[0].Groups[1].Value }
        }
        if (-not $SnapshotFallbackFileName) {
            $m = Select-String -Path $qtMain -Pattern 'kBundledSnapshotFallback\[\]\s*=\s*"([^"]+)"' | Select-Object -First 1
            if ($m) { $SnapshotFallbackFileName = $m.Matches[0].Groups[1].Value }
        }
        if (-not $SnapshotLegacyFallbackFileName) {
            $m = Select-String -Path $qtMain -Pattern 'kBundledSnapshotLegacyFallback\[\]\s*=\s*"([^"]+)"' | Select-Object -First 1
            if ($m) { $SnapshotLegacyFallbackFileName = $m.Matches[0].Groups[1].Value }
        }
        if (-not $SnapshotOldestFallbackFileName) {
            $m = Select-String -Path $qtMain -Pattern 'kBundledSnapshotOldestFallback\[\]\s*=\s*"([^"]+)"' | Select-Object -First 1
            if ($m) { $SnapshotOldestFallbackFileName = $m.Matches[0].Groups[1].Value }
        }
        Write-Host "Bundled snapshot names: primary=$SnapshotFileName fallbacks=H216548,H210111,H206275,H198077,H169068,H167856,H163965,H155650,H153578,$SnapshotRecentFallbackFileName,$SnapshotFallbackFileName,$SnapshotLegacyFallbackFileName,$SnapshotOldestFallbackFileName"
    }
}

function Resolve-BundledSnapshot {
    param(
        [string]$FileName,
        [string]$ExplicitPath,
        [string]$Store,
        [string]$Role
    )
    if ($NoSnapshot -or -not $FileName) { return $null }
    if ($ExplicitPath) {
        if (Test-Path $ExplicitPath) { return (Resolve-Path $ExplicitPath).Path }
        Write-Host "WARN: $Role snapshot path not found ($ExplicitPath)" -ForegroundColor Yellow
        return $null
    }
    if (-not (Test-Path $DistDir)) { New-Item $DistDir -ItemType Directory | Out-Null }
    $cached = Join-Path $DistDir $FileName
    if (Test-Path $cached) { return $cached }
    if ($Store) {
        $url = "$Store/$FileName"
        Write-Host "Downloading $Role AssumeUTXO snapshot from $url..."
        try { Invoke-WebRequest $url -OutFile $cached -ErrorAction Stop; return $cached }
        catch { Write-Host "WARN: $Role snapshot download failed ($_)" -ForegroundColor Yellow; return $null }
    }
    Write-Host "WARN: no source for $Role snapshot $FileName" -ForegroundColor Yellow
    return $null
}

function Resolve-BundledSnapshotManifest {
    param(
        [string]$FileName,
        [string]$SnapshotSourcePath,
        [string]$ExplicitManifestPath,
        [string]$Store,
        [string]$Role
    )
    if ($NoSnapshot -or -not $FileName -or -not $SnapshotSourcePath) { return $null }
    if ($ExplicitManifestPath) {
        if (Test-Path $ExplicitManifestPath) { return (Resolve-Path $ExplicitManifestPath).Path }
        Write-Host "WARN: $Role manifest path not found ($ExplicitManifestPath)" -ForegroundColor Yellow
        return $null
    }

    # Historical assets used both <snapshot>.dat.manifest.json and
    # <snapshot>.manifest.json. Accept either source name, but always stage it
    # beside the installed data as <installed snapshot>.manifest.json.
    $sourceCandidates = @(
        "$SnapshotSourcePath.manifest.json",
        (([IO.Path]::Combine([IO.Path]::GetDirectoryName($SnapshotSourcePath),
            ([IO.Path]::GetFileName($SnapshotSourcePath) -replace '\.dat$', '.manifest.json'))))
    ) | Select-Object -Unique
    foreach ($candidate in $sourceCandidates) {
        if (Test-Path $candidate) { return (Resolve-Path $candidate).Path }
    }

    if ($Store) {
        $assetCandidates = @(
            "$FileName.manifest.json",
            ($FileName -replace '\.dat$', '.manifest.json')
        ) | Select-Object -Unique
        foreach ($asset in $assetCandidates) {
            $cached = Join-Path $DistDir $asset
            if (Test-Path $cached) { return $cached }
            $url = "$Store/$asset"
            try {
                Invoke-WebRequest $url -OutFile $cached -ErrorAction Stop
                return $cached
            } catch {
                if (Test-Path $cached) { Remove-Item $cached -Force }
            }
        }
    }
    Write-Host "WARN: no adjacent manifest found for $Role snapshot $FileName" -ForegroundColor Yellow
    return $null
}

function Assert-SnapshotManifest {
    param(
        [string]$DataPath,
        [string]$ManifestPath,
        [string]$InstalledName,
        [string]$Role
    )
    $manifest = (Get-Content -Raw $ManifestPath | ConvertFrom-Json).snapshot
    if ($manifest.snapshot_file -ne $InstalledName) {
        throw "$Role manifest snapshot_file '$($manifest.snapshot_file)' does not match '$InstalledName'"
    }
    $actualHash = (Get-FileHash -Algorithm SHA256 $DataPath).Hash.ToLowerInvariant()
    if ([string]$manifest.sha256 -ne $actualHash) {
        throw "$Role snapshot sha256 '$actualHash' does not match manifest '$($manifest.sha256)'"
    }
    $actualBytes = (Get-Item $DataPath).Length
    if ([int64]$manifest.bytes -ne $actualBytes) {
        throw "$Role snapshot length '$actualBytes' does not match manifest '$($manifest.bytes)'"
    }
    Write-Host "Verified $Role snapshot manifest: $actualBytes bytes, sha256 $actualHash"
    if ($Role -eq 'primary') {
        $freshnessArgs = @('--age-only')
        if ($env:DINERO_SNAPSHOT_TIP_HEIGHT) {
            $freshnessArgs = @('--tip-height', $env:DINERO_SNAPSHOT_TIP_HEIGHT)
        }
        & python (Join-Path $ProjectRoot 'scripts\ci\check_snapshot_freshness.py') --manifest $ManifestPath @freshnessArgs
        if ($LASTEXITCODE -ne 0) { throw 'Primary desktop snapshot failed freshness admission' }
    }
}

function Resolve-PrimaryPublisherAsset {
    param([string]$SnapshotSourcePath, [string]$AssetName, [string]$Store)
    $adjacent = Join-Path (Split-Path -Parent $SnapshotSourcePath) $AssetName
    if (Test-Path $adjacent) { return (Resolve-Path $adjacent).Path }
    if (-not $Store) { throw "Required publisher provenance missing: $AssetName" }
    if (-not (Test-Path $DistDir)) { New-Item $DistDir -ItemType Directory | Out-Null }
    $cached = Join-Path $DistDir $AssetName
    if (Test-Path $cached) { return $cached }
    $url = "$Store/$AssetName"
    try { Invoke-WebRequest $url -OutFile $cached -ErrorAction Stop }
    catch {
        if (Test-Path $cached) { Remove-Item $cached -Force }
        throw "Required publisher provenance unavailable: $AssetName"
    }
    return $cached
}

Write-Host '----------------------------------------------------------'
Write-Host "Building Dinero installer -- v$Version"
Write-Host '----------------------------------------------------------'

# Sanity checks
$qtExe = Join-Path $QtBuildDir 'dinero-qt.exe'
if (-not (Test-Path $qtExe)) {
    Write-Host "ERROR: dinero-qt.exe not found at $qtExe" -ForegroundColor Red
    Write-Host "Build it first: cmake --build $(Split-Path $QtBuildDir) --config Release --target dinero-qt" -ForegroundColor Yellow
    exit 1
}
$daemonBinaries = 'dinerod','dinero-cli','dinero-miner','dinero-stratum-worker','dinero-gpu-miner','dinero-wallet-cli'
foreach ($b in $daemonBinaries) {
    if (-not (Test-Path (Join-Path $DaemonBuildDir "$b.exe"))) {
        Write-Host "ERROR: $b.exe not found in $DaemonBuildDir" -ForegroundColor Red
        exit 1
    }
}
$BuildRoot = Split-Path $DaemonBuildDir -Parent

# Default the dinero-sv2 release-build dir to the conventional sibling-repo
# layout. The qt UI's discoverSv2MinerPath() checks for these binaries
# adjacent to dinero-qt.exe first (see dinero-qt mainwindow.cpp:494) - so
# dropping them into the stage is all that's needed for the SV2 Pool tab
# to work out-of-the-box on a fresh install.
if (-not $Sv2BuildDir) {
    $Sv2BuildDir = (Join-Path (Split-Path $ProjectRoot -Parent) 'dinero-sv2\target\release')
} elseif (-not [System.IO.Path]::IsPathRooted($Sv2BuildDir)) {
    $Sv2BuildDir = Join-Path $ProjectRoot $Sv2BuildDir
}

$optionalBinaries = @(
    @{ Name = 'dinero-solo-miner';     Path = Join-Path $BuildRoot 'miner\Release\dinero-solo-miner.exe' },
    @{ Name = 'dinero-seeder';         Path = Join-Path $BuildRoot 'seeder\Release\dinero-seeder.exe' },
    @{ Name = 'dinero-sv2-miner';      Path = Join-Path $Sv2BuildDir 'dinero-sv2-miner.exe' },
    @{ Name = 'dinero-sv2-gpu-miner';  Path = Join-Path $Sv2BuildDir 'dinero-sv2-gpu-miner.exe' }
)
$windeployqt = Join-Path $QtBin 'windeployqt.exe'
if (-not (Test-Path $windeployqt)) {
    Write-Host "ERROR: windeployqt.exe not found at $windeployqt (override with -QtBin)" -ForegroundColor Red
    exit 1
}
if (-not (Test-Path $Makensis)) {
    Write-Host "ERROR: makensis.exe not found at $Makensis (override with -Makensis)" -ForegroundColor Red
    exit 1
}

# Stage
if (Test-Path $Stage) {
    Write-Host "Cleaning prior stage..."
    Remove-Item $Stage -Recurse -Force
}
New-Item $Stage -ItemType Directory | Out-Null

Write-Host "Copying dinero-qt + daemon binaries..."
Copy-Item $qtExe (Join-Path $Stage 'dinero-qt.exe')
foreach ($b in $daemonBinaries) {
    Copy-Item (Join-Path $DaemonBuildDir "$b.exe") (Join-Path $Stage "$b.exe")
}
foreach ($entry in $optionalBinaries) {
    $optionalPath = $entry['Path']
    $optionalName = $entry['Name']
    if (Test-Path $optionalPath) {
        Copy-Item $optionalPath (Join-Path $Stage "$optionalName.exe")
        Write-Host "  $optionalName.exe"
    } else {
        Write-Host "  WARNING: optional $optionalName.exe not found at $optionalPath" -ForegroundColor Yellow
    }
}
Copy-Item (Join-Path $ProjectRoot 'LICENSE') (Join-Path $Stage 'LICENSE')
Copy-Item (Join-Path $ProjectRoot 'THIRD_PARTY_NOTICES.txt') $Stage -ErrorAction SilentlyContinue
if (-not $?) { Write-Warning 'third-party notices are missing from this download' }

# The embedded CUDA miner compiles its kernel with NVRTC at runtime. The
# NVIDIA display driver supplies nvcuda.dll, but ordinary driver-only systems
# do not include NVRTC, so ship the redistributable compiler runtime beside
# dinero-qt.exe.
$cudaRuntimeDlls = @(
    Get-ChildItem -LiteralPath $CudaBin -Filter 'nvrtc64_*.dll' -File
    Get-ChildItem -LiteralPath $CudaBin -Filter 'nvrtc-builtins64_*.dll' -File
)
if ($cudaRuntimeDlls.Count -lt 2) {
    throw "CUDA NVRTC runtime DLLs were not found under $CudaBin"
}
foreach ($dll in $cudaRuntimeDlls) {
    Copy-Item $dll.FullName (Join-Path $Stage $dll.Name)
    Write-Host "  $($dll.Name) (embedded CUDA runtime)"
}

# Bundle the dinero-qt window icon. mainwindow.cpp calls
# resolveBundledAssetPath("Dinero-Coin.png") which checks first for an
# adjacent file before any Qt resource fallback, so the icon needs to
# live next to dinero-qt.exe.
$iconSrc = Join-Path $QtRepoDir 'Dinero-Coin.png'
if (Test-Path $iconSrc) {
    Copy-Item $iconSrc (Join-Path $Stage 'Dinero-Coin.png')
    Write-Host '  Dinero-Coin.png (window icon)'
} else {
    Write-Host "  WARNING: $iconSrc not found; window icon will be missing." -ForegroundColor Yellow
}

# User lane is fully static via vendored libcurl+OpenSSL 3.5.7 (Task 4).
# The CURL::libcurl CMake target (cmake/VendoredCurl.cmake) links against
# static .lib files so no libcurl/openssl/zlib DLLs are needed at runtime.
# windeployqt handles Qt DLLs; everything else is Windows system or VC++ runtime.
Write-Host "Copying runtime DLLs from vcpkg (if required)..."
$vcpkgDlls = @()  # user lane is fully static (vendored libcurl+OpenSSL 3.5.7 + zlib-off)
foreach ($d in $vcpkgDlls) {
    $src = Join-Path $VcpkgBin $d
    if (Test-Path $src) {
        Copy-Item $src (Join-Path $Stage $d)
        Write-Host "  $d"
    } else {
        Write-Host "  WARNING: $d not found at $src" -ForegroundColor Yellow
    }
}

# Bundle the Microsoft Visual C++ 2015-2022 x64 Redistributable and let the NSIS
# installer run it (see EnsureVCRedist in dinero-installer.nsi). Qt6Core.dll +
# dinero-qt.exe depend on VCRUNTIME140/MSVCP140; without the redist a clean
# machine fails to launch with a "Qt6Core.dll" error. Reuse the cached copy in
# dist\ (shared with build-server-installer.ps1), else fetch the official one.
# Pinned SHA256 for the VC++ 2015-2022 x64 redistributable. aka.ms/vs/17/release is
# a MOVING permalink; whatever bytes arrive are cached, staged, and run silently and
# elevated on end-user machines (see EnsureVCRedist in dinero-installer.nsi). Pin the
# hash so a rotated/compromised download fails the build loudly instead of shipping.
# Verified 2026-08-17 against the exact permalink (25,635,768 bytes); the same SHA256
# is embedded in Microsoft's CDN download URL path. Keep this in sync with the pin in
# build-server-installer.ps1 — both scripts share the dist\ cache.
$VCRedistSha256 = 'cc0ff0eb1dc3f5188ae6300faef32bf5beeba4bdd6e8e445a9184072096b713b'

$vcRedist = Join-Path $DistDir 'vc_redist.x64.exe'
if (-not (Test-Path $vcRedist)) {
    Write-Host 'Downloading vc_redist.x64.exe...'
    Invoke-WebRequest -UseBasicParsing 'https://aka.ms/vs/17/release/vc_redist.x64.exe' -OutFile $vcRedist
}

# Verify after download AND on cache hit (a poisoned cache is as dangerous as a
# poisoned download); delete + fail loudly on mismatch.
$vcRedistHash = (Get-FileHash -Algorithm SHA256 $vcRedist).Hash.ToLowerInvariant()
if ($vcRedistHash -ne $VCRedistSha256) {
    Remove-Item $vcRedist -Force -ErrorAction SilentlyContinue
    throw ("vc_redist.x64.exe SHA256 mismatch: got '$vcRedistHash', expected '$VCRedistSha256'. " +
           "Microsoft may have updated the redistributable at aka.ms/vs/17/release. " +
           "Verify the new hash from an official Microsoft source and bump the pin in BOTH " +
           "build-installer.ps1 and build-server-installer.ps1 (they share the dist\ cache).")
}
Write-Host "  Verified vc_redist.x64.exe SHA256: $vcRedistHash"
Copy-Item $vcRedist (Join-Path $Stage 'vc_redist.x64.exe')
Write-Host ("  vc_redist.x64.exe ({0:N1} MB)" -f ((Get-Item $vcRedist).Length / 1MB))

Write-Host "Running windeployqt..."
$oldEAP = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
try {
    & $windeployqt --release --no-translations (Join-Path $Stage 'dinero-qt.exe')
} finally {
    $ErrorActionPreference = $oldEAP
}

# Bundle the full-v6 primary and thirteen prior exact lifecycle bases. The old
# files allow interrupted imports to restart after Program Files is replaced.
$snap = Resolve-BundledSnapshot $SnapshotFileName $SnapshotPath $SnapshotStore 'primary'
if ($snap) {
    Copy-Item $snap (Join-Path $Stage $SnapshotFileName)
    Write-Host ("Bundled AssumeUTXO snapshot: {0} ({1:N1} MB)" -f $SnapshotFileName, ((Get-Item $snap).Length / 1MB))
    $manifest = Resolve-BundledSnapshotManifest $SnapshotFileName $snap $SnapshotManifestPath $SnapshotStore 'primary'
    if ($manifest) {
        Assert-SnapshotManifest $snap $manifest $SnapshotFileName 'primary'
        $publisherManifest = Resolve-PrimaryPublisherAsset $snap "$SnapshotFileName.publisher.manifest.json" $SnapshotStore
        $publisherSignature = Resolve-PrimaryPublisherAsset $snap "$SnapshotFileName.publisher.manifest.sig" $SnapshotStore
        & python (Join-Path $ProjectRoot 'packaging\snapshot\check_desktop_primary.py') --payload $snap --manifest $manifest --expected-name $SnapshotFileName --publisher-manifest $publisherManifest --publisher-signature $publisherSignature
        if ($LASTEXITCODE -ne 0) { throw 'Primary desktop snapshot is not the pinned full-v6 input.' }
        Copy-Item $manifest (Join-Path $Stage "$SnapshotFileName.manifest.json")
        Write-Host "Bundled AssumeUTXO primary manifest"
    } else {
        throw 'Primary snapshot has no adjacent manifest; refusing to produce the installer.'
    }
} elseif (-not $NoSnapshot) {
    throw 'Required primary snapshot missing; refusing to produce an installer that silently syncs from genesis.'
}
$v830Name = 'dinero-assumeutxo-216548-v6-full.dat'
$v830Role = 'H216548 fallback'
$v830Snap = Resolve-BundledSnapshot $v830Name '' $SnapshotStore $v830Role
if ($v830Snap) {
    $v830Manifest = Resolve-BundledSnapshotManifest $v830Name $v830Snap '' $SnapshotStore $v830Role
    if (-not $v830Manifest) { throw 'Required H216548 snapshot fallback manifest missing.' }
    Assert-SnapshotManifest $v830Snap $v830Manifest $v830Name $v830Role
    $v830PublisherManifest = Resolve-PrimaryPublisherAsset $v830Snap "$v830Name.publisher.manifest.json" $SnapshotStore
    $v830PublisherSignature = Resolve-PrimaryPublisherAsset $v830Snap "$v830Name.publisher.manifest.sig" $SnapshotStore
    & python (Join-Path $ProjectRoot 'packaging\snapshot\check_desktop_primary.py') --recent-fallback --payload $v830Snap --manifest $v830Manifest --expected-name $v830Name --publisher-manifest $v830PublisherManifest --publisher-signature $v830PublisherSignature
    if ($LASTEXITCODE -ne 0) { throw 'H216548 fallback is not the signed pinned full-v6 input.' }
    Copy-Item $v830Snap (Join-Path $Stage $v830Name)
    Copy-Item $v830Manifest (Join-Path $Stage "$v830Name.manifest.json")
} elseif (-not $NoSnapshot) {
    throw 'Required H216548 exact-lifecycle snapshot fallback missing.'
}
$v8211Name = 'dinero-assumeutxo-210111-v6-full.dat'
$v8211Role = 'H210111 fallback'
$v8211Snap = Resolve-BundledSnapshot $v8211Name '' $SnapshotStore $v8211Role
if ($v8211Snap) {
    $v8211Manifest = Resolve-BundledSnapshotManifest $v8211Name $v8211Snap '' $SnapshotStore $v8211Role
    if (-not $v8211Manifest) { throw 'Required H210111 snapshot fallback manifest missing.' }
    Assert-SnapshotManifest $v8211Snap $v8211Manifest $v8211Name $v8211Role
    $v8211PublisherManifest = Resolve-PrimaryPublisherAsset $v8211Snap "$v8211Name.publisher.manifest.json" $SnapshotStore
    $v8211PublisherSignature = Resolve-PrimaryPublisherAsset $v8211Snap "$v8211Name.publisher.manifest.sig" $SnapshotStore
    & python (Join-Path $ProjectRoot 'packaging\snapshot\check_desktop_primary.py') --recent-fallback --payload $v8211Snap --manifest $v8211Manifest --expected-name $v8211Name --publisher-manifest $v8211PublisherManifest --publisher-signature $v8211PublisherSignature
    if ($LASTEXITCODE -ne 0) { throw 'H210111 fallback is not the signed pinned full-v6 input.' }
    Copy-Item $v8211Snap (Join-Path $Stage $v8211Name)
    Copy-Item $v8211Manifest (Join-Path $Stage "$v8211Name.manifest.json")
} elseif (-not $NoSnapshot) {
    throw 'Required H210111 exact-lifecycle snapshot fallback missing.'
}
$v8210Name = 'dinero-assumeutxo-206275-v6-full.dat'
$v8210Role = 'H206275 fallback'
$v8210Snap = Resolve-BundledSnapshot $v8210Name '' $SnapshotStore $v8210Role
if ($v8210Snap) {
    $v8210Manifest = Resolve-BundledSnapshotManifest $v8210Name $v8210Snap '' $SnapshotStore $v8210Role
    if (-not $v8210Manifest) { throw 'Required H206275 snapshot fallback manifest missing.' }
    Assert-SnapshotManifest $v8210Snap $v8210Manifest $v8210Name $v8210Role
    $v8210PublisherManifest = Resolve-PrimaryPublisherAsset $v8210Snap "$v8210Name.publisher.manifest.json" $SnapshotStore
    $v8210PublisherSignature = Resolve-PrimaryPublisherAsset $v8210Snap "$v8210Name.publisher.manifest.sig" $SnapshotStore
    & python (Join-Path $ProjectRoot 'packaging\snapshot\check_desktop_primary.py') --recent-fallback --payload $v8210Snap --manifest $v8210Manifest --expected-name $v8210Name --publisher-manifest $v8210PublisherManifest --publisher-signature $v8210PublisherSignature
    if ($LASTEXITCODE -ne 0) { throw 'H206275 fallback is not the signed pinned full-v6 input.' }
    Copy-Item $v8210Snap (Join-Path $Stage $v8210Name)
    Copy-Item $v8210Manifest (Join-Path $Stage "$v8210Name.manifest.json")
} elseif (-not $NoSnapshot) {
    throw 'Required H206275 exact-lifecycle snapshot fallback missing.'
}
$v829Name = 'dinero-assumeutxo-198077-v6-full.dat'
$v829Role = 'H198077 fallback'
$v829Snap = Resolve-BundledSnapshot $v829Name '' $SnapshotStore $v829Role
if ($v829Snap) {
    $v829Manifest = Resolve-BundledSnapshotManifest $v829Name $v829Snap '' $SnapshotStore $v829Role
    if (-not $v829Manifest) { throw 'Required H198077 snapshot fallback manifest missing.' }
    Assert-SnapshotManifest $v829Snap $v829Manifest $v829Name $v829Role
    $v829PublisherManifest = Resolve-PrimaryPublisherAsset $v829Snap "$v829Name.publisher.manifest.json" $SnapshotStore
    $v829PublisherSignature = Resolve-PrimaryPublisherAsset $v829Snap "$v829Name.publisher.manifest.sig" $SnapshotStore
    & python (Join-Path $ProjectRoot 'packaging\snapshot\check_desktop_primary.py') --recent-fallback --payload $v829Snap --manifest $v829Manifest --expected-name $v829Name --publisher-manifest $v829PublisherManifest --publisher-signature $v829PublisherSignature
    if ($LASTEXITCODE -ne 0) { throw 'H198077 fallback is not the signed pinned full-v6 input.' }
    Copy-Item $v829Snap (Join-Path $Stage $v829Name)
    Copy-Item $v829Manifest (Join-Path $Stage "$v829Name.manifest.json")
} elseif (-not $NoSnapshot) {
    throw 'Required H198077 exact-lifecycle snapshot fallback missing.'
}
$v828Name = 'dinero-assumeutxo-169068-v6-full.dat'
$v828Role = 'H169068 fallback'
$v828Snap = Resolve-BundledSnapshot $v828Name '' $SnapshotStore $v828Role
if ($v828Snap) {
    $v828Manifest = Resolve-BundledSnapshotManifest $v828Name $v828Snap '' $SnapshotStore $v828Role
    if (-not $v828Manifest) { throw 'Required H169068 snapshot fallback manifest missing.' }
    Assert-SnapshotManifest $v828Snap $v828Manifest $v828Name $v828Role
    $v828PublisherManifest = Resolve-PrimaryPublisherAsset $v828Snap "$v828Name.publisher.manifest.json" $SnapshotStore
    $v828PublisherSignature = Resolve-PrimaryPublisherAsset $v828Snap "$v828Name.publisher.manifest.sig" $SnapshotStore
    & python (Join-Path $ProjectRoot 'packaging\snapshot\check_desktop_primary.py') --recent-fallback --payload $v828Snap --manifest $v828Manifest --expected-name $v828Name --publisher-manifest $v828PublisherManifest --publisher-signature $v828PublisherSignature
    if ($LASTEXITCODE -ne 0) { throw 'H169068 fallback is not the signed pinned full-v6 input.' }
    Copy-Item $v828Snap (Join-Path $Stage $v828Name)
    Copy-Item $v828Manifest (Join-Path $Stage "$v828Name.manifest.json")
} elseif (-not $NoSnapshot) {
    throw 'Required H169068 exact-lifecycle snapshot fallback missing.'
}
$previousReleaseName = 'dinero-assumeutxo-167856-v6-full.dat'
$previousReleaseRole = 'H167856 fallback'
$previousReleaseSnap = Resolve-BundledSnapshot $previousReleaseName '' $SnapshotStore $previousReleaseRole
if ($previousReleaseSnap) {
    $previousReleaseManifest = Resolve-BundledSnapshotManifest $previousReleaseName $previousReleaseSnap '' $SnapshotStore $previousReleaseRole
    if (-not $previousReleaseManifest) { throw 'Required H167856 snapshot fallback manifest missing.' }
    Assert-SnapshotManifest $previousReleaseSnap $previousReleaseManifest $previousReleaseName $previousReleaseRole
    $previousReleasePublisherManifest = Resolve-PrimaryPublisherAsset $previousReleaseSnap "$previousReleaseName.publisher.manifest.json" $SnapshotStore
    $previousReleasePublisherSignature = Resolve-PrimaryPublisherAsset $previousReleaseSnap "$previousReleaseName.publisher.manifest.sig" $SnapshotStore
    & python (Join-Path $ProjectRoot 'packaging\snapshot\check_desktop_primary.py') --recent-fallback --payload $previousReleaseSnap --manifest $previousReleaseManifest --expected-name $previousReleaseName --publisher-manifest $previousReleasePublisherManifest --publisher-signature $previousReleasePublisherSignature
    if ($LASTEXITCODE -ne 0) { throw 'H167856 fallback is not the signed pinned full-v6 input.' }
    Copy-Item $previousReleaseSnap (Join-Path $Stage $previousReleaseName)
    Copy-Item $previousReleaseManifest (Join-Path $Stage "$previousReleaseName.manifest.json")
} elseif (-not $NoSnapshot) {
    throw 'Required H167856 exact-lifecycle snapshot fallback missing.'
}
$immediateName = 'dinero-assumeutxo-163965-v6-full.dat'
$immediateRelease = 'v8.2.5'
$immediateRole = 'H163965 fallback'
$immediateSnap = Resolve-BundledSnapshot $immediateName '' $immediateRelease $immediateRole
if ($immediateSnap) {
    $immediateManifest = Resolve-BundledSnapshotManifest $immediateName $immediateSnap '' $immediateRelease $immediateRole
    if (-not $immediateManifest) { throw 'Required H163965 snapshot fallback manifest missing.' }
    Assert-SnapshotManifest $immediateSnap $immediateManifest $immediateName $immediateRole
    $immediatePublisherManifest = Resolve-PrimaryPublisherAsset $immediateSnap "$immediateName.publisher.manifest.json" $immediateRelease
    $immediatePublisherSignature = Resolve-PrimaryPublisherAsset $immediateSnap "$immediateName.publisher.manifest.sig" $immediateRelease
    & python (Join-Path $ProjectRoot 'packaging\snapshot\check_desktop_primary.py') --recent-fallback --payload $immediateSnap --manifest $immediateManifest --expected-name $immediateName --publisher-manifest $immediatePublisherManifest --publisher-signature $immediatePublisherSignature
    if ($LASTEXITCODE -ne 0) { throw 'H163965 fallback is not the signed pinned full-v6 input.' }
    Copy-Item $immediateSnap (Join-Path $Stage $immediateName)
    Copy-Item $immediateManifest (Join-Path $Stage "$immediateName.manifest.json")
} elseif (-not $NoSnapshot) {
    throw 'Required H163965 exact-lifecycle snapshot fallback missing.'
}
$previousName = 'dinero-assumeutxo-155650-v6-full.dat'
$previousRelease = 'v8.2.4'
$previousRole = 'H155650 fallback'
$previousSnap = Resolve-BundledSnapshot $previousName '' $previousRelease $previousRole
if ($previousSnap) {
    $previousManifest = Resolve-BundledSnapshotManifest $previousName $previousSnap '' $previousRelease $previousRole
    if (-not $previousManifest) { throw 'Required H155650 snapshot fallback manifest missing.' }
    Assert-SnapshotManifest $previousSnap $previousManifest $previousName $previousRole
    $previousPublisherManifest = Resolve-PrimaryPublisherAsset $previousSnap "$previousName.publisher.manifest.json" $previousRelease
    $previousPublisherSignature = Resolve-PrimaryPublisherAsset $previousSnap "$previousName.publisher.manifest.sig" $previousRelease
    & python (Join-Path $ProjectRoot 'packaging\snapshot\check_desktop_primary.py') --recent-fallback --payload $previousSnap --manifest $previousManifest --expected-name $previousName --publisher-manifest $previousPublisherManifest --publisher-signature $previousPublisherSignature
    if ($LASTEXITCODE -ne 0) { throw 'H155650 fallback is not the signed pinned full-v6 input.' }
    Copy-Item $previousSnap (Join-Path $Stage $previousName)
    Copy-Item $previousManifest (Join-Path $Stage "$previousName.manifest.json")
} elseif (-not $NoSnapshot) {
    throw 'Required H155650 exact-lifecycle snapshot fallback missing.'
}
$priorName = 'dinero-assumeutxo-153578-v6-full.dat'
$priorRelease = 'v8.2.3'
$priorRole = 'H153578 fallback'
$priorSnap = Resolve-BundledSnapshot $priorName '' $priorRelease $priorRole
if ($priorSnap) {
    $priorManifest = Resolve-BundledSnapshotManifest $priorName $priorSnap '' $priorRelease $priorRole
    if (-not $priorManifest) { throw 'Required H153578 snapshot fallback manifest missing.' }
    Assert-SnapshotManifest $priorSnap $priorManifest $priorName $priorRole
    $priorPublisherManifest = Resolve-PrimaryPublisherAsset $priorSnap "$priorName.publisher.manifest.json" $priorRelease
    $priorPublisherSignature = Resolve-PrimaryPublisherAsset $priorSnap "$priorName.publisher.manifest.sig" $priorRelease
    & python (Join-Path $ProjectRoot 'packaging\snapshot\check_desktop_primary.py') --recent-fallback --payload $priorSnap --manifest $priorManifest --expected-name $priorName --publisher-manifest $priorPublisherManifest --publisher-signature $priorPublisherSignature
    if ($LASTEXITCODE -ne 0) { throw 'H153578 fallback is not the signed pinned full-v6 input.' }
    Copy-Item $priorSnap (Join-Path $Stage $priorName)
    Copy-Item $priorManifest (Join-Path $Stage "$priorName.manifest.json")
} elseif (-not $NoSnapshot) {
    throw 'Required H153578 exact-lifecycle snapshot fallback missing.'
}
$recentSnap = Resolve-BundledSnapshot $SnapshotRecentFallbackFileName $SnapshotRecentFallbackPath $SnapshotStore 'H153051 fallback'
if ($recentSnap) {
    $recentManifest = Resolve-BundledSnapshotManifest $SnapshotRecentFallbackFileName $recentSnap $SnapshotRecentFallbackManifestPath $SnapshotStore 'H153051 fallback'
    if (-not $recentManifest) { throw 'Required H153051 snapshot fallback manifest missing.' }
    Assert-SnapshotManifest $recentSnap $recentManifest $SnapshotRecentFallbackFileName 'H153051 fallback'
    $recentPublisherManifest = Resolve-PrimaryPublisherAsset $recentSnap "$SnapshotRecentFallbackFileName.publisher.manifest.json" $SnapshotStore
    $recentPublisherSignature = Resolve-PrimaryPublisherAsset $recentSnap "$SnapshotRecentFallbackFileName.publisher.manifest.sig" $SnapshotStore
    & python (Join-Path $ProjectRoot 'packaging\snapshot\check_desktop_primary.py') --recent-fallback --payload $recentSnap --manifest $recentManifest --expected-name $SnapshotRecentFallbackFileName --publisher-manifest $recentPublisherManifest --publisher-signature $recentPublisherSignature
    if ($LASTEXITCODE -ne 0) { throw 'H153051 fallback is not the signed pinned full-v6 input.' }
    Copy-Item $recentSnap (Join-Path $Stage $SnapshotRecentFallbackFileName)
    Copy-Item $recentManifest (Join-Path $Stage "$SnapshotRecentFallbackFileName.manifest.json")
} elseif (-not $NoSnapshot) {
    throw 'Required H153051 exact-lifecycle snapshot fallback missing.'
}
$fallbackSnap = Resolve-BundledSnapshot $SnapshotFallbackFileName $SnapshotFallbackPath $SnapshotStore 'fallback'
if ($fallbackSnap) {
    Copy-Item $fallbackSnap (Join-Path $Stage $SnapshotFallbackFileName)
    Write-Host ("Bundled AssumeUTXO fallback: {0} ({1:N1} MB)" -f $SnapshotFallbackFileName, ((Get-Item $fallbackSnap).Length / 1MB))
    $fallbackManifest = Resolve-BundledSnapshotManifest $SnapshotFallbackFileName $fallbackSnap $SnapshotFallbackManifestPath $SnapshotStore 'fallback'
    if ($fallbackManifest) {
        Assert-SnapshotManifest $fallbackSnap $fallbackManifest $SnapshotFallbackFileName 'fallback'
        Copy-Item $fallbackManifest (Join-Path $Stage "$SnapshotFallbackFileName.manifest.json")
        Write-Host "Bundled AssumeUTXO fallback manifest"
    } else {
        throw 'Fallback snapshot has no adjacent manifest; refusing to produce the installer.'
    }
} elseif (-not $NoSnapshot) {
    throw 'Required exact-lifecycle snapshot fallback missing.'
}
$legacySnap = Resolve-BundledSnapshot $SnapshotLegacyFallbackFileName $SnapshotLegacyFallbackPath $SnapshotStore 'older fallback'
if ($legacySnap) {
    $legacyManifest = Resolve-BundledSnapshotManifest $SnapshotLegacyFallbackFileName $legacySnap $SnapshotLegacyFallbackManifestPath $SnapshotStore 'older fallback'
    if (-not $legacyManifest) { throw 'Required older snapshot fallback manifest missing.' }
    Assert-SnapshotManifest $legacySnap $legacyManifest $SnapshotLegacyFallbackFileName 'older fallback'
    Copy-Item $legacySnap (Join-Path $Stage $SnapshotLegacyFallbackFileName)
    Copy-Item $legacyManifest (Join-Path $Stage "$SnapshotLegacyFallbackFileName.manifest.json")
} elseif (-not $NoSnapshot) {
    throw 'Required older exact-lifecycle snapshot fallback missing.'
}
$oldestSnap = Resolve-BundledSnapshot $SnapshotOldestFallbackFileName $SnapshotOldestFallbackPath $SnapshotStore 'oldest fallback'
if ($oldestSnap) {
    $oldestManifest = Resolve-BundledSnapshotManifest $SnapshotOldestFallbackFileName $oldestSnap $SnapshotOldestFallbackManifestPath $SnapshotStore 'oldest fallback'
    if (-not $oldestManifest) { throw 'Required oldest snapshot fallback manifest missing.' }
    Assert-SnapshotManifest $oldestSnap $oldestManifest $SnapshotOldestFallbackFileName 'oldest fallback'
    Copy-Item $oldestSnap (Join-Path $Stage $SnapshotOldestFallbackFileName)
    Copy-Item $oldestManifest (Join-Path $Stage "$SnapshotOldestFallbackFileName.manifest.json")
} elseif (-not $NoSnapshot) {
    throw 'Required oldest exact-lifecycle snapshot fallback missing.'
}

$totalSize = (Get-ChildItem $Stage -Recurse | Measure-Object Length -Sum).Sum
$fileCount = (Get-ChildItem $Stage -Recurse -File).Count
Write-Host ("Stage: $fileCount files, {0:N2} MB" -f ($totalSize / 1MB))

Write-Host "Running makensis (per-file LZMA compression, takes ~1 min)..."
$numericVersion = if ($Version -match '^(\d+)\.(\d+)\.(\d+)') {
    "$($Matches[1]).$($Matches[2]).$($Matches[3]).0"
} else {
    '0.0.0.0'
}
Push-Location $ScriptDir
try {
    $oldEAP = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & $Makensis "/DVERSION=$Version" "/DVERSION_NUMERIC=$numericVersion" 'dinero-installer.nsi' | Out-Null
    } finally {
        $ErrorActionPreference = $oldEAP
    }
} finally {
    Pop-Location
}

$installerPath = Join-Path $ScriptDir "dist\Dinero-$Version-windows-x86_64-Setup.exe"
if (-not (Test-Path $installerPath)) {
    Write-Host "ERROR: makensis ran but $installerPath not produced." -ForegroundColor Red
    exit 1
}
$installerSize = (Get-Item $installerPath).Length
$installerHash = (Get-FileHash $installerPath -Algorithm SHA256).Hash.ToLower()

Write-Host ''
Write-Host '----------------------------------------------------------'
Write-Host 'Installer ready' -ForegroundColor Green
Write-Host '----------------------------------------------------------'
Write-Host "  Path:   $installerPath"
Write-Host ("  Size:   $installerSize bytes ({0:N2} MB)" -f ($installerSize / 1MB))
Write-Host "  SHA256: $installerHash"

if (-not $SkipOperatorZip) {
    Write-Host ''
    Write-Host 'Producing Windows operator zip...'
    & (Join-Path $ScriptDir 'package-daemon-stack.ps1') `
        -BuildDir $BuildRoot `
        -Version $Version `
        -OutputDir (Join-Path $ScriptDir 'dist')
}
