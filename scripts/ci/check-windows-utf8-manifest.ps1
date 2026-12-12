# Fails unless every named .exe under BuildDir embeds a manifest that sets
# UTF-8 as its code page (cmake/dinero_utf8.manifest). Needs mt.exe on PATH
# (an MSVC developer shell).
param(
  [Parameter(Mandatory = $true)][string]$BuildDir,
  [Parameter(Mandatory = $true)][string[]]$Names
)
$bad = 0
foreach ($name in $Names) {
  # A build can leave the same program in more than one output folder;
  # every copy must carry the setting.
  $found = @(Get-ChildItem -Path $BuildDir -Recurse -Filter $name)
  if ($found.Count -eq 0) { Write-Host "::error::no $name under $BuildDir"; $bad++; continue }
  foreach ($exe in $found) {
    $out = Join-Path $env:RUNNER_TEMP "$name.manifest"
    Remove-Item -Force -ErrorAction SilentlyContinue $out
    & mt.exe -nologo "-inputresource:$($exe.FullName);#1" "-out:$out"
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $out)) { Write-Host "::error::$($exe.FullName) has no embedded manifest"; $bad++; continue }
    $text = Get-Content -Raw $out
    # mt.exe may write the merged setting with a namespace prefix.
    if ($text -notmatch '<(\w+:)?activeCodePage[^>]*>\s*UTF-8\s*</(\w+:)?activeCodePage>') {
      Write-Host "::error::$($exe.FullName) manifest does not set the UTF-8 code page"
      Write-Host $text
      $bad++
    } else {
      Write-Host "$($exe.FullName) sets the UTF-8 code page"
    }
  }
}
if ($bad) { exit 1 }
Write-Host "UTF8_MANIFEST_OK $($Names -join ' ')"
