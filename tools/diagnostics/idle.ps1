#requires -Version 7.0
param([Parameter(Mandatory)][uri]$Endpoint,
      [ValidateRange(1,65535)][int]$ProxyPort = 7890,
      [ValidateRange(1,16)][int]$Idle = 8,
      [ValidateRange(10,60)][int]$Seconds = 22)
$ErrorActionPreference = 'Stop'
if (!$Endpoint.IsAbsoluteUri -or $Endpoint.Scheme -ne 'http' -or $Endpoint.UserInfo -or $Endpoint.Port -lt 1) {
    throw 'Specify an HTTP download endpoint without credentials.'
}
$target = "$($Endpoint.IdnHost):$($Endpoint.Port)"
$request = [Text.Encoding]::ASCII.GetBytes("CONNECT $target HTTP/1.1`r`nHost: $target`r`n`r`n")
$tunnels = @()
try {
    foreach ($i in 1..$Idle) {
        $tcp = [Net.Sockets.TcpClient]::new()
        $tunnels += $tcp
        $tcp.Connect('127.0.0.1', $ProxyPort)
        $stream = $tcp.GetStream()
        $stream.ReadTimeout = 10000
        $stream.Write($request, 0, $request.Length)
        $reader = [IO.StreamReader]::new($stream, [Text.Encoding]::ASCII, $false, 1024, $true)
        try {
            $status = $reader.ReadLine()
            if ($status -notmatch '^HTTP/1\.[01] 200( |$)') { throw "Tunnel $i failed: $status" }
            do {
                $line = $reader.ReadLine()
                if ($null -eq $line) { throw "Tunnel $i closed during handshake." }
            } while ($line.Length)
        } finally { $reader.Dispose() }
    }
    # A quiet CONNECT should have neither payload nor EOF ready for reading.
    foreach ($tcp in $tunnels) {
        if ($tcp.Client.Poll(0, [Net.Sockets.SelectMode]::SelectRead)) { throw 'Tunnel not idle before download.' }
    }
    $start = [Environment]::TickCount64
    $result = & curl.exe -q -s -o NUL --max-time $Seconds -x "http://127.0.0.1:$ProxyPort" --noproxy never.invalid -w '%{http_code} %{size_download} %{time_total}' -- $Endpoint.AbsoluteUri
    $exitCode = $LASTEXITCODE
    $end = [Environment]::TickCount64
    foreach ($tcp in $tunnels) {
        if ($tcp.Client.Poll(0, [Net.Sockets.SelectMode]::SelectRead)) { throw 'Tunnel closed or received data during download; discard run.' }
    }
    $code, $bytes, $elapsed = $result -split ' '
    if ($exitCode -notin 0,28 -or $code -ne '200' -or [long]$bytes -le 0 -or [double]$elapsed -lt $Seconds - 0.1) {
        throw "Incomplete timed download: curl=$exitCode, result=$result"
    }
    [pscustomobject]@{ Idle=$Idle; StartPcMs=$start; EndPcMs=$end; Bytes=[long]$bytes; Seconds=[double]$elapsed;
        KiBps=[math]::Round([long]$bytes/1024/[double]$elapsed,2) }
} finally {
    foreach ($tcp in $tunnels) { $tcp.Dispose() }
}
