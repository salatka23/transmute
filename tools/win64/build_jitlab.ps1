[CmdletBinding()]
param(
    [string]$ClangPath = $(if ($env:CLANGXX) { $env:CLANGXX } else { 'D:\dev\transmute\artifacts\tools\llvm\bin\clang++.exe' }),
    [switch]$Clean,
    [switch]$Run,
    [int]$Jobs = [Math]::Max(1, [Math]::Min(8, [Environment]::ProcessorCount)),
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]]$RunArgs
)

$ErrorActionPreference = 'Stop'

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$BuildDir = Join-Path $RepoRoot 'build-jitlab'
$ObjDir = Join-Path $BuildDir 'obj'
$ShimIncDir = Join-Path $BuildDir 'shim_include'
$ShimOsDir = Join-Path $ShimIncDir 'os'
$ExePath = Join-Path $BuildDir 'jitlab.exe'

if (-not (Test-Path $ClangPath)) {
    throw "Clang++ not found at '$ClangPath'. Set -ClangPath or `$env:CLANGXX."
}

if ($Clean -and (Test-Path $BuildDir)) {
    Remove-Item -Recurse -Force $BuildDir
}

New-Item -ItemType Directory -Force -Path $ObjDir | Out-Null
New-Item -ItemType Directory -Force -Path $ShimOsDir | Out-Null

# Generate a minimal Windows <os/lock.h> shim for src/win64/host/darwin/vm_mutex.hpp
# without modifying any repository files.
$LockHeaderPath = Join-Path $ShimOsDir 'lock.h'
$LockHeaderContent = @'
#pragma once

#include <atomic>

struct os_unfair_lock_s {
    std::atomic_flag flag = ATOMIC_FLAG_INIT;
};
using os_unfair_lock = os_unfair_lock_s;
#define OS_UNFAIR_LOCK_INIT {}

inline void os_unfair_lock_lock(os_unfair_lock* lock) noexcept {
    while (lock->flag.test_and_set(std::memory_order_acquire)) {}
}

inline bool os_unfair_lock_trylock(os_unfair_lock* lock) noexcept {
    return !lock->flag.test_and_set(std::memory_order_acquire);
}

inline void os_unfair_lock_unlock(os_unfair_lock* lock) noexcept {
    lock->flag.clear(std::memory_order_release);
}
'@

$WriteShim = $true
if (Test-Path $LockHeaderPath) {
    $Existing = Get-Content -Raw -Path $LockHeaderPath
    if ($Existing -eq $LockHeaderContent) {
        $WriteShim = $false
    }
}
if ($WriteShim) {
    Set-Content -Path $LockHeaderPath -Value $LockHeaderContent -NoNewline -Encoding UTF8
}

$Sources = @(
    # win64 JIT lowering & helpers
    'src/win64/jit/block.cpp',
    'src/win64/jit/integer.cpp',
    'src/win64/jit/neon.cpp',
    'src/win64/jit/neon_fp.cpp',
    'src/win64/jit/loop.cpp',
    'src/win64/jit/calls.cpp',
    'src/win64/jit/chain.cpp',
    'src/win64/jit/helpers.cpp',
    'src/win64/host/darwin/guard_faults.cpp',
    # win64 x64 decoder & reference interpreter
    'src/win64/x64/decode.cpp',
    'src/win64/x64/interpret.cpp',
    'src/win64/x64/simd.cpp',
    'src/win64/x64/x87.cpp',
    'src/win64/x64/binary80.cpp',
    # ARM64 ReferenceEngine
    'src/a64.cpp',
    'src/pe_image.cpp',
    'src/jit_x64_unavailable.cpp',
    # jitlab harness & Windows host shim
    'tools/win64/jitlab.cpp'
)

$CommonFlags = @(
    '-std=c++20',
    '-O2',
    '-D_ALLOW_COMPILER_AND_STL_VERSION_MISMATCH',
    '-D_CRT_SECURE_NO_WARNINGS',
    '-DNOMINMAX',
    '-I', $ShimIncDir,
    '-I', (Join-Path $RepoRoot 'src'),
    '-I', (Join-Path $RepoRoot 'include'),
    '-Wno-unused-command-line-argument'
)

function Test-NeedsCompile {
    param(
        [string]$SrcPath,
        [string]$ObjPath,
        [string]$DepPath
    )
    if (-not (Test-Path $ObjPath)) { return $true }
    $ObjTime = (Get-Item $ObjPath).LastWriteTimeUtc
    if ((Get-Item $SrcPath).LastWriteTimeUtc -gt $ObjTime) { return $true }
    if (-not (Test-Path $DepPath)) { return $true }

    # Parse GNU make depfile emitted by clang -MMD -MF
    $Raw = Get-Content -Raw -Path $DepPath
    if (-not $Raw) { return $true }
    $Joined = $Raw -replace "\\`r?`n", ' '
    $ColonIdx = $Joined.IndexOf(': ')
    if ($ColonIdx -lt 0) { return $true }
    $DepsPart = $Joined.Substring($ColonIdx + 2).Trim()
    # Split on unescaped spaces
    $Tokens = [regex]::Split($DepsPart, '(?<!\\)\s+')
    foreach ($Tok in $Tokens) {
        if (-not $Tok) { continue }
        $CleanTok = $Tok -replace '\\ ', ' '
        if (Test-Path $CleanTok) {
            if ((Get-Item $CleanTok).LastWriteTimeUtc -gt $ObjTime) {
                return $true
            }
        } else {
            return $true
        }
    }
    return $false
}

$BuildSw = [System.Diagnostics.Stopwatch]::StartNew()
$ObjPaths = New-Object System.Collections.Generic.List[string]
$DirtyUnits = New-Object System.Collections.Generic.List[hashtable]

foreach ($RelSrc in $Sources) {
    $AbsSrc = Join-Path $RepoRoot ($RelSrc -replace '/', '\')
    if (-not (Test-Path $AbsSrc)) {
        throw "Source file missing: $AbsSrc"
    }
    $ObjName = ($RelSrc -replace '[/\\]', '_' -replace '\.cpp$', '.obj')
    $DepName = ($RelSrc -replace '[/\\]', '_' -replace '\.cpp$', '.d')
    $ObjPath = Join-Path $ObjDir $ObjName
    $DepPath = Join-Path $ObjDir $DepName
    $ObjPaths.Add($ObjPath)

    if (Test-NeedsCompile -SrcPath $AbsSrc -ObjPath $ObjPath -DepPath $DepPath) {
        $DirtyUnits.Add(@{
            Rel = $RelSrc
            Src = $AbsSrc
            Obj = $ObjPath
            Dep = $DepPath
        })
    }
}

$CompiledCount = $DirtyUnits.Count
$CachedCount = $Sources.Count - $CompiledCount

if ($CompiledCount -gt 0) {
    Write-Host "[jitlab] Compiling $CompiledCount/$($Sources.Count) translation unit(s) ($CachedCount cached, jobs=$Jobs)..."
    $Active = New-Object System.Collections.Generic.List[hashtable]
    $Failed = $false
    $Idx = 0

    $QuoteArg = {
        param([string]$a)
        if ($a -match '[\s"]') { '"' + ($a -replace '"', '\"') + '"' } else { $a }
    }

    while ($Idx -lt $DirtyUnits.Count -or $Active.Count -gt 0) {
        while ($Idx -lt $DirtyUnits.Count -and $Active.Count -lt $Jobs -and -not $Failed) {
            $u = $DirtyUnits[$Idx]
            $Idx++
            $ArgsList = @() + $CommonFlags + @('-c', $u.Src, '-o', $u.Obj, '-MMD', '-MF', $u.Dep)
            $ArgString = ($ArgsList | ForEach-Object { & $QuoteArg $_ }) -join ' '

            $psi = New-Object System.Diagnostics.ProcessStartInfo
            $psi.FileName = $ClangPath
            $psi.Arguments = $ArgString
            $psi.UseShellExecute = $false
            $psi.RedirectStandardOutput = $true
            $psi.RedirectStandardError = $true
            $psi.CreateNoWindow = $true
            $proc = New-Object System.Diagnostics.Process
            $proc.StartInfo = $psi
            [void]$proc.Start()
            $OutTask = $proc.StandardOutput.ReadToEndAsync()
            $ErrTask = $proc.StandardError.ReadToEndAsync()
            $Active.Add(@{
                Unit = $u
                Proc = $proc
                OutTask = $OutTask
                ErrTask = $ErrTask
            })
        }

        $DoneIndex = -1
        for ($i = 0; $i -lt $Active.Count; $i++) {
            if ($Active[$i].Proc.HasExited) {
                $DoneIndex = $i
                break
            }
        }
        if ($DoneIndex -lt 0) {
            Start-Sleep -Milliseconds 25
            continue
        }

        $Item = $Active[$DoneIndex]
        $Active.RemoveAt($DoneIndex)
        $Item.Proc.WaitForExit()
        $StdOut = $Item.OutTask.Result
        $StdErr = $Item.ErrTask.Result
        $ExitCode = $Item.Proc.ExitCode
        $Item.Proc.Dispose()

        if ($ExitCode -ne 0) {
            Write-Host "[jitlab] FAILED: $($Item.Unit.Rel)" -ForegroundColor Red
            if ($StdOut) { Write-Host $StdOut }
            if ($StdErr) { Write-Host $StdErr }
            $Failed = $true
        } else {
            Write-Host "  CC $($Item.Unit.Rel)"
            if ($StdErr) { Write-Host $StdErr }
        }
    }

    if ($Failed) {
        exit 1
    }
}

$NeedsLink = (-not (Test-Path $ExePath)) -or ($CompiledCount -gt 0)
if (-not $NeedsLink) {
    $ExeTime = (Get-Item $ExePath).LastWriteTimeUtc
    foreach ($o in $ObjPaths) {
        if ((Get-Item $o).LastWriteTimeUtc -gt $ExeTime) {
            $NeedsLink = $true
            break
        }
    }
}

if ($NeedsLink) {
    Write-Host "[jitlab] Linking $ExePath..."
    $LldPath = Join-Path (Split-Path $ClangPath -Parent) 'lld-link.exe'
    $LinkArgs = @('-std=c++20', '-O2')
    if (Test-Path $LldPath) {
        $LinkArgs += '-fuse-ld=lld'
    }
    $LinkArgs += $ObjPaths.ToArray()
    $LinkArgs += @('-o', $ExePath)
    & $ClangPath @LinkArgs
    if ($LASTEXITCODE -ne 0) {
        Write-Host "[jitlab] Link failed (exit $LASTEXITCODE)" -ForegroundColor Red
        exit $LASTEXITCODE
    }
}

$BuildSw.Stop()
Write-Host ("[jitlab] Ready: {0} ({1:F2}s, compiled={2}, cached={3})" -f $ExePath, $BuildSw.Elapsed.TotalSeconds, $CompiledCount, $CachedCount)

if ($Run) {
    & $ExePath @RunArgs
    exit $LASTEXITCODE
}
