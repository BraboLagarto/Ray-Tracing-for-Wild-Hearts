#requires -Version 5.1
<#
    Build the M1 single-file dxgi.dll proxy (with MinHook + D3D12 observer hooks)
    and its smoke-test harness.

    Outputs:
      RTWH\build\proxy\dxgi.dll
      RTWH\build\proxy\proxy_smoke.exe
#>
[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$root = (Resolve-Path (Join-Path $here '..\..\..')).Path
$outDir = Join-Path $root 'build\proxy'
New-Item -ItemType Directory -Force -Path $outDir | Out-Null
$mhDir = Join-Path $root 'RTWH\third_party\minhook'

# Locate VS install + vcvars64.
$vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
$vsPath = $null
if (Test-Path $vswhere) {
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null | Select-Object -First 1
}
if (-not $vsPath) {
    $candidates = @(
        'C:\Program Files\Microsoft Visual Studio\18\Community',
        'C:\Program Files\Microsoft Visual Studio\18\BuildTools',
        'C:\Program Files\Microsoft Visual Studio\2022\Community',
        'C:\Program Files\Microsoft Visual Studio\2022\BuildTools'
    )
    foreach ($c in $candidates) {
        if (Test-Path (Join-Path $c 'VC\Auxiliary\Build\vcvars64.bat')) { $vsPath = $c; break }
    }
}
if (-not $vsPath) { throw 'Visual Studio C++ build tools not found.' }
$vcvars = Join-Path $vsPath 'VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path $vcvars)) { throw "vcvars64.bat not found at $vcvars" }

# Build the embedded injection-probe compute shader (DXIL cs_6_6) as a C++ byte array.
$dxc = Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\bin' -Recurse -Filter dxc.exe -ErrorAction SilentlyContinue |
    Where-Object { $_.FullName -match '\\x64\\dxc\.exe$' } |
    Sort-Object FullName -Descending | Select-Object -First 1
if (-not $dxc) { $dxc = Get-Command dxc.exe -ErrorAction SilentlyContinue }
if (-not $dxc) { throw 'dxc.exe not found (install Windows SDK).' }
$dxcPath = $dxc.FullName; if (-not $dxcPath) { $dxcPath = $dxc.Source }
$injDxil = Join-Path $outDir 'inject_probe_cs.dxil'
$injInl = Join-Path $outDir 'inject_probe_cs_blob.inl'
& $dxcPath -nologo -T cs_6_6 -E main -Fo $injDxil (Join-Path $here 'inject_probe_cs.hlsl')
if ($LASTEXITCODE -ne 0) { throw 'dxc inject_probe_cs failed' }
$genBlob = Join-Path $root 'RTWH\tools\build\gen_blob_inl.py'
& python $genBlob $injDxil 'kInjectProbeCs' $injInl
if ($LASTEXITCODE -ne 0) { throw 'gen_blob_inl failed' }

# Build the embedded KGTL knowledge tables (shader roles, render-node types, semantics).
$genKnowledge = Join-Path $root 'RTWH\tools\build\gen_kgtl_knowledge.py'
$knowledgeInl = Join-Path $outDir 'kgtl_knowledge.inl'
& python $genKnowledge --out $knowledgeInl
if ($LASTEXITCODE -ne 0) { throw 'gen_kgtl_knowledge failed' }

$meshoptDir = Join-Path $root 'RTWH\third_party\meshoptimizer'
$meshoptSources = @('clusterizer.cpp', 'meshletutils.cpp', 'simplifier.cpp', 'indexgenerator.cpp', 'vcacheoptimizer.cpp', 'overdrawoptimizer.cpp', 'vfetchoptimizer.cpp', 'allocator.cpp', 'indexanalyzer.cpp')
$meshoptObjects = @()
$meshoptSteps = @()
foreach ($ms in $meshoptSources) {
    $mo = Join-Path $outDir ("mo_" + [IO.Path]::GetFileNameWithoutExtension($ms) + ".obj")
    $meshoptObjects += $mo
    $meshoptSteps += 'cl /nologo /std:c++20 /W3 /O2 /EHsc /I"' + $meshoptDir + '" /c "' + (Join-Path $meshoptDir $ms) + '" /Fo:"' + $mo + '"'
}
$meshoptWrapObj = Join-Path $outDir 'rtwh_meshopt.obj'
$meshoptObjects += $meshoptWrapObj
$meshoptSteps += 'cl /nologo /std:c++20 /W4 /O2 /EHsc /I"' + $meshoptDir + '" /I"' + $here + '" /c "' + (Join-Path $here 'rtwh_meshopt.cpp') + '" /Fo:"' + $meshoptWrapObj + '"'
$wmeshObj = Join-Path $outDir 'rtwh_wmesh.obj'
$meshoptObjects += $wmeshObj
$meshoptSteps += 'cl /nologo /std:c++20 /W4 /O2 /EHsc /DUNICODE /D_UNICODE /I"' + $meshoptDir + '" /I"' + $here + '" /c "' + (Join-Path $here 'rtwh_wmesh.cpp') + '" /Fo:"' + $wmeshObj + '"'

$proxyCpp = Join-Path $here 'dxgi_proxy.cpp'
$hooksCpp = Join-Path $here 'rtwh_d3d12_hooks.cpp'
$proxyAsm = Join-Path $here 'dxgi_thunks.asm'
$proxyDef = Join-Path $here 'dxgi_proxy.def'
$harnessCpp = Join-Path $here 'proxy_smoke.cpp'

$obj = Join-Path $outDir 'dxgi_proxy.obj'
$hooksObj = Join-Path $outDir 'rtwh_d3d12_hooks.obj'
$lodObj = Join-Path $outDir 'rtwh_lod.obj'
$lodCbObj = Join-Path $outDir 'rtwh_lod_cb.obj'
$engineObj = Join-Path $outDir 'rtwh_engine.obj'
$thunkObj = Join-Path $outDir 'dxgi_thunks.obj'
$dll = Join-Path $outDir 'dxgi.dll'
$lib = Join-Path $outDir 'dxgi.lib'

$steps = @()
$steps += 'call "' + $vcvars + '" >nul'
$steps += 'cd /d "' + $outDir + '"'

# MinHook static objects.
$mhObjects = @()
foreach ($src in @('src\buffer.c', 'src\hook.c', 'src\trampoline.c', 'src\hde\hde32.c', 'src\hde\hde64.c')) {
    $srcPath = Join-Path $mhDir $src
    $name = [IO.Path]::GetFileNameWithoutExtension($src)
    $o = Join-Path $outDir ("mh_" + $name + ".obj")
    $mhObjects += $o
    $steps += 'cl /nologo /O2 /W3 /D_CRT_SECURE_NO_WARNINGS /DMH_STATIC /I"' + (Join-Path $mhDir 'include') + '" /I"' + (Join-Path $mhDir 'src') + '" /c "' + $srcPath + '" /Fo:"' + $o + '"'
}

# Proxy thunks + C++ + vendored meshoptimizer.
$steps += $meshoptSteps
$steps += 'ml64 /nologo /c "' + $proxyAsm + '" /Fo:"' + $thunkObj + '"'
$steps += 'cl /nologo /std:c++20 /W4 /O2 /EHsc /DUNICODE /D_UNICODE /c "' + $proxyCpp + '" /Fo:"' + $obj + '"'
$steps += 'cl /nologo /std:c++20 /W4 /O2 /EHsc /DUNICODE /D_UNICODE /DMH_STATIC /I"' + (Join-Path $mhDir 'include') + '" /I"' + $outDir + '" /c "' + $hooksCpp + '" /Fo:"' + $hooksObj + '"'
$steps += 'cl /nologo /std:c++20 /W4 /O2 /EHsc /I"' + $here + '" /c "' + (Join-Path $here 'rtwh_lod.cpp') + '" /Fo:"' + $lodObj + '"'
$steps += 'cl /nologo /std:c++20 /W4 /O2 /EHsc /I"' + $here + '" /c "' + (Join-Path $here 'rtwh_lod_cb.cpp') + '" /Fo:"' + $lodCbObj + '"'
$steps += 'cl /nologo /std:c++20 /W4 /O2 /EHsc /DMH_STATIC /I"' + (Join-Path $mhDir 'include') + '" /I"' + $outDir + '" /c "' + (Join-Path $here 'rtwh_engine.cpp') + '" /Fo:"' + $engineObj + '"'

# Link the single dxgi.dll.
$linkInputs = @($obj, $hooksObj, $lodObj, $lodCbObj, $engineObj, $thunkObj) + $mhObjects + $meshoptObjects
$linkObjs = ($linkInputs | ForEach-Object { '"' + $_ + '"' }) -join ' '
$steps += 'link /nologo /DLL /DEF:"' + $proxyDef + '" /OUT:"' + $dll + '" /IMPLIB:"' + $lib + '" ' + $linkObjs + ' kernel32.lib user32.lib d3d12.lib'

# Smoke harness (DXGI forwarding).
$steps += 'cl /nologo /std:c++20 /W4 /O2 /EHsc /DUNICODE /D_UNICODE "' + $harnessCpp + '" /Fo:"' + (Join-Path $outDir 'proxy_smoke.obj') + '" /Fe:"' + (Join-Path $outDir 'proxy_smoke.exe') + '"'

# Run from a temporary batch file so long paths do not hit cmd.exe's command-line length limit.
$bat = Join-Path $outDir 'build_proxy.bat'
$batLines = @('@echo off') + ($steps | ForEach-Object { $_ + ' || exit /b 1' })
[System.IO.File]::WriteAllLines($bat, $batLines, [System.Text.Encoding]::Default)
& cmd.exe /d /c "$bat"
if ($LASTEXITCODE -ne 0) { throw "proxy build failed ($LASTEXITCODE)" }

Write-Host "Built $dll and proxy_smoke.exe"
Get-ChildItem $outDir | Where-Object { $_.Name -match '\.(dll|exe)$' } | Select-Object Name, Length, LastWriteTime | Format-Table -AutoSize
