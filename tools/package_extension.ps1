<#
.SYNOPSIS
  Package the CleverFlash MV3 Chrome Extension on Windows without Python.
  Writes POSIX forward-slash ('/') ZIP entry paths required by Chromium's
  extension unpacker (PowerShell 5.1 Compress-Archive writes '\', which
  causes Chrome to fail loading 'icons/icon16.png').
#>
[CmdletBinding()]
param(
  [string]$Root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path,
  [string]$Wasm = "dist\clever_flash.wasm",
  [string]$OutDir = "build\extension",
  [string]$OutZip = "dist\CleverFlash-chrome-extension.zip"
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

$extSrc   = Join-Path $Root "extension"
$wasmPath = if ([System.IO.Path]::IsPathRooted($Wasm))   { $Wasm }   else { Join-Path $Root $Wasm }
$outDirP  = if ([System.IO.Path]::IsPathRooted($OutDir)) { $OutDir } else { Join-Path $Root $OutDir }
$outZipP  = if ([System.IO.Path]::IsPathRooted($OutZip)) { $OutZip } else { Join-Path $Root $OutZip }

$required = @(
  (Join-Path $extSrc "manifest.json"),
  (Join-Path $extSrc "background.js"),
  (Join-Path $extSrc "plugin_polyfill.js"),
  (Join-Path $extSrc "content.js"),
  (Join-Path $extSrc "popup.html"),
  (Join-Path $extSrc "popup.js"),
  (Join-Path $extSrc "player.html"),
  (Join-Path $extSrc "player.mjs"),
  (Join-Path $extSrc "icons\icon16.png"),
  (Join-Path $extSrc "icons\icon32.png"),
  (Join-Path $extSrc "icons\icon48.png"),
  (Join-Path $extSrc "icons\icon128.png"),
  (Join-Path $Root "web\app.mjs"),
  (Join-Path $Root "web\webgl2_renderer.mjs"),
  (Join-Path $Root "web\webgpu_renderer.mjs"),
  $wasmPath
)

$missing = @($required | Where-Object { -not (Test-Path $_ -PathType Leaf) })
if ($missing.Count -gt 0) {
  throw ("Missing required files for Chrome extension packaging:`n  - " + ($missing -join "`n  - "))
}

if (Test-Path $outDirP) { Remove-Item -Recurse -Force $outDirP }
New-Item -ItemType Directory -Force (Join-Path $outDirP "icons") | Out-Null

foreach ($name in @("manifest.json", "background.js", "plugin_polyfill.js", "content.js", "popup.html", "popup.js", "player.html", "player.mjs")) {
  Copy-Item -Force (Join-Path $extSrc $name) (Join-Path $outDirP $name)
}
foreach ($icon in Get-ChildItem -Path (Join-Path $extSrc "icons") -Filter "*.png") {
  Copy-Item -Force $icon.FullName (Join-Path $outDirP ("icons\" + $icon.Name))
}
Copy-Item -Force (Join-Path $Root "web\app.mjs") (Join-Path $outDirP "app.mjs")
Copy-Item -Force (Join-Path $Root "web\webgl2_renderer.mjs") (Join-Path $outDirP "webgl2_renderer.mjs")
Copy-Item -Force (Join-Path $Root "web\webgpu_renderer.mjs") (Join-Path $outDirP "webgpu_renderer.mjs")
Copy-Item -Force $wasmPath (Join-Path $outDirP "clever_flash.wasm")

New-Item -ItemType Directory -Force (Split-Path -Parent $outZipP) | Out-Null
if (Test-Path $outZipP) { Remove-Item -Force $outZipP }

$outDirFull = (Resolve-Path $outDirP).Path.TrimEnd('\', '/') + '\'
$zip = [System.IO.Compression.ZipFile]::Open($outZipP, [System.IO.Compression.ZipArchiveMode]::Create)
try {
  $files = Get-ChildItem -Path $outDirP -Recurse -File | Sort-Object FullName
  foreach ($f in $files) {
    $rel = $f.FullName.Substring($outDirFull.Length).Replace('\', '/')
    [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
      $zip,
      $f.FullName,
      $rel,
      [System.IO.Compression.CompressionLevel]::Optimal
    ) | Out-Null
  }
}
finally {
  $zip.Dispose()
}

$sizeKb = [Math]::Round((Get-Item $outZipP).Length / 1024.0, 1)
Write-Host ("Packaged Chrome extension -> {0} ({1} KB) & {2}" -f $outZipP, $sizeKb, $outDirP) -ForegroundColor Green
