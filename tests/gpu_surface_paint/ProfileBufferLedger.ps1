# Read a completed profiler trace offline. These are requested GL allocation
# bytes tracked by instrumentation, not driver residency or physical VRAM.
function Get-GpuPaintProfileBufferLedger {
    param([Parameter(Mandatory = $true)][string]$ProfilePath)

    $ledger = [ordered]@{
        status = 'no_buffer_events'
        source_profile = $ProfilePath
        source_sha256 = (Get-FileHash -LiteralPath $ProfilePath -Algorithm SHA256).Hash
        source_bytes = (Get-Item -LiteralPath $ProfilePath).Length
        memory_scope = 'Instrumented GL requested allocation/deletion ledger; excludes uninstrumented resources and driver overhead; not GPU VRAM usage.'
        allocation_requested_count = 0
        delete_requested_count = 0
        tracked_live_samples = 0
        unavailable_samples = 0
        first_tracked_live_bytes = $null
        peak_tracked_live_bytes = $null
        last_tracked_live_bytes = $null
    }
    foreach ($line in [IO.File]::ReadLines($ProfilePath)) {
        if (-not $line.Contains('phase=gpu_paint_buffer_lifetime ')) { continue }
        $result = [regex]::Match($line, '(?:^|\s)result=(allocation_requested|delete_requested)(?:\s|$)')
        $tracked = [regex]::Match($line, '(?:^|\s)tracked_live_bytes=(\d+)(?:\s|$)')
        if (-not $result.Success -or -not $tracked.Success) { continue }
        if ($result.Groups[1].Value -eq 'allocation_requested') {
            ++$ledger.allocation_requested_count
        } else { ++$ledger.delete_requested_count }
        $bytes = [uint64]::Parse($tracked.Groups[1].Value)
        if ($bytes -eq [uint64]::MaxValue) {
            ++$ledger.unavailable_samples
            $ledger.last_tracked_live_bytes = $null
            continue
        }
        if ($ledger.tracked_live_samples -eq 0) { $ledger.first_tracked_live_bytes = $bytes }
        ++$ledger.tracked_live_samples
        if ($null -eq $ledger.peak_tracked_live_bytes -or $bytes -gt $ledger.peak_tracked_live_bytes) {
            $ledger.peak_tracked_live_bytes = $bytes
        }
        $ledger.last_tracked_live_bytes = $bytes
    }
    if ($ledger.tracked_live_samples -gt 0) {
        $ledger.status = if ($ledger.unavailable_samples) { 'partial' } else { 'available' }
    } elseif ($ledger.unavailable_samples) { $ledger.status = 'unavailable' }
    return [pscustomobject]$ledger
}
