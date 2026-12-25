param(
    [Parameter(Mandatory = $true)][string]$Before,
    [string]$After = 'src/AID5.1/bin/Release/AID5.1.exe',
    [switch]$IncludeMaterials,
    [string]$Output = "build/lab3-$(Get-Date -Format yyyyMMdd-HHmmss)"
)

$ErrorActionPreference = 'Stop'
Set-Location (Resolve-Path (Join-Path $PSScriptRoot '../../../..')).Path
$engines = @{ before = (Resolve-Path $Before).Path; after = (Resolve-Path $After).Path }
if ($engines.before -eq $engines.after) { throw 'Use two different Release builds' }
$out = (New-Item -ItemType Directory -Path $Output).FullName
$common = @('--entities', '4000', '--workers', '4', '--stream-workers', '2',
    '--no-vsync', '--warmup-frames', '2400', '--measure-frames', '1800', '--load-frame', '1000000')

function Percentile([double[]]$Sorted, [double]$Fraction) {
    $pos = ($Sorted.Length - 1) * $Fraction
    $i = [int][Math]::Floor($pos)
    $j = [int][Math]::Ceiling($pos)
    return [Math]::Round($Sorted[$i] + ($pos - $i) * ($Sorted[$j] - $Sorted[$i]), 6)
}

$results = foreach ($trial in 1..4) {
    $order = if ($trial % 2) { 'before', 'after' } else { 'after', 'before' }
    if ($IncludeMaterials) { $order += 'materials' }
    foreach ($mode in $order) {
        $csv = Join-Path $out "$mode-$trial.csv"
        $runArgs = $common + @('--benchmark-output', ('"{0}"' -f $csv))
        $exe = $engines[$mode]
        $expectedMode = 'jobs'
        $expectedReady = 0
        if ($mode -eq 'materials') {
            $exe = $engines.after
            $runArgs += '--material-benchmark'
            $expectedMode = 'materials'
            $expectedReady = 2
        }
        $process = Start-Process -FilePath $exe -WorkingDirectory $PWD.Path -ArgumentList $runArgs -WindowStyle Hidden -PassThru
        if (!$process.WaitForExit(180000)) {
            $process.Kill()
            throw "$mode-$trial timed out"
        }
        if ($process.ExitCode -ne 0) { throw "$mode-$trial failed ($($process.ExitCode))" }
        $rows = @(Import-Csv -LiteralPath $csv)
        if ($rows.Count -ne 1800 -or $rows[0].mode -ne $expectedMode -or [double]$rows[0].elapsed_ms -lt 2000) {
            throw "$csv incomplete or warmup shorter than 2 seconds"
        }
        for ($i = 0; $i -lt $rows.Count; $i++) {
            $row = $rows[$i]
            if ([int]$row.frame -ne (2400 + $i) -or [double]$row.render_submit_ms -le 0 -or
                [int]$row.failed_resources -or [int]$row.pending_resources -or [int]$row.ready_resources -ne $expectedReady) {
                throw "$csv invalid sample $i"
            }
        }
        foreach ($metric in 'frame_ms', 'render_ms', 'render_submit_ms') {
            $values = @($rows | ForEach-Object { [double]$_.$metric } | Sort-Object)
            [pscustomobject]@{
                mode = $mode
                run = $trial
                metric = $metric
                median_ms = Percentile $values 0.50
                p95_ms = Percentile $values 0.95
                p99_ms = Percentile $values 0.99
            }
        }
    }
}
$results | Export-Csv -LiteralPath (Join-Path $out 'per-run.csv') -NoTypeInformation
$summary = foreach ($group in ($results | Group-Object mode,metric)) {
    $item = $group.Group[0]
    [pscustomobject]@{
        mode = $item.mode
        metric = $item.metric
        median_ms = Percentile @($group.Group.median_ms | Sort-Object) 0.5
        p95_ms = Percentile @($group.Group.p95_ms | Sort-Object) 0.5
        p99_ms = Percentile @($group.Group.p99_ms | Sort-Object) 0.5
    }
}
$summary | Export-Csv -LiteralPath (Join-Path $out 'summary.csv') -NoTypeInformation
$summary | Format-Table
Write-Host $out
