# Compile and compare Classroom-inspired patterns. Results are per timed operation.
# Use -Kernel mask_reduce to repeat one kernel outside the full suite. Filtering
# happens before timing and uses the same executables. Use a separate -OutDir
# per affinity mask. Native throughput in percent is 100 / ratio. Values of
# baseline_cycle_ratio below 1 mean fewer cycles than the supplied baseline.
#
# TRANSMUTE_FX* variables of the calling shell never reach the runs. Name the
# settings of an experiment with -FxEnv (candidate) and -BaselineEnv, as
# NAME=VALUE entries separated by commas or semicolons:
#   fx_pattern_bench.ps1 -FxEnv TRANSMUTE_FX_FP=a,TRANSMUTE_FX_NEON=b -BaselineEnv TRANSMUTE_FX_CORE=nofold
# Without -BaselineFx, -BaselineEnv and -BaselineCore compare against -Fx itself.
[CmdletBinding()]
param(
    [string]$Fx = "$PSScriptRoot/../build/Release/transmute-fx.exe",
    [string]$BaselineFx = '',
    [string[]]$FxEnv = @(),
    [string[]]$BaselineEnv = @(),
    [string]$Core = '',
    [string]$BaselineCore = '',    # TRANSMUTE_FX_CORE for the baseline mode (same-binary A/B, e.g. notier2)
    [string]$Neon = '',
    [string]$TierThreshold = '',   # TRANSMUTE_FX_TIER_THRESHOLD for the fx mode (1: kernels tier up on their second call)
    [string]$OutDir = "$PSScriptRoot/../artifacts/fx-investigate/patterns",
    [ValidateRange(1, 2147483647)][int]$Runs = 5,
    [long]$Affinity = 1,
    [switch]$NoBuild,
    [switch]$BuildOnly,
    [double]$MaxRatio = 0,
    [string]$Kernel = ''
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/fx_toolchain.ps1"
. "$PSScriptRoot/fx_bench_control.ps1"
$tc = Get-FxToolchain
$source = Join-Path (Get-FxRepoRoot) 'tests/fx/bench/bench_patterns.c'
New-Item -ItemType Directory -Force $OutDir | Out-Null
$OutDir = (Resolve-Path $OutDir).Path
if (-not $NoBuild) {
    foreach ($arch in 'arm64', 'x64') {
        $flags = @("--target=$($tc.Targets[$arch])", '/nologo', '/c', '/O2', '/GS-', '/Zl', '/Z7',
            '/clang:-ffp-contract=off', '/clang:-fno-vectorize', '/clang:-fno-slp-vectorize',
            "/Fo$OutDir/$arch.obj", $source)
        if ($arch -eq 'x64') { $flags += '/arch:AVX2' }
        if (-not (Invoke-FxTool $tc.ClangCl $flags "patterns $arch")) { throw 'compile failed' }
        $link = @('/nologo', "/machine:$arch", '/entry:guest_entry', '/subsystem:console', '/nodefaultlib',
            '/debug', '/incremental:no', "/out:$OutDir/$arch.exe", "$OutDir/$arch.obj", "$($tc.SdkUm[$arch])/kernel32.lib")
        if (-not (Invoke-FxTool $tc.LldLink $link "patterns $arch")) { throw 'link failed' }
    }
}
if ($BuildOnly) { Write-Host "Built ARM64 and x64 patterns in $OutDir"; return }

# The TRANSMUTE_FX* variables of one mode: the harness's own, then the
# settings of the experiment ($named: from -Core, -Neon, ...).
function Get-ModeEnvironment([string]$mode, [hashtable]$named, [string[]]$entries) {
    $harness = @{ TRANSMUTE_FX_CACHE_DIR = "$OutDir/cache-$mode" }
    if ($Kernel) { $harness['TRANSMUTE_FX_PATTERN_KERNEL'] = $Kernel }
    $given = @{}
    foreach ($name in $named.Keys) { if ($named[$name]) { $given[$name] = $named[$name] } }
    # powershell -File passes a,b as one string.
    foreach ($entry in @($entries | ForEach-Object { $_ -split ';|,(?=\s*TRANSMUTE_FX)' } | Where-Object { $_.Trim() })) {
        if ($entry -cnotmatch '^\s*(TRANSMUTE_FX_[A-Z0-9_]+)=(.*?)\s*$') { throw "Expected TRANSMUTE_FX_<NAME>=<VALUE> for $mode, got '$entry'" }
        $name = $Matches[1]
        if ($name -in 'TRANSMUTE_FX_CACHE_DIR', 'TRANSMUTE_FX_PATTERN_KERNEL') { throw "$name is set by the harness (-OutDir, -Kernel)" }
        if ($given.ContainsKey($name)) { throw "$name is given twice for $mode" }
        $given[$name] = $Matches[2]
    }
    if (-not $given.ContainsKey('TRANSMUTE_FX_BACKGROUND_AOT')) { $given['TRANSMUTE_FX_BACKGROUND_AOT'] = '0' }
    return $harness + $given
}
if (-not $BaselineFx -and ($BaselineCore -or $BaselineEnv)) { $BaselineFx = $Fx }
$environments = @{
    native = Get-ModeEnvironment native @{} @()
    fx = Get-ModeEnvironment fx @{ TRANSMUTE_FX_CORE = $Core; TRANSMUTE_FX_NEON = $Neon; TRANSMUTE_FX_TIER_THRESHOLD = $TierThreshold } $FxEnv
}
if ($BaselineFx) { $environments['baseline'] = Get-ModeEnvironment baseline @{ TRANSMUTE_FX_CORE = $BaselineCore } $BaselineEnv }

# The same type as in fx_bench.ps1.
if (-not ('FxCpuSets' -as [type])) {
    Add-Type @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public static class FxCpuSets {
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool GetSystemCpuSetInformation(IntPtr info, uint length, out uint returned, IntPtr process, uint flags);
    // Each row: logical index, core index, efficiency class, group, flags.
    public static int[][] Query() {
        uint length;
        GetSystemCpuSetInformation(IntPtr.Zero, 0, out length, IntPtr.Zero, 0);
        IntPtr buffer = Marshal.AllocHGlobal((int)length);
        try {
            if (!GetSystemCpuSetInformation(buffer, length, out length, IntPtr.Zero, 0))
                throw new System.ComponentModel.Win32Exception();
            var rows = new List<int[]>();
            for (int offset = 0; offset < length; offset += Marshal.ReadInt32(buffer, offset)) {
                if (Marshal.ReadInt32(buffer, offset + 4) != 0) continue;
                rows.Add(new int[] {
                    Marshal.ReadByte(buffer, offset + 14), Marshal.ReadByte(buffer, offset + 15),
                    Marshal.ReadByte(buffer, offset + 18), Marshal.ReadInt16(buffer, offset + 12),
                    Marshal.ReadByte(buffer, offset + 19) });
            }
            return rows.ToArray();
        } finally {
            Marshal.FreeHGlobal(buffer);
        }
    }
}
'@
}
$cpuRows = @([FxCpuSets]::Query() | ForEach-Object { [pscustomobject]@{ logical=$_[0]; core=$_[1]; efficiency=$_[2]; group=$_[3] } })
$topClass = ($cpuRows | Measure-Object efficiency -Maximum).Maximum
$hybrid = ($cpuRows | Measure-Object efficiency -Minimum).Minimum -ne $topClass
$topology = [ordered]@{
    cpu = @(Get-CimInstance Win32_Processor)[0].Name.Trim()
    logical = $cpuRows.Count
    cores = @($cpuRows | Group-Object group, core).Count
    hybrid = $hybrid
    p_cpus = @($cpuRows | Where-Object efficiency -eq $topClass | ForEach-Object logical)
    e_cpus = @($cpuRows | Where-Object efficiency -ne $topClass | ForEach-Object logical)
}
$pinned = @($cpuRows | Where-Object { $_.group -eq 0 -and ($Affinity -band ([long]1 -shl $_.logical)) } | ForEach-Object {
    "CPU $($_.logical) (core $($_.core)$(if ($hybrid) { if ($_.efficiency -eq $topClass) { ', P-core' } else { ', E-core' } }))" })
Write-Host "CPU: $($topology.cpu), $($topology.cores) cores, $($topology.logical) logical CPUs"
if ($hybrid) { Write-Host "  P-core CPUs: $($topology.p_cpus -join ','); E-core CPUs: $($topology.e_cpus -join ',')" }
else { Write-Host '  not hybrid: every CPU has the same efficiency class' }
Write-Host ('Affinity 0x{0:x}: {1}' -f $Affinity, ($pinned -join ', '))
Write-Host "Runs: $Runs after one warm-up, QoS and priority high$(if ($Kernel) { ", kernel $Kernel" })"
foreach ($mode in @('native', 'baseline', 'fx') | Where-Object { $environments.ContainsKey($_) }) {
    $exe = if ($mode -eq 'native') { "$OutDir/x64.exe" } elseif ($mode -eq 'baseline') { $BaselineFx } else { $Fx }
    Write-Host "${mode}: $((Resolve-Path $exe).Path) (sha256 $((Get-FileHash $exe).Hash.Substring(0, 16)))"
    if ($mode -ne 'native') { foreach ($name in $environments[$mode].Keys | Sort-Object) { Write-Host "  $name=$($environments[$mode][$name])" } }
}
$inherited = @(Get-ChildItem Env: | Where-Object Name -like 'TRANSMUTE_FX*' | ForEach-Object { "$($_.Name)=$($_.Value)" })
if ($inherited) { Write-Warning "Not passed on from this shell (use -FxEnv or -BaselineEnv): $($inherited -join '; ')" }
$rows = @()
$self = [Diagnostics.Process]::GetCurrentProcess()
$oldAffinity = $self.ProcessorAffinity
$scheduling = Enter-FxBenchControl
try {
    $self.ProcessorAffinity = [IntPtr]$Affinity
    for ($run = -1; $run -lt $Runs; ++$run) {
        $order = if ($BaselineFx) { @('native', 'baseline', 'fx') } else { @('native', 'fx') }
        if ($run % 2) { [array]::Reverse($order) }
        foreach ($mode in $order) {
            $psi = New-Object Diagnostics.ProcessStartInfo
            $psi.FileName = if ($mode -eq 'native') { "$OutDir/x64.exe" } elseif ($mode -eq 'baseline') { $BaselineFx } else { $Fx }
            if ($mode -ne 'native') { $psi.Arguments = '"' + "$OutDir/arm64.exe" + '"' }
            foreach ($key in @($psi.EnvironmentVariables.Keys | Where-Object { $_ -like 'TRANSMUTE_FX*' })) { $psi.EnvironmentVariables.Remove($key) }
            foreach ($name in $environments[$mode].Keys) { $psi.EnvironmentVariables[$name] = $environments[$mode][$name] }
            $psi.UseShellExecute = $false
            $psi.CreateNoWindow = $true
            $psi.RedirectStandardOutput = $true
            $psi.RedirectStandardError = $true
            $process = [Diagnostics.Process]::Start($psi)
            Set-FxBenchChildControl $process
            $stdout = $process.StandardOutput.ReadToEndAsync()
            $stderr = $process.StandardError.ReadToEndAsync()
            $process.WaitForExit()
            if ($process.ExitCode -ne 0) { throw "$mode failed with $($process.ExitCode): $($stderr.Result)" }
            $output = $stdout.Result -split "`r?`n"
            $output | Set-Content "$OutDir/$mode-$run.txt"
            $found = 0
            foreach ($line in $output) {
                if ($line -match '^BENCH (\S+) ops=(\d+) ns=(\d+) check=(\S+) cycles=(\d+)') {
                    if ($Kernel -and $Matches[1] -cne $Kernel) { throw "Unexpected kernel '$($Matches[1])' in $mode output" }
                    if ($run -ge 0) { $rows += [pscustomobject]@{ mode=$mode; run=$run; name=$Matches[1]; ops=[long]$Matches[2]; ns=[long]$Matches[3]; check=$Matches[4]; cycles=[long]$Matches[5]; ns_op=[double]$Matches[3]/[double]$Matches[2]; cycles_op=[double]$Matches[5]/[double]$Matches[2] } }
                    ++$found
                }
            }
            $expected = if ($Kernel) { 1 } else { 12 }
            if ($found -ne $expected) { throw "Expected $expected kernels in $mode output, got $found" }
        }
    }
} finally { $self.ProcessorAffinity = $oldAffinity; Exit-FxBenchControl $scheduling }
$rows | ConvertTo-Json -Depth 4 | Set-Content "$OutDir/raw.json"
function Median($values) {
    $v = @($values | Sort-Object); $n = $v.Count
    if ($n % 2) { return $v[[int][math]::Floor($n/2)] }
    return ($v[$n/2 - 1] + $v[$n/2]) / 2
}
$summary = foreach ($name in ($rows.name | Select-Object -Unique)) {
    $r = @($rows | Where-Object name -eq $name)
    if (@($r.check | Select-Object -Unique).Count -ne 1) { throw "Checksum mismatch: $name" }
    $native = Median @($r | Where-Object mode -eq native | ForEach-Object ns_op)
    $fxTime = Median @($r | Where-Object mode -eq fx | ForEach-Object ns_op)
    $ratios = foreach ($iteration in 0..($Runs - 1)) {
        $pair = @($r | Where-Object run -eq $iteration)
        ($pair | Where-Object mode -eq fx).ns_op / ($pair | Where-Object mode -eq native).ns_op
    }
    $cycleRatios = foreach ($iteration in 0..($Runs - 1)) {
        $pair = @($r | Where-Object run -eq $iteration)
        ($pair | Where-Object mode -eq fx).cycles_op / ($pair | Where-Object mode -eq native).cycles_op
    }
    $baselineRatios = if ($BaselineFx) { foreach ($iteration in 0..($Runs - 1)) {
        $pair = @($r | Where-Object run -eq $iteration)
        ($pair | Where-Object mode -eq fx).cycles_op / ($pair | Where-Object mode -eq baseline).cycles_op
    } }
    [pscustomobject]@{ name=$name; native_ns=$native; fx_ns=$fxTime; ratio=(Median $ratios); min_ratio=($ratios | Measure-Object -Minimum).Minimum; max_ratio=($ratios | Measure-Object -Maximum).Maximum; cycle_ratio=(Median $cycleRatios); min_cycle_ratio=($cycleRatios | Measure-Object -Minimum).Minimum; max_cycle_ratio=($cycleRatios | Measure-Object -Maximum).Maximum; baseline_cycle_ratio=$(if ($BaselineFx) { Median $baselineRatios }); min_baseline_cycle_ratio=$(if ($BaselineFx) { ($baselineRatios | Measure-Object -Minimum).Minimum }); max_baseline_cycle_ratio=$(if ($BaselineFx) { ($baselineRatios | Measure-Object -Maximum).Maximum }); check=$r[0].check }
}
ConvertTo-Json -InputObject @($summary) | Set-Content "$OutDir/summary.json"
@{ affinity=$Affinity; runs=$Runs; qos='high'; priority='high'; fx=(Resolve-Path $Fx).Path; fx_sha256=(Get-FileHash $Fx).Hash;
    baseline=$BaselineFx; baseline_sha256=$(if ($BaselineFx) { (Get-FileHash $BaselineFx).Hash });
    kernel=$Kernel; arm64_sha256=(Get-FileHash "$OutDir/arm64.exe").Hash; x64_sha256=(Get-FileHash "$OutDir/x64.exe").Hash;
    source_sha256=(Get-FileHash $source).Hash; core=$Core; baseline_core=$BaselineCore; neon=$Neon;
    environments=$environments; topology=$topology } | ConvertTo-Json -Depth 4 | Set-Content "$OutDir/conditions.json"
$summary | Format-Table name,native_ns,fx_ns,ratio,cycle_ratio,baseline_cycle_ratio -AutoSize
if ($MaxRatio -gt 0 -and @($summary | Where-Object ratio -gt $MaxRatio).Count) { exit 2 }
