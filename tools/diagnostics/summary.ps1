param([Parameter(Mandatory)][string]$Path, [ValidateRange(1,128)][int]$Flows = 6,
      [switch]$Upload, [switch]$AnySlots, [switch]$IncludeEdges, [switch]$AllIntervals,
      [ValidateRange(0,10000)][int]$RunNumber = 0)
if ($AnySlots -and $PSBoundParameters.ContainsKey('Flows')) { throw 'Use -AnySlots for network traffic without -Flows.' }
$bytes = if ($Upload) { 'up_B' } else { 'pc_B' }
$slots = if ($Upload) { 'up_slots' } else { 'flows' }
$ErrorActionPreference = 'Stop'
$rows = @(Import-Csv -LiteralPath $Path -Encoding utf8)
if ($AllIntervals) {
    if ($PSBoundParameters.ContainsKey('Flows') -or $RunNumber -or $AnySlots -or $IncludeEdges) {
        throw 'AllIntervals covers the entire network report without flow or edge filters.'
    }
    if (!$rows.Count) { throw 'Empty report.' }
    $data = $rows
} else {
    # Use the longest uninterrupted run; drop both boundary samples to exclude start/stop.
    $best = @(); $run = @(); $last = 0; $number = 0
    foreach ($r in $rows) {
        $empty = [long]$r.$bytes -le 0 -or (!$Upload -and [long]$r.out_B -le 0)
        if ((!$AnySlots -and [int]$r.$slots -ne $Flows) -or $empty) { $run = @(); continue }
        if ([long]$r.end_ms - [long]$r.span_ms -ne $last) { $run = @() }
        $run += $r
        if ($run.Count -eq 5) { ++$number }
        if ($run.Count -ge 5 -and (!$RunNumber -or $number -eq $RunNumber) -and $run.Count -gt $best.Count) {
            $best = $run
        }
        $last = [long]$r.end_ms
    }
    if ($best.Count -lt 5) { throw 'Need 5 consecutive matching samples at requested flow count.' }
    $data = if ($IncludeEdges) { $best } else { $best[1..($best.Count-2)] }
}
function Total($name) { ($data | Measure-Object -Property $name -Sum).Sum }
$ms = Total span_ms
$loops = Total loops
$rxCalls = Total rx_calls
if (!$loops -or !$ms) { throw 'Invalid interval or loop count.' }
$summary = [ordered]@{
    Flows=if ($AllIntervals) { 'All' } elseif ($AnySlots) { 'Any' } else { $Flows }
    Samples=$data.Count; Seconds=$ms/1000
    FirstPcMs=$data[0].pc_ms; LastPcMs=$data[-1].pc_ms
    Bytes=Total $bytes
    Direction=if ($Upload) { 'Upload' } else { 'Download' }
    KiBps=[math]::Round((Total $bytes)*1000/1024/$ms,2)
    CdcPendingPct=[math]::Round((Total cdc_pending)*100/$loops,2)
    BlockedPct=[math]::Round((Total queue_block)*100/$loops,2)
    MaxLoopUs=($data | Measure-Object max_loop_us -Maximum).Maximum
    RxRetry=Total rx_retry
    QueuePeakBytes=($data | Measure-Object queue_peak_B -Maximum).Maximum
    RingsPeak=($data | Measure-Object rings_peak -Maximum).Maximum
    LowWindowPct=if ($rxCalls) { [math]::Round((Total low_wnd)*100/$rxCalls,2) }
}
if ($AnySlots) {
    $range = $data | Measure-Object -Property $slots -Minimum -Maximum
    $summary.MinActive = $range.Minimum
    $summary.MaxActive = $range.Maximum
    $summary.BelowPeakSamples = @($data | Where-Object { [int]$_.$slots -lt $range.Maximum }).Count
}
# Compare stability at CSV interval resolution, independently of the weighted run rate.
$rates = @($data | ForEach-Object {
    if ([long]$_.span_ms -le 0) { throw 'Invalid sample duration.' }
    [double]$_.$bytes * 1000 / 1024 / [long]$_.span_ms
})
$sorted = @($rates | Sort-Object)
$middle = [int][math]::Floor($rates.Count/2)
$summary.MinKiBps = [math]::Round($sorted[0],2)
$summary.MinEndPcMs = $data[[array]::IndexOf($rates,$sorted[0])].pc_ms
$summary.MedianKiBps = [math]::Round(($sorted[$middle]+$sorted[$rates.Count-1-$middle])/2,2)
$summary.MaxKiBps = [math]::Round($sorted[-1],2)
# Each interval retains only its slowest tunnel. Keep phase values paired with that tunnel.
$timed = @($data | Where-Object { [long]$_.slow_end_ms -gt 0 })
if ($timed.Count) {
    $slow = $timed | Sort-Object { [long]$_.slow_open_us + [long]$_.slow_first_us } -Descending | Select-Object -First 1
    $summary.FirstFrames = Total first_n
    if (![string]::IsNullOrEmpty($data[0].syn_timed_n)) {
        $summary.SynTimed = Total syn_timed_n
        $summary.SynRetried = Total syn_retried_n
        $summary.SynRetries = Total syn_retries
        $summary.SynCoveragePct = [math]::Round(100*$summary.SynTimed/$summary.FirstFrames,2)
        if ($summary.SynTimed) { $summary.SynRetriedPct = [math]::Round(100*$summary.SynRetried/$summary.SynTimed,3) }
    }
    $summary.TimedIntervals = $timed.Count
    $summary.SynTimedIntervals = @($timed | Where-Object { ![string]::IsNullOrEmpty($_.slow_syn_us) }).Count
    $summary.SynRetryIntervals = @($timed | Where-Object { [int]$_.slow_syn_retries -gt 0 }).Count
    foreach ($name in 'slow_end_ms','slow_open_us','slow_first_us','slow_syn_us','slow_notify_us','slow_dequeue_us','slow_ahead_B','slow_syn_retries') {
        if (![string]::IsNullOrEmpty($slow.$name)) { $summary[$name] = [long]$slow.$name }
    }
}
if (!$Upload) {
    # Data frames only: 8 bytes of framing and one stream ID. Not a USB trace.
    $wireBytes = (Total out_B) + 9 * (Total frames)
    $summary.DataPacketEquivPerMs = [math]::Round($wireBytes / 64 / $ms,4)
    if ($wireBytes) { $summary.PayloadPct = [math]::Round(100 * (Total out_B) / $wireBytes,3) }
}
if ($Upload) {
    $summary.ConcurrentDownKiBps = [math]::Round((Total pc_B)*1000/1024/$ms,2)
    $summary.CombinedKiBps = [math]::Round(((Total pc_B)+(Total up_B))*1000/1024/$ms,2)
    $summary.WriteFailures = Total write_fail
    $summary.CreditExhaustions = Total no_credit
    $summary.CreditWaits = Total credit_n
    foreach ($part in 'credit','wire','write') {
        $count = Total "${part}_n"
        if (!$count) { continue }
        $us = 0L
        foreach ($r in $data) { $us += [long]$r."${part}_n" * [long]$r."${part}_avg_us" }
        $summary[$part+'AvgUs'] = [math]::Round($us/$count,1)
        $summary[$part+'MaxUs'] = ($data | Measure-Object "${part}_max_us" -Maximum).Maximum
        if ($part -eq 'write') {
            $summary.Writes = $count
            $summary.BytesPerWrite = [math]::Round((Total up_B)/$count,1)
            $summary.AvgWritesInFlight = [math]::Round($us/($ms*1000),3)
        }
    }
}
[pscustomobject]$summary
