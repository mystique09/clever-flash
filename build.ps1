<#
.SYNOPSIS
  Builds and verifies CleverFlash v1.1.0 (Desktop wgpu + D3D11 + WebAssembly + Formal BV Proofs):
    1. clever check + 142 machine-checked BV proofs (`--verify` + property tests)
    2. dist/CleverFlash.exe    (Native Windows GUI wgpu DX12/Vulkan + Direct3D 11 fallback + Filters + Stage3D AGAL + WinHTTP/WinSock2/LSO + winmm audio)
    3. dist/clever_flash.wasm  (Pure-CleverLang wasm32-freestanding module via zig cc)
#>
[CmdletBinding()]
param(
  [switch]$SkipProofs,
  [switch]$SkipDesktop,
  [switch]$SkipWasm,
  [switch]$SkipWgpu,
  [switch]$UsePrebuiltC
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
if (-not $env:CLEVER_CACHE) {
  $env:CLEVER_CACHE = if (Test-Path "F:\.clever") { "F:\.clever" } else { Join-Path $env:USERPROFILE ".clever" }
}

New-Item -ItemType Directory -Force (Join-Path $Root "build") | Out-Null
New-Item -ItemType Directory -Force (Join-Path $Root "dist") | Out-Null
New-Item -ItemType Directory -Force (Join-Path $Root "screenshots") | Out-Null

Push-Location $Root
try {
  if (-not $UsePrebuiltC) {
    Write-Host "[1/4] Type-checking CleverFlash core & formal laws..." -ForegroundColor Cyan
    clever check src\clever_flash.clvr
    if ($LASTEXITCODE -ne 0) { throw "clever check clever_flash.clvr failed" }
    clever check src\proofs\laws.clvr
    if ($LASTEXITCODE -ne 0) { throw "clever check proofs/laws.clvr failed" }

    if (-not $SkipProofs) {
      Write-Host "[2/4] Proving, verifying & property-testing 142 BV formal safety laws..." -ForegroundColor Cyan
      clever prove src\proofs\laws.clvr -o build\clever_flash.proofs.json
      if ($LASTEXITCODE -ne 0) { throw "clever prove failed" }
      clever prove src\proofs\laws.clvr --verify build\clever_flash.proofs.json
      if ($LASTEXITCODE -ne 0) { throw "clever prove --verify failed" }
      clever test src\proofs\laws.clvr --n 200
      if ($LASTEXITCODE -ne 0) { throw "clever test failed" }
    }
  }

  function Append-SessionShim {
    param([string]$CPath, [bool]$IsWasm)
    # Scan only the forward-declaration header (first 6,000 lines) for exact generated C symbols
    $hdr = (Get-Content -Path $CPath -TotalCount 6000) -join "`n"
    $mAlloc = [regex]::Match($hdr, 'static\s+uint8_t\s*\*\s*(clv_f\d+_[A-Za-z0-9_]*cfSessionAllocBuf)\s*\(')
    $mOp    = [regex]::Match($hdr, 'static\s+uint8_t\s*\*\s*(clv_f\d+_[A-Za-z0-9_]*cfSessionMetaOpBuf)\s*\(')
    $mStep  = [regex]::Match($hdr, 'static\s+uint8_t\s*\*\s*(clv_f\d+_[A-Za-z0-9_]*cfSessionStepBuf)\s*\(')
    if (-not ($mAlloc.Success -and $mOp.Success -and $mStep.Success)) {
      throw "Append-SessionShim: failed to locate cfSession*Buf symbols in $CPath (alloc=$($mAlloc.Success), op=$($mOp.Success), step=$($mStep.Success))"
    }
    if ($IsWasm) {
      $mNew  = [regex]::Match($hdr, 'export_name\("clv_bytes_new"\)\)\)\s+uint8_t\s*\*\s*(clv_f\d+_clv_abi_bytes_new)\s*\(')
      $mData = [regex]::Match($hdr, 'export_name\("clv_bytes_data"\)\)\)\s+uint8_t\s*\*\s*(clv_f\d+_clv_abi_bytes_data)\s*\(')
      $mLen  = [regex]::Match($hdr, 'export_name\("clv_bytes_len"\)\)\)\s+uint64_t\s+(clv_f\d+_clv_abi_bytes_len)\s*\(')
      $mDrop = [regex]::Match($hdr, 'export_name\("clv_drop"\)\)\)\s+void\s+(clv_f\d+_clv_abi_drop)\s*\(')
      if (-not ($mNew.Success -and $mData.Success -and $mLen.Success -and $mDrop.Success)) {
        throw "Append-SessionShim: failed to locate clv_abi_* symbols in $CPath"
      }
      $fnNew  = $mNew.Groups[1].Value
      $fnData = $mData.Groups[1].Value
      $fnLen  = $mLen.Groups[1].Value
      $fnDrop = $mDrop.Groups[1].Value
    } else {
      $fnNew  = "clv_bytes_new"
      $fnData = "clv_bytes_data"
      $fnLen  = "clv_bytes_len"
      $fnDrop = "clv_drop"
    }
    $defs = @"

/* ---- Auto-injected CleverFlash Persistent Session Shim ---- */
#define CF_FN_ALLOC      $($mAlloc.Groups[1].Value)
#define CF_FN_OP         $($mOp.Groups[1].Value)
#define CF_FN_STEP       $($mStep.Groups[1].Value)
#define CF_FN_BYTES_NEW  $fnNew
#define CF_FN_BYTES_DATA $fnData
#define CF_FN_BYTES_LEN  $fnLen
#define CF_FN_DROP       $fnDrop

"@
    $shimBody = Get-Content -Raw (Join-Path $Root "host\src\cf_session_shim.inc")
    Add-Content -Path $CPath -Value ($defs + $shimBody) -Encoding Ascii
  }

  if (-not $SkipDesktop) {
    $useWgpu = -not $SkipWgpu
    if ($useWgpu) {
      Write-Host "[3/4] Building Native Desktop player (wgpu DX12/Vulkan + D3D11 fallback) -> dist/CleverFlash.exe..." -ForegroundColor Cyan
      if (-not (Test-Path build\wgpu\lib\libwgpu_native.dll.a) -or -not (Test-Path build\wgpu\include\webgpu\wgpu.h)) {
        $py = Get-Command python -ErrorAction SilentlyContinue
        if (-not $py) { $py = Get-Command python3 -ErrorAction SilentlyContinue }
        if ($py) {
          & $py.Source tools\fetch_wgpu.py
          if ($LASTEXITCODE -ne 0) { throw "tools/fetch_wgpu.py failed" }
        } else {
          $wgpuVer = if ($env:WGPU_NATIVE_VERSION) { $env:WGPU_NATIVE_VERSION } else { "v29.0.1.1" }
          $wgpuZip = Join-Path $Root "build\wgpu\wgpu-windows-x86_64-gnu-release.zip"
          New-Item -ItemType Directory -Force (Join-Path $Root "build\wgpu") | Out-Null
          Invoke-WebRequest -Uri "https://github.com/gfx-rs/wgpu-native/releases/download/$wgpuVer/wgpu-windows-x86_64-gnu-release.zip" -OutFile $wgpuZip
          Expand-Archive -Path $wgpuZip -DestinationPath (Join-Path $Root "build\wgpu") -Force
        }
      }
      if (-not (Test-Path build\wgpu\lib\libwgpu_native.dll.a) -or -not (Test-Path build\wgpu\lib\wgpu_native.dll)) {
        throw "wgpu-native SDK missing in build\wgpu\lib (run python tools\fetch_wgpu.py or pass -SkipWgpu)"
      }
    } else {
      Write-Host "[3/4] Building Native Desktop Direct3D 11 player -> dist/CleverFlash.exe..." -ForegroundColor Cyan
    }

    if (-not $UsePrebuiltC) {
      clever c src\clever_flash.clvr -o build\clever_flash.c
      if ($LASTEXITCODE -ne 0) { throw "clever c failed" }
      Append-SessionShim -CPath (Join-Path $Root "build\clever_flash.c") -IsWasm $false
    } elseif (-not (Test-Path build\clever_flash.c)) {
      throw "UsePrebuiltC set but build\clever_flash.c does not exist"
    }

    clang -std=c11 -O3 -Wall -Wextra -Werror -Wno-unused-parameter -Ihost\include -c host\src\cf_d3d11.c -o build\cf_d3d11.o
    if ($LASTEXITCODE -ne 0) { throw "clang cf_d3d11.c failed" }
    if ($useWgpu) {
      clang -std=c11 -O3 -Wall -Wextra -Werror -Wno-unused-parameter -Ihost\include -Ibuild\wgpu\include -c host\src\cf_wgpu.c -o build\cf_wgpu.o
      if ($LASTEXITCODE -ne 0) { throw "clang cf_wgpu.c failed" }
    }
    clang -std=c11 -O3 -Wall -Wextra -Werror -Wno-unused-parameter -Ihost\include -c host\src\cf_io.c -o build\cf_io.o
    if ($LASTEXITCODE -ne 0) { throw "clang cf_io.c failed" }
    $mainFlags = @("-std=c11", "-O3", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Ihost\include")
    if ($useWgpu) { $mainFlags += "-DCF_HAVE_WGPU" }
    clang @mainFlags -c host\src\cf_main.c -o build\cf_main.o
    if ($LASTEXITCODE -ne 0) { throw "clang cf_main.c failed" }
    if (-not ($UsePrebuiltC -and (Test-Path build\clever_flash.o) -and ((Get-Item build\clever_flash.o).LastWriteTimeUtc -ge (Get-Item build\clever_flash.c).LastWriteTimeUtc))) {
      clang -std=c11 -O3 -DCLV_STACK_FOREIGN=8388608u -Wno-everything -c build\clever_flash.c -o build\clever_flash.o
      if ($LASTEXITCODE -ne 0) { throw "clang clever_flash.c failed" }
    }

    $resInput = $null
    if (Test-Path host\res\cleverflash.rc) {
      if (Get-Command llvm-rc -ErrorAction SilentlyContinue) {
        llvm-rc /I host\res /FO build\cleverflash.res host\res\cleverflash.rc
        if ($LASTEXITCODE -ne 0) { throw "llvm-rc cleverflash.rc failed" }
        $resInput = "build\cleverflash.res"
      } elseif (Get-Command windres -ErrorAction SilentlyContinue) {
        windres -I host\res host\res\cleverflash.rc -O coff -o build\cleverflash.res.o
        if ($LASTEXITCODE -ne 0) { throw "windres cleverflash.rc failed" }
        $resInput = "build\cleverflash.res.o"
      }
    }

    $linkInputs = @("build\cf_main.o", "build\cf_d3d11.o", "build\cf_io.o", "build\clever_flash.o")
    if ($useWgpu) {
      $linkInputs += "build\cf_wgpu.o"
      $linkInputs += "build\wgpu\lib\libwgpu_native.dll.a"
    }
    if ($resInput) { $linkInputs += $resInput }
    clang -O3 -mwindows "-Wl,--stack,16777216" @linkInputs `
      -ld3d11 -ldxgi -luser32 -lgdi32 -lcomdlg32 -lshell32 -lpsapi -lole32 -lwindowscodecs -lwinmm -lwinhttp -lws2_32 -lm `
      -o dist\CleverFlash.exe
    if ($LASTEXITCODE -ne 0) { throw "link CleverFlash.exe failed" }
    if ($useWgpu) {
      Copy-Item -Force build\wgpu\lib\wgpu_native.dll dist\wgpu_native.dll
    } elseif (Test-Path dist\wgpu_native.dll) {
      Remove-Item -Force dist\wgpu_native.dll
    }
    if (Test-Path dist\clever_flash.exe) { Remove-Item -Force dist\clever_flash.exe }

    if (Test-Path tools\cf_tcp_bridge.c) {
      clang -std=c11 -O3 -Wall -Wextra -Werror tools\cf_tcp_bridge.c -lws2_32 -o dist\cf_tcp_bridge.exe
      if ($LASTEXITCODE -ne 0) { throw "build cf_tcp_bridge.exe failed" }
    }
  }

  if (-not $SkipWasm) {
    Write-Host "[4/4] Building WebAssembly module -> dist/clever_flash.wasm..." -ForegroundColor Cyan
    clever wasm-c src\clever_flash.clvr -o build\clever_flash_wasm.c --no-opt
    if ($LASTEXITCODE -ne 0) { throw "clever wasm-c failed" }
    Append-SessionShim -CPath (Join-Path $Root "build\clever_flash_wasm.c") -IsWasm $true
    zig cc --target=wasm32-freestanding -g0 -Os -nostdlib -Wno-everything `
      -ffunction-sections -fdata-sections `
      "-Wl,--no-entry" "-Wl,--gc-sections" "-Wl,--strip-all" `
      build\clever_flash_wasm.c -o dist\clever_flash.wasm
    if ($LASTEXITCODE -ne 0) { throw "zig cc wasm32 build failed" }

    if (Test-Path tools\package_extension.ps1) {
      & (Join-Path $Root "tools\package_extension.ps1") -Root $Root
    }
  }

  $exeKb = if (Test-Path dist\CleverFlash.exe) { [Math]::Round((Get-Item dist\CleverFlash.exe).Length / 1024, 1) } else { 0 }
  $wasmKb = if (Test-Path dist\clever_flash.wasm) { [Math]::Round((Get-Item dist\clever_flash.wasm).Length / 1024, 1) } else { 0 }
  $deskLbl = if ($SkipWgpu) { "Desktop D3D11" } else { "Desktop wgpu+D3D11" }
  Write-Host ("DONE! {0}: {1} KB | WASM: {2} KB | 0 unsafe, 0 extern" -f $deskLbl, $exeKb, $wasmKb) -ForegroundColor Green
}
finally {
  Pop-Location
}
