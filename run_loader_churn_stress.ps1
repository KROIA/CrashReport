# Loader-lock stress: run loaderchurn scenarios N times, verify report + dump.
# Usage: run_loader_churn_stress.ps1 [count=50] [exe dir]
param([int]$Count = 50, [string]$Dir = "", [int]$TimeoutSec = 60)
if (-not $Dir) {
    $Dir = Join-Path $PSScriptRoot "build\Debug"
    if (Test-Path (Join-Path $PSScriptRoot "build\Release\CrashTestRunner.exe")) { $Dir = Join-Path $PSScriptRoot "build\Release" }
}
Set-Location $Dir
$fail = 0
foreach ($s in "loaderchurn", "loaderchurnabort") {
    $pass = 0; $times = @()
    for ($i = 1; $i -le $Count; $i++) {
        Remove-Item test_crashFiles -Recurse -Force -ErrorAction SilentlyContinue
        $sw = [Diagnostics.Stopwatch]::StartNew()
        $p = Start-Process .\CrashTestRunner.exe $s -PassThru -WindowStyle Hidden -RedirectStandardOutput NUL
        $hung = -not $p.WaitForExit($TimeoutSec * 1000)
        if ($hung) { taskkill /F /T /PID $p.Id | Out-Null }
        $times += $sw.Elapsed.TotalSeconds
        $stack = "test_crashFiles\CrashTestRunner.exe_stack.txt"
        $dmp = Get-ChildItem test_crashFiles -Filter *.dmp -ErrorAction SilentlyContinue | Select-Object -First 1
        $symbolized = (Test-Path $stack) -and (Select-String -Path $stack -Pattern "CrashTestRunner!(loaderChurn|testLoaderChurn)|ntdll!RtlUserThreadStart" -Quiet) -and -not (Select-String -Path $stack -Pattern '\?!<unknown> \+ 0x0 \(0x[0-9A-Fa-f]{13,}\)' -Quiet)
        if (-not $hung -and $symbolized -and $dmp -and $dmp.Length -gt 0) { $pass++ }
        else { $fail++; Write-Host "FAIL $s run ${i}: hung=$hung stack=$symbolized dmp=$([bool]$dmp)"
               if (Test-Path $stack) { Copy-Item $stack "fail_${s}_$i.txt" } }
    }
    $m = $times | Measure-Object -Average -Maximum
    "{0}: {1}/{2} passed, avg {3:N1}s max {4:N1}s" -f $s, $pass, $Count, $m.Average, $m.Maximum
}
exit [int]($fail -gt 0)
