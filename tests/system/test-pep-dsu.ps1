# SPDX-License-Identifier: MIT
# Run as administrator on a 6+2 A733 with PEP 732+ and DmcMode=1.
# -Sweep temporarily selects a copy of the current scheme with CPU caps.
param([ValidateRange(1,60)][int]$Rounds=4, [switch]$Sweep)
$ErrorActionPreference='Stop'
if ([Environment]::ProcessorCount -ne 8) { throw 'Expected 8 logical processors' }
if ((Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\sunxi_pep\Parameters').DmcMode -ne 1) {
    throw 'Run with automatic DMC already enabled'
}
Add-Type -TypeDefinition @'
using System;
using System.Diagnostics;
using System.Threading;
using System.Threading.Tasks;
using System.Security.Cryptography;
using System.Runtime.InteropServices;
public static class DsuLoad {
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentThread();
    [DllImport("kernel32.dll")] static extern UIntPtr SetThreadAffinityMask(IntPtr t, UIntPtr mask);
    static long Work(int cpu, byte[] data, string expected) {
        IntPtr t = GetCurrentThread();
        UIntPtr old = SetThreadAffinityMask(t, (UIntPtr)(1u << cpu));
        if (old == UIntPtr.Zero) throw new Exception("affinity");
        try {
            long count = 0;
            using (var sha = SHA256.Create()) {
                var timer = Stopwatch.StartNew();
                do {
                    if (Convert.ToBase64String(sha.ComputeHash(data)) != expected)
                        throw new Exception("SHA256 on CPU " + cpu);
                    ++count;
                } while (timer.ElapsedMilliseconds < 1000);
            }
            return count;
        } finally {
            if (SetThreadAffinityMask(t,old) == UIntPtr.Zero) throw new Exception("restore affinity");
        }
    }
    public static long Run(int mask) {
        var data = new byte[1024*1024];
        new Random(27).NextBytes(data);
        string expected;
        using (var sha = SHA256.Create()) expected = Convert.ToBase64String(sha.ComputeHash(data));
        var tasks = new Task<long>[8];
        for (int i=0; i<8; ++i) {
            int cpu=i;
            if ((mask & (1<<cpu))!=0)
                tasks[i] = Task.Factory.StartNew(() => Work(cpu,data,expected),TaskCreationOptions.LongRunning);
        }
        long total = 0;
        foreach (var task in tasks) if (task != null) total += task.Result;
        return total;
    }
}
'@
function Invoke-DsuPowerCfg {
    & powercfg.exe @args | Out-Null
    if ($LASTEXITCODE) { throw "powercfg failed $args" }
}
function Test-DsuCaps {
    $before = (powercfg.exe /getactivescheme) -join ' '
    if ($LASTEXITCODE -or $before -notmatch '[0-9a-f]{8}-(?:[0-9a-f]{4}-){3}[0-9a-f]{12}') {
        throw 'Cannot identify active power scheme'
    }
    $original = $Matches[0]
    $copy = [guid]::NewGuid().ToString()
    "original=$original temporary=$copy"
    Invoke-DsuPowerCfg /duplicatescheme $original $copy
    try {
        foreach ($pct in 45,70,81,86,91,96,100,96,91,86,81,70,45) {
            foreach ($setting in 'PROCTHROTTLEMAX','PROCTHROTTLEMAX1') {
                Invoke-DsuPowerCfg /setacvalueindex $copy SUB_PROCESSOR $setting $pct
            }
            Invoke-DsuPowerCfg /setactive $copy
            $count=[DsuLoad]::Run(255)
            "cap=$pct checkedMiB=$count"
        }
    } finally {
        Invoke-DsuPowerCfg /setactive $original
        Invoke-DsuPowerCfg /delete $copy
        "restored=$original"
    }
}
$name="DsuTest$PID"
$etl=Join-Path $pwd "$name.etl"
logman start $name -max 16 -o $etl -p "{683e834b-e81c-4186-9817-3345f4de2081}" 0xffffffffffffffff 5 -ets
if ($LASTEXITCODE) { throw 'ETW start failed' }
try {
    if ($Sweep) { Test-DsuCaps }
    for ($i=0; $i -lt $Rounds; ++$i) {
        foreach ($mask in 63,192,255) {
            Start-Sleep -Milliseconds 1250
            $count=[DsuLoad]::Run($mask)
            'round={0} mask=0x{1:X2} checkedMiB={2}' -f ($i+1),$mask,$count
        }
    }
    Start-Sleep -Seconds 2
} finally {
    logman stop $name -ets
    "Trace $etl"
}
if ($LASTEXITCODE) { throw 'ETW stop failed' }
$xmlPath = Join-Path $pwd "$name.xml"
tracerpt $etl -of XML -lr -o $xmlPath -y | Out-Null
if ($LASTEXITCODE) { throw 'ETW decode failed' }
$samples = 0
$bad = 0
$seen = @{}
$doc = [xml][IO.File]::ReadAllText($xmlPath)
foreach ($event in $doc.Events.Event) {
    $task = [string]$event.RenderingInfo.Task
    if ($task -notin 'PpmDsuSample','VregVote','VregFault','DmcTransition') { continue }
    $data = @{}
    $fields = foreach ($field in $event.EventData.Data) {
        $value = $field.InnerText.Trim()
        $data[$field.Name] = $value
        "$($field.Name)=$value"
    }
    "$task $($fields -join ' ')"
    if ($task -eq 'VregFault' -or ($task -eq 'DmcTransition' -and $data.Verified -ne '1')) { ++$bad }
    if ($task -ne 'PpmDsuSample' -or $data.Stable -ne '1') { continue }
    ++$samples
    $seen[$data.N] = $true
    if ($data.Scaling -ne '1' -or $data.TargetMhz -ne $data.ActualMhz -or
        (([uint32]$data.Ctrl -shr 8) -band 255) -ne [int]$data.N) { ++$bad }
}
"stable=$samples distinctN=$($seen.Count) errors=$bad"
if ($seen.Count -lt 2 -or $bad) { throw 'DSU verification failed or insufficient transitions' }
