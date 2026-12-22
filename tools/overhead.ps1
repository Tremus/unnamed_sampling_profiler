# W5d: overhead of the profiler on a real-time callback (SPEC 5.5), Windows. Model: tools/overhead.sh.
#
# Run it UNELEVATED, from the repo root, after `cmake --build build`. The helper refuses to launch a
# target for an elevated client ("the profiler GUI runs elevated" is the other way round: the helper is
# elevated, the client and the target are not), so only the helper runs elevated:
#
#     1. admin window, left open:   build\profiler-helper.exe
#        (persistent: it serves one prof-dump after another; Ctrl-C ends it)
#     2. normal window:             powershell -ExecutionPolicy Bypass -File tools\overhead.ps1 -UseRunningHelper
#
# Without -UseRunningHelper (or with -AloneOnly) only the `alone` runs happen. With the switch and no
# helper process running it says so and exits 1. This script never starts or stops the helper.
#
# Each setting runs twice, SECS seconds each (default 10). A profiled run is prof-dump with a capture
# of SECS+2 s around a target that runs SECS s and ends by itself, so it writes its report before the
# helper stops it (the helper ends a launched target with TerminateProcess). The target has no console,
# so it writes the report to a file (second argument). build\w5d_tmp is deleted at the end, also on
# Ctrl-C. Parameters:
#     -Secs 10   -Rates 1000,10000   -Reps 2   -AloneOnly   -UseRunningHelper
param([int]$Secs = 10, [int[]]$Rates = @(1000, 10000), [int]$Reps = 2, [switch]$AloneOnly, [switch]$UseRunningHelper)
$ErrorActionPreference = 'Continue'
Set-Location (Join-Path $PSScriptRoot '..')
$root = (Get-Location).Path
$bin = Join-Path $root 'build\overhead_target.exe'
$dump = Join-Path $root 'build\prof-dump.exe'
foreach ($f in $bin, $dump) {
    if (-not (Test-Path $f)) { Write-Output "missing $f; build first"; exit 1 }
}
$tmp = Join-Path $root 'build\w5d_tmp'
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
$bad = 0
if ($admin -and $UseRunningHelper) { Write-Output 'run this unelevated: the helper refuses launches from an elevated client'; exit 1 }
if ($UseRunningHelper -and -not $AloneOnly -and -not (Get-Process profiler-helper -ErrorAction SilentlyContinue)) {
    Write-Output 'no profiler-helper running: start it in an admin window (build\profiler-helper.exe), then run this again'; exit 1
}

function Show-Report($path) {
    if (Test-Path $path) { Get-Content $path } else { Write-Output "no report at $path"; $script:bad++ }
}
function Show-Log($path) {
    if ((Test-Path $path) -and (Get-Item $path).Length -gt 0) { Write-Output "--- $path"; Get-Content $path }
}

try {
    New-Item -ItemType Directory -Force $tmp | Out-Null
    Write-Output "overhead.ps1: secs=$Secs reps=$Reps rates=$($Rates -join ',') elevated=$admin"
    for ($i = 1; $i -le $Reps; $i++) {
        Write-Output "=== alone, $Secs s (run $i)"
        $out = Join-Path $tmp "alone_$i.txt"
        $p = Start-Process $bin -ArgumentList "$Secs", "`"$out`"" -NoNewWindow -PassThru -Wait
        if ($p.ExitCode -ne 0) { Write-Output "overhead_target exit $($p.ExitCode)"; $bad++ }
        Show-Report $out
    }

    if ($AloneOnly) { Write-Output 'profiled parts skipped (-AloneOnly)' }
    elseif (-not $UseRunningHelper) { Write-Output 'profiled parts skipped: pass -UseRunningHelper (helper running in an admin window)' }
    else {
        foreach ($hz in $Rates) {
            for ($i = 1; $i -le $Reps; $i++) {
                $out = Join-Path $tmp "prof_${hz}_$i.txt"
                $dumpOut = Join-Path $tmp "dump_${hz}_$i.txt"
                $dumpErr = Join-Path $tmp "dump_err_${hz}_$i.txt"
                Write-Output "=== profiled at $hz Hz asked, capture $($Secs + 2) s, target $Secs s (run $i)"
                try {
                    $code = 1
                    for ($try = 1; $try -le 6; $try++) {
                        $sw = [Diagnostics.Stopwatch]::StartNew()
                        $d = Start-Process $dump -ArgumentList '-s', "$($Secs + 2)", '-r', "$hz", '--', "`"$bin`"", "$Secs", "`"$out`"" `
                            -NoNewWindow -PassThru -Wait -RedirectStandardOutput $dumpOut -RedirectStandardError $dumpErr
                        $code = $d.ExitCode
                        # a connect failure returns at once; a real capture takes the full length
                        if ($code -eq 0 -or $sw.Elapsed.TotalSeconds -gt 4) { break }
                        Start-Sleep -Seconds 1
                    }
                    Write-Output "prof-dump exit=$code"
                    if ($code -ne 0) { $bad++ }
                    Show-Report $out
                    if (-not (Test-Path $out) -or $code -ne 0) { Show-Log $dumpErr; Show-Log $dumpOut }
                    elseif (Test-Path $dumpOut) { Select-String -Path $dumpOut -Pattern 'samples|lost|stop reason' | Select-Object -First 5 | ForEach-Object { $_.Line } }
                }
                finally {
                    Get-Process overhead_target -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
                }
            }
        }
    }
    Write-Output '=== leftovers (expect none)'
    Get-Process overhead_target, prof-dump -ErrorAction SilentlyContinue | ForEach-Object { "$($_.Id) $($_.ProcessName)" }
}
finally {
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}
exit $(if ($bad) { 1 } else { 0 })
