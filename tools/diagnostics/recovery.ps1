#requires -Version 7.0
# Physical disconnect check. A dry run verifies only the initial Wi-Fi and listener.
param([Parameter(Mandatory)][ValidatePattern('^COM[0-9]+$')][string]$Port,
      [string]$Exe = "$PSScriptRoot/../../client/native/bin/PicoWisp.exe",
      [switch]$DryRun)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/../client/ui_helpers.ps1"
if (Get-Process PicoWisp -ErrorAction SilentlyContinue) { throw 'Exit PicoWisp before testing.' }
$device = @(Get-PnpDevice -Class Ports -PresentOnly | Where-Object {
    $_.FriendlyName -match "\($Port\)$" -and $_.InstanceId -like 'USB\VID_CAFE&PID_*' -and $_.Status -eq 'OK'
})
if ($device.Count -ne 1) { throw 'Expected one matching USB device.' }
function Wait-For($label, [scriptblock]$condition, $seconds = 60) {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    do {
        if ($app.HasExited) { throw 'Test client exited early.' }
        if (& $condition) { return }
        Start-Sleep -Milliseconds 250
    } while ($timer.Elapsed.TotalSeconds -lt $seconds)
    throw "Timed out: $label"
}
function Listening {
    return [bool](Get-NetTCPConnection -State Listen -LocalAddress 127.0.0.1 -LocalPort $proxyPort -OwningProcess $app.Id -ErrorAction SilentlyContinue)
}
function Present {
    return [bool](Get-CimInstance Win32_PnPEntity -Filter "PNPClass='Ports' AND Present=TRUE" -ErrorAction Stop | Where-Object DeviceID -eq $device[0].InstanceId)
}
$socket = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback,0)
$socket.Start()
$proxyPort = $socket.LocalEndpoint.Port
$socket.Stop()
$folder = Join-Path ([IO.Path]::GetTempPath()) ('PicoWisp-recovery-' + [guid]::NewGuid().ToString('N'))
[void](New-Item -ItemType Directory -Path $folder)
$copy = Join-Path $folder 'PicoWisp.exe'
Copy-Item -LiteralPath $Exe -Destination $copy
@"
[Application]
Preferred=$Port
AutoUsb=1
RetryUsb=1
Restore=1
AutoProxy=0
CloseToTray=0
[Proxy]
Address=127.0.0.1
Port=$proxyPort
"@ | Set-Content "$folder/config.ini" -Encoding unicode
$app = Start-Process -FilePath $copy -WorkingDirectory $folder -WindowStyle Hidden -PassThru
$main = 0
try {
    $main = Window 'PicoWispNativeWindow'
    [void]$app.WaitForInputIdle(5000)
    Wait-For 'Wi-Fi ready' { [PicoUi]::IsWindowEnabled([PicoUi]::GetDlgItem($main,118)) }
    # Start once, not on every connection: only Restore can reopen the listener.
    [void][PicoUi]::Send($main,0x111,118,0)
    Wait-For 'initial proxy' { Listening } 10
    if (!(Present)) { throw 'Device no longer available.' }
    if ($DryRun) { 'Dry run passed: connected, loopback proxy listening. No unplug tested.'; return }
    Write-Host 'Unplug the Pico USB cable, then reconnect it only after the next prompt.'
    Wait-For 'USB removal and listener shutdown' { !(Present) -and !(Listening) } 180
    Write-Host 'The device is gone and the proxy has stopped. Reconnect the same Pico now.'
    Wait-For 'same device returned' { Present } 180
    $clock = [Diagnostics.Stopwatch]::StartNew()
    Wait-For 'automatic proxy recovery' { Listening } 90
    $elapsed = $clock.ElapsedMilliseconds
    Start-Sleep -Seconds 5
    if (!(Present) -or !(Listening)) { throw 'Recovery did not persist.' }
    [pscustomobject]@{ DeviceReturned=$true; ProxyRestored=$true; ObservedRecoveryMs=$elapsed }
} finally {
    if ($main -and !$app.HasExited) { [void][PicoUi]::PostMessageW($main,0x10,0,0) }
    if (!$app.WaitForExit(10000)) { throw "Test client still running: $($app.Id)" }
    Remove-Item -LiteralPath $copy,"$folder/config.ini"
    [IO.Directory]::Delete($folder)
}
