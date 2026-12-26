#requires -Version 7.0
[CmdletBinding(DefaultParameterSetName='Bulk')]
param([Parameter(Mandatory)][uri]$Endpoint,
      [ValidateRange(1,65535)][int]$ProxyPort = 7890,
      [Parameter(ParameterSetName="Probe",Mandatory)][ValidateRange(1,120)][int]$Probes,
      [Parameter(ParameterSetName="Bulk")][switch]$Download,
      [Parameter(ParameterSetName="Bulk")][switch]$Duplex,
      [Parameter(ParameterSetName="Bulk")][ValidateRange(1,8)][int]$Flows = 1,
      [Parameter(ParameterSetName="Bulk")][ValidateRange(1,16)][int]$MiB = 8,
      [Parameter(ParameterSetName="Bulk")][ValidateRange(1,900)][int]$TimeoutSeconds = 90)
$ErrorActionPreference = 'Stop'
if (!$Endpoint.IsAbsoluteUri -or $Endpoint.Scheme -ne 'http' -or $Endpoint.UserInfo) {
    throw 'Specify an HTTP test endpoint without credentials.'
}
$handler = [Net.Http.HttpClientHandler]::new()
$handler.Proxy = [Net.WebProxy]::new("http://127.0.0.1:$ProxyPort", $false)
$handler.AllowAutoRedirect = $false
$handler.UseCookies = $false
$client = [Net.Http.HttpClient]::new($handler)
$client.Timeout = [timespan]::FromSeconds($TimeoutSeconds)
function Confirm-Upload($response, $size) {
    $reply = $response.Content.ReadAsStringAsync().GetAwaiter().GetResult().Trim()
    if ([int]$response.StatusCode -ne 200 -or ($reply | ConvertFrom-Json).length -ne $size) {
        throw "Unexpected upload reply (HTTP $([int]$response.StatusCode)); discarding run."
    }
}
$body = [byte[]]::new($(if ($Probes) { 1024 } else { $MiB * 1MB }))
$content = @()
$responses = @()
try {
    if ($Probes) {
        $client.Timeout = [timespan]::FromSeconds(3)
        $client.DefaultRequestHeaders.ConnectionClose = $true
        $samples = @()
        $maxMs = -1
        $timeouts = 0
        $transportErrors = 0
        $clock = [Diagnostics.Stopwatch]::StartNew()
        foreach ($i in 1..$Probes) {
            $item = [Net.Http.ByteArrayContent]::new($body)
            $content += $item
            $start = $clock.Elapsed.TotalMilliseconds
            try {
                $response = $client.PostAsync($Endpoint, $item).GetAwaiter().GetResult()
                $ms = $clock.Elapsed.TotalMilliseconds - $start
                if ($ms -gt $maxMs) {
                    $maxMs = $ms
                    $maxProbe = $i
                    $maxEnd = [Environment]::TickCount64
                }
                $responses += $response
                Confirm-Upload $response $body.Length
                $samples += [math]::Round($ms, 2)
            } catch [OperationCanceledException] {
                ++$timeouts
            } catch [Net.Http.HttpRequestException] {
                ++$transportErrors
            }
            if ($i -lt $Probes) { Start-Sleep -Milliseconds 250 }
        }
        if (!$samples.Count) { throw "All latency probes failed: $timeouts timeouts, $transportErrors transport errors." }
        $sorted = @($samples | Sort-Object)
        [pscustomobject]@{
            Probes=$Probes; Failed=$Probes-$samples.Count; Seconds=[math]::Round($clock.Elapsed.TotalSeconds,3)
            Timeouts=$timeouts; TransportErrors=$transportErrors
            P50Ms=$sorted[[math]::Ceiling($samples.Count*0.50)-1]
            P95Ms=$sorted[[math]::Ceiling($samples.Count*0.95)-1]
            MaxMs=$sorted[-1]; MaxProbe=$maxProbe; MaxEndPcMs=$maxEnd
            SamplesMs=$samples -join ', '
        }
        return
    }
    if ($Duplex -and ($Download -or $Endpoint.AbsolutePath -ne '/' -or $Endpoint.Query)) {
        throw 'For -Duplex specify the test peer root without -Download.'
    }
    $down = if ($Download -or $Duplex) { $Flows } else { 0 }
    $up = if ($Download) { 0 } else { $Flows }
    if ($down) { $client.MaxResponseContentBufferSize = $body.Length }
    $get = $post = $Endpoint
    if ($Duplex) {
        $get = [uri]::new($Endpoint, "/download?count=$MiB")
        $post = [uri]::new($Endpoint, '/upload')
    }
    for ($i=0; $i -lt $up; ++$i) { $content += [Net.Http.ByteArrayContent]::new($body) }
    $pending = [Collections.Generic.List[Threading.Tasks.Task]]::new()
    $finished = [double[]]::new($down+$up)
    $clock = [Diagnostics.Stopwatch]::StartNew()
    for ($i=0; $i -lt $down; ++$i) { $pending.Add($client.GetAsync($get)) }
    foreach ($item in $content) { $pending.Add($client.PostAsync($post, $item)) }
    # Keep request order for validation, but time completion order.
    $requests = $pending.ToArray()
    while ($pending.Count) {
        $index = [Threading.Tasks.Task]::WaitAny($pending.ToArray())
        $elapsed = $clock.Elapsed.TotalSeconds
        $task = $pending[$index]
        $slot = [array]::IndexOf($requests, $task)
        $flow = if ($slot -lt $down) { "download #$($slot+1)" } else { "upload #$($slot-$down+1)" }
        $finished[$slot] = $elapsed
        $pending.RemoveAt($index)
        try { $responses += $task.GetAwaiter().GetResult() }
        catch { throw "$flow failed after $([math]::Round($elapsed,2)) s; $($responses.Count)/$($requests.Length) responses received, run discarded. $($_.Exception.Message)" }
        Write-Verbose "$flow response after $([math]::Round($elapsed,2)) s: HTTP $([int]$responses[-1].StatusCode)"
    }
    $times = @($finished | Sort-Object)
    for ($i=0; $i -lt $requests.Length; ++$i) {
        $response = $requests[$i].Result
        if ($i -ge $down) { Confirm-Upload $response $body.Length; continue }
        $data = $response.Content.ReadAsByteArrayAsync().GetAwaiter().GetResult()
        if ([int]$response.StatusCode -ne 200 -or ![Linq.Enumerable]::SequenceEqual($data,$body)) {
            throw 'Expected a complete zero-filled download; discarding run.'
        }
    }
    [pscustomobject]@{
        Flows=$down+$up; DownFlows=$down; UpFlows=$up; BytesPerFlow=$body.Length
        Seconds=[math]::Round($elapsed,3)
        KiBps=[math]::Round(($down+$up)*$body.Length/1024/$elapsed,2)
        CompletionMs=($finished | ForEach-Object { [math]::Round($_*1000) }) -join ', '
        SpreadMs=[math]::Round(($times[-1]-$times[0])*1000)
        LastGapMs=if ($times.Count -gt 1) { [math]::Round(($times[-1]-$times[-2])*1000) } else { 0 }
    }
} finally {
    $client.Dispose()
    foreach ($item in $content + $responses) { $item.Dispose() }
}
