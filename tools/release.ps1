#requires -Version 7.0
param([Parameter(Mandatory)][string]$Destination, [string]$Build = 'firmware/build-release')
$ErrorActionPreference = 'Stop'
$expectedVersion = '1.0.1'
$destinationRoot = (Resolve-Path -LiteralPath $Destination).Path
Push-Location (Split-Path -Parent $PSScriptRoot)
try {
    if (!(Test-Path -LiteralPath (Join-Path $Build 'CMakeCache.txt'))) {
        throw "Firmware build directory is not configured: $Build. Configure it with CMake first."
    }
    cmake --build $Build -j 8
    if ($LASTEXITCODE) { throw 'Firmware build failed' }
    foreach ($test in 'config_store','wifi_join','watchdog','rx_pool') {
        & "./tools/firmware/$test.ps1" -Build (Resolve-Path -LiteralPath $Build)
    }
    & ./tools/firmware/link_tx.ps1
    & ./tools/firmware/in_sync.ps1 -Build (Resolve-Path -LiteralPath $Build)
    cmd /d /c 'tools\client\build.cmd && tools\client\test.cmd'
    if ($LASTEXITCODE) { throw 'Client build or tests failed' }
    $exe = Get-Item client/dist/PicoWisp-win-x64/PicoWisp.exe
    $info = $exe.VersionInfo
    $version = $info.ProductVersion
    if ($version -ne $expectedVersion -or $info.FileVersion -ne $expectedVersion) {
        throw "Client version must be $expectedVersion (ProductVersion '$version', FileVersion '$($info.FileVersion)')"
    }
    $appConfig = Get-Content firmware/src/app_config.h -Raw -Encoding utf8
    if ($appConfig -notmatch '(?m)^#define APP_VERSION\s+"(\d+\.\d+\.\d+)"') { throw 'Missing firmware version' }
    $firmware = $Matches[1]
    if ($firmware -ne $expectedVersion) { throw "Firmware version must be $expectedVersion (found '$firmware')" }
    if ($version -ne $firmware) { throw 'Client and firmware versions do not match' }
    $dir = Join-Path $destinationRoot "PicoWisp-$version"
    if ((Test-Path $dir) -or (Test-Path "$dir.zip")) { throw 'Release already exists' }
    & ./tools/client/ui_test.ps1 -Exe $exe.FullName
    [void](New-Item $dir -ItemType Directory)
    Copy-Item -LiteralPath @($exe.FullName, 'LICENSE', 'PRIVACY.md', 'THIRD_PARTY_NOTICES.md') -Destination $dir
    Copy-Item -LiteralPath 'licenses' -Destination $dir -Recurse
    $uf2Name = "PicoWisp-$firmware.uf2"
    Copy-Item "$Build/picowisp.uf2" (Join-Path $dir $uf2Name)
    foreach ($name in 'LICENSE','NOTICE') {
        Copy-Item "client/native/third_party/webview2/$name.txt" "$dir/WebView2-$name.txt"
    }
    @"
PicoWisp $version - Windows x64 client with Pico 2 W firmware $firmware

Exit any older client from the tray first. Extract the whole archive, then run PicoWisp.exe.
This archive includes the matching firmware image $uf2Name. If the Pico already runs firmware $firmware, do not flash it again.

First install or recovery:
1. Unplug the Pico, then hold BOOTSEL while connecting it to USB.
2. Confirm that the RP2350 drive appears, copy $uf2Name to it, and wait for the Pico to restart and reconnect.

When upgrading from an older protocol, use the client matching the installed firmware for these steps:
1. Connect the Pico over USB and open the matching client's PicoWisp menu in the top-right corner of the main window or in the tray.
2. Choose "Enter BOOTSEL mode..." and confirm. The current connection closes while the Pico restarts.
3. Copy $uf2Name to the RP2350 drive and wait for the Pico to restart.

Firmware settings and backups from older releases are not migrated. Reconfigure the Pico after flashing.
On Home, click Scan, choose a Wi-Fi network and enter its password. For a saved network you may leave the password blank to reuse the key stored on the Pico. Wi-Fi credentials are stored in plain text on the Pico; use Erase this slot before handing the device to someone else.
The built-in browser uses its own loopback proxy through the Pico. Other applications can use the local HTTP proxy, which defaults to 127.0.0.1:7890. Stop the proxy before changing its listen address or port in Settings > Proxy.
Concurrent uploads, especially while downloading, can be slow and may exceed common client timeouts. Reduce concurrency or raise the client timeout.
Configuration is saved to %LOCALAPPDATA%\PicoWisp\config.ini by default. For portable mode, place an empty config.ini beside PicoWisp.exe before the first launch. Closing the main window leaves PicoWisp in the tray; use the tray menu to exit.
Privacy, local data retention and third-party notices are in PRIVACY.md and THIRD_PARTY_NOTICES.md; license texts are under licenses/.
"@ | Set-Content "$dir/Usage.txt" -Encoding utf8
    $files = @(Get-ChildItem -LiteralPath $dir -Recurse -File)
    $files | ForEach-Object {
        "$((Get-FileHash -LiteralPath $_.FullName).Hash)  $($_.FullName.Substring($dir.Length + 1).Replace('\', '/'))"
    } | Set-Content "$dir/SHA256SUMS.txt" -Encoding utf8
    $files += Get-Item "$dir/SHA256SUMS.txt"
    [IO.Compression.ZipFile]::CreateFromDirectory($dir, "$dir.zip", [IO.Compression.CompressionLevel]::Optimal, $false)
    $zip = [IO.Compression.ZipFile]::OpenRead("$dir.zip")
    try {
        $entries = @($zip.Entries | Where-Object Name)
        if ($entries.Count -ne $files.Count) { throw 'Unexpected archive entries' }
        foreach ($file in $files) {
            $relative = $file.FullName.Substring($dir.Length + 1).Replace('\', '/')
            $entry = $entries | Where-Object { $_.FullName.Replace('\', '/') -eq $relative }
            if (!$entry) { throw "Missing archive entry: $relative" }
            $stream = $entry.Open()
            try {
                if ((Get-FileHash -InputStream $stream).Hash -ne (Get-FileHash -LiteralPath $file.FullName).Hash) { throw "Mismatch: $relative" }
            } finally { $stream.Dispose() }
        }
    } finally { $zip.Dispose() }
    Get-FileHash "$dir.zip"
} finally { Pop-Location }
