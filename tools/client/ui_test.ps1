#requires -Version 7.0
# Run against an isolated portable copy. Never send test messages to a user instance.
param([string]$Exe = "$PSScriptRoot/../../client/native/bin/PicoWisp.exe")
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/ui_helpers.ps1"
function Key($window, $code) { [void][PicoUi]::Send($window,0x100,$code,0) }
function OpenList($box) {
    Key $box 0x73
    return Window 'PicoWispCommandMenu'
}
function Expect($condition,$label) { if (!$condition) { throw $label } }
$connectionsTitle = 'Connection details', [regex]::Unescape('\u8fde\u63a5\u8be6\u60c5')
$activeLabel = 'Active', [regex]::Unescape('\u6d3b\u52a8')
$closedLabel = 'Closed', [regex]::Unescape('\u5df2\u5173\u95ed')
$folder = Join-Path ([IO.Path]::GetTempPath()) ('PicoWisp-check-' + [guid]::NewGuid().ToString('N'))
[void](New-Item -ItemType Directory -Path $folder)
$copy = Join-Path $folder 'PicoWisp.exe'
Copy-Item -LiteralPath $Exe -Destination $copy
foreach ($mode in 1,2) {
    $lang = $mode - 1
    "[Application]`r`nAutoUsb=0`r`nRetryUsb=0`r`nAutoProxy=0`r`nCloseToTray=0`r`nTheme=$mode`r`nLanguage=$lang" | Set-Content "$folder/config.ini" -Encoding unicode
    $app = Start-Process -FilePath $copy -WorkingDirectory $folder -WindowStyle Hidden -PassThru
    $main = 0
    try {
        [void]$app.WaitForInputIdle(5000)
        $main = Window 'PicoWispNativeWindow'
        if ([Environment]::OSVersion.Version.Build -ge 15063) {
            $context = [PicoUi]::GetWindowDpiAwarenessContext($main)
            Expect ([PicoUi]::AreDpiAwarenessContextsEqual($context, [IntPtr](-4))) 'Expected PerMonitorV2'
        }
        [void][PicoUi]::ShowWindowAsync($main,5)
        Start-Sleep -Milliseconds 150
        $ports = [PicoUi]::GetDlgItem($main,104)
        foreach ($i in 1..20) { [PicoUi]::Text($ports,0x143,"Test $i") }
        [void][PicoUi]::Send($ports,0x201,1,0)
        $popup = Window 'PicoWispCommandMenu'
        Key $popup 0x23
        Key $popup 0x21
        Key $popup 0x22
        Key $popup 13
        Expect ([PicoUi]::Send($ports,0x147,0,0) -eq ([PicoUi]::Send($ports,0x146,0,0)-1)) 'Long list navigation failed'
        $popup = OpenList $ports
        $rect = [int[]]::new(4)
        Expect ([PicoUi]::GetClientRect($popup,$rect)) 'No dropdown bounds'
        $x = $rect[2] - 4
        $bottom = $rect[3] - 2
        [void][PicoUi]::Send($popup,0x201,1,($x + (($bottom - 16) -shl 16)))
        [void][PicoUi]::Send($popup,0x200,1,($x + (2 -shl 16)))
        [void][PicoUi]::Send($popup,0x202,0,($x + (2 -shl 16)))
        $point = 16 + (20 -shl 16)
        [void][PicoUi]::Send($popup,0x201,1,$point)
        [void][PicoUi]::Send($popup,0x202,0,$point)
        Expect ([PicoUi]::Send($ports,0x147,0,0) -eq 0) 'Dragging and clicking the first row failed'
        $popup = OpenList $ports
        [void][PicoUi]::Send($popup,0x20a,(-120 -shl 16),0)
        Key $popup 0x28
        Key $popup 13
        Expect ([PicoUi]::Send($ports,0x147,0,0) -eq 3) 'Down after scrolling skipped the visible page'
        $log = [PicoUi]::GetDlgItem($main,124)
        [PicoUi]::Text($log,12,((1..120) -join "`r`n"))
        [void][PicoUi]::Send($log,0xb6,0,-200)
        [void][PicoUi]::Send($log,0x20a,(-120 -shl 16),0)
        Expect ([PicoUi]::Send($log,0xce,0,0) -gt 0) 'Mouse wheel did not scroll the log'
        [void][PicoUi]::Send($main,0x111,102,0)
        $box = [PicoUi]::GetDlgItem($main,300)
        Expect ([PicoUi]::IsWindowVisible($box)) 'Missing settings selector'
        $initial = [PicoUi]::Send($box,0x147,0,0)
        $popup = OpenList $box
        Key $popup 0x23
        Key $popup 0x1b
        Expect ([PicoUi]::Send($box,0x147,0,0) -eq $initial) 'Escape changed selection'
        $popup = OpenList $box
        Key $popup 0x23
        Key $popup 13
        Expect ([PicoUi]::Send($box,0x147,0,0) -eq 6) 'End + Enter did not select Pico'
        Expect ([PicoUi]::IsWindowVisible([PicoUi]::GetDlgItem($main,290))) 'Pico backup button missing'
        $popup = OpenList $box
        Key $popup 0x24
        Key $popup 13
        Expect ([PicoUi]::Send($box,0x147,0,0) -eq 0) 'Home did not return to General'
        [void][PicoUi]::Send($main,0x8006,40004,0)
        $about = Window 'PicoWispInfoWindow'
        $github = [PicoUi]::GetDlgItem($about,502)
        $notices = [PicoUi]::GetDlgItem($about,503)
        Expect ($github -and $notices -and [PicoUi]::IsWindowVisible($github) -and [PicoUi]::IsWindowVisible($notices)) 'About links missing'
        [void][PicoUi]::Send($about,0x10,0,0)
        [void][PicoUi]::Send($main,0x111,103,0)
        $popup = Window 'PicoWispCommandMenu'
        Key $popup 0x24
        Key $popup 0x28
        Key $popup 13
        Start-Sleep -Milliseconds 100
        $connections = Window 'PicoWispConnectionsWindow'
        Expect ($connections -ne 0) 'Connection details window missing'
        Expect ([PicoUi]::Caption($connections) -eq $connectionsTitle[$lang]) 'Connection details title mismatch'
        Expect ([PicoUi]::GetParent($connections) -eq [IntPtr]::Zero) 'Connection details should be an unowned window'
        Expect (([PicoUi]::GetWindowLongW($connections,-16) -band 0xCF0000) -eq 0xCF0000) 'Connection details should use a native resizable frame'
        [void][PicoUi]::ShowWindowAsync($main,6)
        Start-Sleep -Milliseconds 100
        Expect ([PicoUi]::IsWindowVisible($connections)) 'Connection details should remain visible when the main window is minimized'
        [void][PicoUi]::ShowWindowAsync($main,9)
        Start-Sleep -Milliseconds 100
        $activeTab = [PicoUi]::GetDlgItem($connections,391)
        $closedTab = [PicoUi]::GetDlgItem($connections,392)
        Expect ([PicoUi]::IsWindowVisible($activeTab) -and [PicoUi]::IsWindowVisible($closedTab)) 'Connection tabs missing'
        Expect (([PicoUi]::Caption($activeTab) -eq $activeLabel[$lang]) -and ([PicoUi]::Caption($closedTab) -eq $closedLabel[$lang])) 'Connection tab labels mismatch'
        [void][PicoUi]::Send($closedTab,0xF5,0,0)
        [void][PicoUi]::Send($activeTab,0xF5,0,0)
        [void][PicoUi]::Send($connections,0x10,0,0)
        [void][PicoUi]::Send($main,0x111,103,0)
        $popup = Window 'PicoWispCommandMenu'
        Key $popup 0x24
        Key $popup 0x28
        Key $popup 0x28
        Key $popup 13
        for ($i = 0; $i -lt 50 -and ([PicoUi]::GetWindowLongW($main,-20) -band 0x88) -ne 0x88; ++$i) {
            Start-Sleep -Milliseconds 50
        }
        Expect (([PicoUi]::GetWindowLongW($main,-20) -band 0x88) -eq 0x88) 'Mini is not a topmost tool window'
        [void][PicoUi]::Send($main,0x203,1,0)
        Expect (([PicoUi]::GetWindowLongW($main,-20) -band 0x88) -eq 0) 'Double click did not restore normal style'
        Expect ([PicoUi]::IsWindowVisible($box)) 'Settings page not restored'
        "Theme ${mode}: long list, log wheel, dropdown, cancellation, page change, connection tabs, mini and double-click passed."
    } finally {
        if ($main -and !$app.HasExited) { [void][PicoUi]::Send($main,0x10,0,0) }
        if (!$app.WaitForExit(5000)) { throw "Test instance still running: $($app.Id)" }
    }
}
Remove-Item -LiteralPath $copy, "$folder/config.ini"
[IO.Directory]::Delete($folder)
