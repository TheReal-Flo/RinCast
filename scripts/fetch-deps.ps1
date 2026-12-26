<#
  Downloads the build-time dependencies that are not vendored in third_party/:

    -Wdk  the Windows Driver Kit and Windows SDK NuGet packages (for the audio driver)
    -Xr   what RinCast XR and the Oculus bridge build against: Meta's Oculus PC SDK
          headers, Microsoft GameInput, Microsoft Detours, the Khronos OpenXR SDK
          (for its loader) and RiftLift (its Oculus bridge). Meta's and Microsoft's
          licenses don't allow them in this repository; the others are only pinned here.

  With neither switch, both sets are fetched.

      powershell -ExecutionPolicy Bypass -File scripts\fetch-deps.ps1 [-Wdk] [-Xr] [-Dest <folder>]

  Everything else (Monocypher, Opus, OpenXR/OpenVR headers, NVENC/AMF headers,
  WebView2, stb, nlohmann/json, fonts) is vendored in third_party/. Android
  builds need Android Studio (or the SDK + NDK 27.3.13750724 + CMake 3.22.1).
#>
[CmdletBinding()]
param([string]$Dest, [switch]$Wdk, [switch]$Xr)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'  # Invoke-WebRequest is many times slower with its progress bar
if (-not $Wdk -and -not $Xr) { $Wdk = $true; $Xr = $true }
# Not as the parameter's default: $PSScriptRoot can be empty there (seen on GitHub's runners).
if (-not $Dest) { $Dest = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) '..\deps' }
$wdkVersion = '10.0.28000.2526'
$sdkVersion = '10.0.28000.1721'

New-Item -ItemType Directory -Force $Dest | Out-Null
$Dest = (Resolve-Path $Dest).Path
if ($Wdk) {
    $nuget = Join-Path $Dest 'nuget.exe'
    if (-not (Test-Path $nuget)) {
        Write-Host 'Downloading nuget.exe'
        Invoke-WebRequest 'https://dist.nuget.org/win-x86-commandline/latest/nuget.exe' -OutFile $nuget
    }
    $packages = Join-Path $Dest 'packages'
    foreach ($p in @(
            @{ Id = 'Microsoft.Windows.WDK.x64'; Version = $wdkVersion },
            @{ Id = 'Microsoft.Windows.SDK.CPP'; Version = $sdkVersion },
            @{ Id = 'Microsoft.Windows.SDK.CPP.x64'; Version = $sdkVersion })) {
        if (-not (Test-Path (Join-Path $packages "$($p.Id).$($p.Version)"))) {
            Write-Host "Fetching $($p.Id) $($p.Version)"
            & $nuget install $p.Id -Version $p.Version -OutputDirectory $packages -NonInteractive | Out-Null
        }
    }
    Write-Host "Dependencies are in $packages"
    Write-Host "WDK_ROOT = $(Join-Path $packages "Microsoft.Windows.WDK.x64.$wdkVersion\c")"
}

if ($Xr) {
    function Assert-Hash($file, $sha256) {
        $actual = (Get-FileHash $file -Algorithm SHA256).Hash
        if ($actual -ne $sha256) { throw "$file has SHA-256 $actual, expected $sha256." }
    }
    # Extracts the zip entries under one of $prefixes into $to, keeping their paths.
    function Expand-Entries($zip, $to, [string[]]$prefixes) {
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        $archive = [System.IO.Compression.ZipFile]::OpenRead($zip)
        try {
            foreach ($entry in $archive.Entries) {
                $name = $entry.FullName.Replace('\', '/')
                if ($name.EndsWith('/') -or -not ($prefixes | Where-Object { $name.StartsWith($_) })) { continue }
                $target = Join-Path $to $name
                New-Item -ItemType Directory -Force (Split-Path $target -Parent) | Out-Null
                [System.IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $target, $true)
            }
        } finally { $archive.Dispose() }
    }
    # A repository at one fixed commit, without its history, with the named submodules.
    function Get-Commit($name, $url, $commit, [string[]]$submodules) {
        $dir = Join-Path $Dest $name
        $missing = $submodules | Where-Object { -not (Get-ChildItem (Join-Path $dir $_) -ErrorAction SilentlyContinue) }
        if ((Test-Path "$dir\.git") -and ((& git -C $dir rev-parse HEAD) -eq $commit) -and -not $missing) { return }
        Write-Host "Fetching $name $($commit.Substring(0, 10))"
        New-Item -ItemType Directory -Force $dir | Out-Null
        if (-not (Test-Path "$dir\.git")) { & git -C $dir init -q; & git -C $dir remote add origin $url }
        & git -C $dir fetch -q --depth 1 origin $commit
        if ($LASTEXITCODE -ne 0) { throw "Fetching $url at $commit failed." }
        & git -C $dir -c advice.detachedHead=false checkout -q -f FETCH_HEAD
        if ($LASTEXITCODE -ne 0) { throw "Checking out $name failed." }
        if ($submodules) {
            & git -C $dir submodule update -q --init --depth 1 @submodules
            if ($LASTEXITCODE -ne 0) { throw "Fetching the submodules of $name failed." }
        }
    }

    # Meta's Oculus PC SDK 1.64 (the last one): the LibOVR headers and its loader shim.
    $ovr = Join-Path $Dest 'oculus-sdk'
    if (-not (Test-Path "$ovr\LibOVR\Shim\OVR_CAPIShim.c")) {
        Write-Host 'Fetching the Oculus PC SDK 1.64 (97 MB)'
        $zip = Join-Path $Dest 'oculus-sdk.zip'
        Invoke-WebRequest 'https://securecdn.oculus.com/binaries/download/?id=4377593722298679' -OutFile $zip
        Assert-Hash $zip '3C8AEB66C822AF731A8D1F1CB1CF97AB706100BF0BD003EF126F4BB9812906B3'
        Expand-Entries $zip $ovr @('LibOVR/Include/', 'LibOVR/Shim/', 'LICENSE.txt', 'THIRD_PARTY_NOTICES.txt')
        Remove-Item $zip -Force
    }

    # Microsoft GameInput: headers and the import library.
    $gameInputVersion = '2.2.26100.6114'
    $gameInput = Join-Path $Dest 'gameinput'
    if (-not (Test-Path "$gameInput\native\lib\x64\GameInput.lib")) {
        Write-Host "Fetching Microsoft.GameInput $gameInputVersion"
        $zip = Join-Path $Dest 'gameinput.zip'
        Invoke-WebRequest "https://api.nuget.org/v3-flatcontainer/microsoft.gameinput/$gameInputVersion/microsoft.gameinput.$gameInputVersion.nupkg" -OutFile $zip
        Assert-Hash $zip 'FC9D66B05D0B85FAFF4378C784883FE3C3B32E9DC5B1E6CA4B39622C2585F8A0'
        Expand-Entries $zip $gameInput @('native/include/', 'native/lib/x64/GameInput.lib', 'LICENSE.txt')
        Remove-Item $zip -Force
    }

    Get-Commit 'detours' 'https://github.com/microsoft/Detours.git' 'e4bfd6b03e50de46b47abfbd1e46b384f0c5f833'
    Get-Commit 'openxr-sdk' 'https://github.com/KhronosGroup/OpenXR-SDK.git' '8899a91c17ce9618f565f42408b47db1d6e9ccc7'
    Get-Commit 'riftlift' 'https://github.com/Villagers654/RiftLift.git' '1220280df5a91970690b3048d7fadfbff2732f76' `
        @('runtime/Externals/microprofile', 'runtime/Externals/Vulkan')
    Write-Host "RinCast XR dependencies are in $Dest"
}
