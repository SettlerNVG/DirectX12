param(
    [string]$Output = "build/lab1-$(Get-Date -Format yyyyMMdd-HHmmss)",
    [string]$Editor = 'src/AID5.1/bin/Release/AID5.1.exe',
    [string]$Capture = 'build/lab1-validation/tracy/tracy-capture.exe'
)

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '../../../..')).Path
Set-Location $repo
$exe = (Resolve-Path $Editor).Path
$captureExe = (Resolve-Path $Capture).Path
$out = (New-Item -ItemType Directory -Path $Output).FullName
$warmup = 2400
$load = $warmup + 120
$common = @('--entities', '4000', '--workers', '4', '--stream-workers', '2',
    '--warmup-frames', "$warmup", '--load-frame', "$load", '--no-vsync')
$flags = @{ baseline = @('--baseline'); 'streaming-only' = @('--serial-render-prep'); jobs = @() }

function Wait-Run($Process, [int]$Seconds, [string]$Name) {
    if (-not $Process.WaitForExit($Seconds * 1000)) {
        $Process.Kill()
        throw "$Name timed out"
    }
    if ($Process.ExitCode -ne 0) { throw "$Name exited with $($Process.ExitCode)" }
}

function Invoke-Run([string]$Mode, [string]$Name, [int]$Frames = 2400, [int]$QuitFrame = 0, [switch]$Trace) {
    $csv = Join-Path $out "$Name.csv"
    $runArgs = $common + $flags[$Mode] + @('--measure-frames', "$Frames", '--benchmark-output', ('"{0}"' -f $csv))
    if ($QuitFrame) { $runArgs += @('--quit-frame', "$QuitFrame") }
    $profiler = $null
    try {
        if ($Trace) {
            $tracePath = Join-Path $out "$Name.tracy"
            $profiler = Start-Process -FilePath $captureExe -WindowStyle Hidden -PassThru `
                -ArgumentList @('-a', '127.0.0.1', '-o', ('"{0}"' -f $tracePath)) `
                -RedirectStandardOutput (Join-Path $out "$Name.capture.log")
        }
        $engine = Start-Process -FilePath $exe -WorkingDirectory $repo -WindowStyle Hidden -PassThru -ArgumentList $runArgs
        Wait-Run $engine 90 $Name
        if ($profiler) { Wait-Run $profiler 30 "$Name Tracy capture" }
    } finally {
        if ($profiler -and -not $profiler.HasExited) { $profiler.Kill() }
    }
    $samples = @(Import-Csv -LiteralPath $csv)
    $last = $samples[-1]
    $expected = if ($QuitFrame) { $QuitFrame - $warmup } else { $Frames }
    if ($samples.Count -ne $expected -or $samples[0].mode -ne $Mode -or [double]$samples[0].elapsed_ms -lt 2000) {
        throw "$Name did not produce the expected mode, sample count or at least 2 s of warm-up"
    }
    if (-not $QuitFrame -and ($last.ready_resources -ne 18 -or $last.pending_resources -ne 0 -or $last.failed_resources -ne 0)) {
        throw "$Name did not load the complete asset batch"
    }
    Write-Host "$Name frames=$($samples.Count) ready=$($last.ready_resources) pending=$($last.pending_resources) active=$($last.active_jobs) exit=0"
    return $last
}

# Warm the OS file cache, then run each of the six possible mode orders once.
$null = Invoke-Run jobs primer
$orders = @(
    @('baseline', 'streaming-only', 'jobs'), @('jobs', 'streaming-only', 'baseline'),
    @('streaming-only', 'baseline', 'jobs'), @('jobs', 'baseline', 'streaming-only'),
    @('baseline', 'jobs', 'streaming-only'), @('streaming-only', 'jobs', 'baseline')
)
for ($trial = 1; $trial -le $orders.Count; $trial++) {
    foreach ($mode in $orders[$trial - 1]) { $null = Invoke-Run $mode "$mode-$trial" }
}
foreach ($mode in $flags.Keys | Sort-Object) { $null = Invoke-Run $mode "$mode-tracy" -Trace }

foreach ($offset in 2..6) {
    $last = Invoke-Run jobs "shutdown-$offset" -QuitFrame ($load + $offset)
    if ($last.active_jobs -gt 0 -and $last.pending_resources -gt 0) {
        Copy-Item -LiteralPath (Join-Path $out "shutdown-$offset.csv") -Destination (Join-Path $out 'shutdown.csv')
        break
    }
}
if (-not (Test-Path -LiteralPath (Join-Path $out 'shutdown.csv'))) { throw 'No shutdown run caught active streaming jobs' }
Write-Host "Results saved to $out"
