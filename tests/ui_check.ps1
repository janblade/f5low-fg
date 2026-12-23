# UI composition of the own generator (UI modes 2 .. 5), on the GPU, through the XeFG API (tests\repro_test.cpp, REPRO_UI*):
#   G1  mode 1 is bit for bit the plain interpolation (and, with -BaseDll, bit for bit an older DLL's), SDR and HDR10; every mode runs
#       and generates; a mode whose texture is withheld generates nothing and says why; AUTO resolves as Intel's does
#   G2  the composite is right in every generated picture (tests\ui_check.py: the UI sharp and in place, no tint outside it), at x3 and
#       at a low base rate, 15 fps x5 = 75 fps shown (the real case: each generated picture is ~13 ms apart, 4 of them per game frame)
#   G4  GPU cost per generated picture of modes 3 / 4 / 5 against mode 1 with the same tags (2560x1440, x5)
# Needs build\repro_test.exe (tests\build_repro_test.ps1), Python with numpy, and a free GPU. Not part of CI (no GPU, no Intel library).
#   powershell -File tests\ui_check.ps1 -IntelLib "<OptiScaler-style folder>\libxess_fg.dll" [-Dll build\f5low.dll] [-BaseDll <older f5low.dll>]
#                                       [-SkipCost] [-SkipLowRate] [-Out <folder>]
# libxell.dll next to the library is handed to repro_test. The pictures are not kept in the repository (they come from the player's own
# Intel library). Exit code 0 = PASS.
param([Parameter(Mandatory)][string]$IntelLib, [string]$Dll = 'build\f5low.dll', [string]$BaseDll = '', [string]$Out = '',
      [switch]$SkipCost, [switch]$SkipLowRate)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$exe = Join-Path $root 'build\repro_test.exe'
if (-not (Test-Path $exe)) { throw 'build\repro_test.exe missing: run tests\build_repro_test.ps1' }
$dll = (Resolve-Path (Join-Path $root $Dll)).Path
$base = if ($BaseDll) { (Resolve-Path $BaseDll).Path } else { '' }
$lib = (Resolve-Path $IntelLib).Path
$xell = Join-Path (Split-Path -Parent $lib) 'libxell.dll'
$check = Join-Path $root 'tests\ui_check.py'
if (-not $Out) { $Out = Join-Path $root 'build\ui_check' }
New-Item -ItemType Directory -Force $Out | Out-Null
$names = 'F5LOW_GENERATOR', 'XEFG_CUDA_INTEL_LIBRARY', 'REPRO_BAR', 'REPRO_ON', 'REPRO_OFF', 'REPRO_INTERP', 'XEFG_CUDA_LOG', 'XEFG_CUDA_PATH',
          'XEFG_CUDA_DUMP_SHOWN', 'XEFG_CUDA_DUMP_FRAME', 'REPRO_MVSCALE', 'REPRO_FPS', 'REPRO_UI', 'REPRO_UI_TAGS', 'REPRO_UI_DRAW',
          'REPRO_UI_STRAIGHT', 'REPRO_UI_DUMP', 'REPRO_HDR', 'REPRO_W', 'REPRO_H', 'XEFG_CUDA_PROF', 'XEFG_CUDA_PACELOG'
$fail = 0
function Note([string]$s) { Write-Host $s }
function Bad([string]$s) { $script:fail++; Write-Host "FAIL: $s" }

# One run of repro_test against $d: $env = extra environment, $case = the base environment of the case. Returns hashes of the shown pictures,
# the "presented N" of the last frame, the exit code, and the DLL's log text.
function Run([string]$d, [hashtable]$case, [hashtable]$extra, [string]$dllPath = $dll) {
    Remove-Item $d -Recurse -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force $d | Out-Null
    $log = Join-Path (Split-Path -Parent $dllPath) 'f5low.log'
    $fbLog = if ($env:LOCALAPPDATA) { Join-Path $env:LOCALAPPDATA 'f5low\f5low.log' } else { '' }
    Remove-Item $log -ErrorAction SilentlyContinue
    if ($fbLog) { Remove-Item $fbLog -ErrorAction SilentlyContinue }
    $v = @{ F5LOW_GENERATOR = 'own'; XEFG_CUDA_INTEL_LIBRARY = $lib; REPRO_BAR = '1'; XEFG_CUDA_LOG = '1'; XEFG_CUDA_PATH = 'd3d12'
            XEFG_CUDA_DUMP_SHOWN = "$d\s"; XEFG_CUDA_DUMP_FRAME = '77'; REPRO_MVSCALE = '8' }
    foreach ($k in $case.Keys) { $v[$k] = $case[$k] }
    foreach ($k in $extra.Keys) { $v[$k] = $extra[$k] }
    foreach ($k in $names) { Remove-Item "env:$k" -ErrorAction SilentlyContinue }
    foreach ($k in $v.Keys) { Set-Item "env:$k" $v[$k] }
    $p = Start-Process -FilePath $exe -ArgumentList "`"$dllPath`"", "`"$xell`"" -NoNewWindow -PassThru -RedirectStandardOutput "$d\out.txt" -RedirectStandardError "$d\err.txt"
    $null = $p.Handle
    if (-not $p.WaitForExit(180000)) { throw "$d still running after 180 s (left alone)" }
    $p.WaitForExit()
    foreach ($k in $names) { Remove-Item "env:$k" -ErrorAction SilentlyContinue }
    if (Test-Path $log) { Copy-Item $log "$d\f5low.log" -Force } elseif ($fbLog -and (Test-Path $fbLog)) { Copy-Item $fbLog "$d\f5low.log" -Force }
    $hashes = (Get-ChildItem $d -Filter 's.k*.bin' | Sort-Object Name | ForEach-Object { (Get-FileHash $_.FullName -Algorithm SHA256).Hash.Substring(0, 12) }) -join ' '
    $pres = (Select-String -Path "$d\out.txt" -Pattern 'frame \d+: presented (\d+), frame generation on (\d)' | Select-Object -Last 1)
    [pscustomobject]@{ Dir = $d; Exit = $p.ExitCode; Hashes = $hashes; Presented = $(if ($pres) { [int]$pres.Matches[0].Groups[1].Value } else { -1 })
                       Log = $(if (Test-Path "$d\f5low.log") { Get-Content "$d\f5low.log" -Raw } else { '' }) }
}

# ---- the two cases: x3 at full speed, and 15 fps x5 (the tester's RDR2: base 15 fps under V-Sync 75 Hz) -----------------------------
$cases = @(@{ Name = 'x3'; Gens = 2; Env = @{ REPRO_OFF = '60'; REPRO_ON = '360'; REPRO_INTERP = '2' } },
           @{ Name = 'hdr'; Gens = 2; Hdr = $true; Env = @{ REPRO_OFF = '60'; REPRO_ON = '360'; REPRO_INTERP = '2'; REPRO_HDR = '1' } })
if (-not $SkipLowRate) { $cases += @{ Name = 'x5low'; Gens = 4; Env = @{ REPRO_OFF = '30'; REPRO_ON = '120'; REPRO_INTERP = '4'; REPRO_FPS = '15'; XEFG_CUDA_PACELOG = '1' } } }
foreach ($c in $cases) {
    $n = $c.Name; $g = $c.Gens; $d = Join-Path $Out $n
    Note "== case $n ($g generated pictures per game frame)"
    $runs = @{}
    # clean: no UI drawn, composition on in mode 1 (an R10G10B10A2 picture is widened from the 8-bit scene in this form only)
    $runs.clean = Run "$d\clean" $c.Env @{ REPRO_UI = '1'; REPRO_UI_DRAW = '0' }
    $runs.plain = Run "$d\plain" $c.Env @{}
    $runs.baked = Run "$d\baked" $c.Env @{ REPRO_UI_DRAW = '1' }
    foreach ($m in 1..5) { $runs["m$m"] = Run "$d\m$m" $c.Env @{ REPRO_UI = "$m"; REPRO_UI_DUMP = "$d\ui" } }
    $runs.m3s = Run "$d\m3s" $c.Env @{ REPRO_UI = '3'; REPRO_UI_STRAIGHT = '1'; REPRO_UI_DUMP = "$d\ui_s" }
    $runs.m5s = Run "$d\m5s" $c.Env @{ REPRO_UI = '5'; REPRO_UI_STRAIGHT = '1' }
    foreach ($k in $runs.Keys) {
        $r = $runs[$k]
        if ($r.Exit -ne 0 -or $r.Presented -ne ($g + 1)) { Bad "$n $k : exit $($r.Exit), presented $($r.Presented) (want $($g + 1))" }
        if ($r.Log -match 'pack lacks the UI inputs') { Bad "$n $k : the log says the pack lacks the UI inputs" }
    }
    # G1: mode 1 with composition on = the plain interpolation; the UI modes name their mode in the DLL's log
    if ($runs.m1.Hashes -ne $runs.baked.Hashes) { Bad "$n : mode 1 is not the plain interpolation" } else { Note "  mode 1 = plain interpolation, bit for bit" }
    foreach ($m in 2..5) {
        if ($runs["m$m"].Log -notmatch "UI mode $m composition 1") { Bad "$n m$m : the DLL's build line does not show UI mode $m composition 1" }
    }
    if ($base) {
        $bc = Run "$d\base_plain" $c.Env @{} $base
        $bb = Run "$d\base_baked" $c.Env @{ REPRO_UI_DRAW = '1' } $base
        if ($bc.Hashes -ne $runs.plain.Hashes -or $bb.Hashes -ne $runs.baked.Hashes) { Bad "$n : differs from the baseline DLL" } else { Note "  = the baseline DLL's, bit for bit (the test's own picture, and with the UI drawn in)" }
    }
    # a required tag withheld: nothing generated, the reason logged (UiMode 0)
    foreach ($f in @(@('f_m3_h', '3', 'h', 'a UI texture'), @('f_m3_u', '3', 'u', 'HUD-less colour'), @('f_m3_none', '3', '-', 'HUD-less colour and a UI texture'),
                     @('f_m2_h', '2', 'h', 'a UI texture'), @('f_m4_u', '4', 'u', 'HUD-less colour'), @('f_m5_h', '5', 'h', 'a UI texture'))) {
        if ($n -ne 'x3') { continue }
        $r = Run "$d\$($f[0])" $c.Env @{ REPRO_UI = $f[1]; REPRO_UI_TAGS = $f[2] }
        # the DLL logs the reason once, at the first frame without the tag (before frame generation is on, so it may name both textures)
        $ok = $r.Exit -eq 0 -and $r.Presented -eq 1 -and $r.Log.Contains("UI mode $($f[1]) needs ")
        if ($ok) { Note ("  {0}: no generated pictures, the log says why (UI mode {1} needs ...)" -f $f[0], $f[1]) } else { Bad "$($f[0]) : exit $($r.Exit) presented $($r.Presented) (want 1) or the reason is not logged" }
    }
    # AUTO (0) picks the mode by what is tagged: hu -> 3, h -> 4, u -> 2, none -> 1
    if ($n -eq 'x3') {
        foreach ($a in @(@('hu', 'm3'), @('h', 'm4'), @('u', 'm2'), @('-', 'm1'))) {
            $r = Run "$d\auto_$($a[0])" $c.Env @{ REPRO_UI = '0'; REPRO_UI_TAGS = $a[0] }
            if ($r.Hashes -eq $runs[$a[1]].Hashes -and $r.Presented -eq ($g + 1)) { Note "  AUTO with tags '$($a[0])' = $($a[1]), bit for bit" } else { Bad "AUTO with tags '$($a[0])' is not $($a[1])" }
        }
    }
    # G2
    $res = & python -I $check $d --gens $g $(if ($c.Hdr) { '--hdr' })
    $res | ForEach-Object { Note $_ }
    if ($LASTEXITCODE -ne 0) { Bad "$n : composite check" }
    if ($n -eq 'x5low') {
        $pp = (& python -I $check --pace "$d\m3\f5low.log")
        Note "  rate (mode 3, second half of the run): $pp"
        if ($pp -match 'shown_fps=([\d.]+) app_fps=([\d.]+)') {
            if ([double]$Matches[1] -lt 70 -or [double]$Matches[1] -gt 80 -or [double]$Matches[2] -lt 14 -or [double]$Matches[2] -gt 16) { Bad "x5low : not 15 game / 75 shown fps" }
        } else { Bad 'x5low : no pace lines' }
    }
}

# ---- G4: GPU cost per generated picture, 2560x1440, x5, as fast as the GPU lets the test run; mode 1 with the same tags is the reference
# (the cost of the network depends a little on the picture, so mode 1 gets the tags the mode under test gets)
if (-not $SkipCost) {
    Note '== G4 cost per generated picture (ms, 2560x1440, x5; head = once per game frame, tail = per generated picture)'
    $cc = @{ REPRO_W = '2560'; REPRO_H = '1440'; REPRO_INTERP = '4'; REPRO_OFF = '30'; REPRO_ON = '300'; XEFG_CUDA_PROF = '1' }
    $rows = @(@('m1hu', '1', 'hu'), @('m3', '3', 'hu'), @('m1h', '1', 'h'), @('m4', '4', 'h'), @('m5', '5', 'hu'))
    $tail = @{}; $head = @{}
    foreach ($row in $rows) { $tail[$row[0]] = @(); $head[$row[0]] = @() }
    for ($rep = 0; $rep -lt 3; ++$rep) {
        foreach ($row in $rows) {
            $r = Run "$Out\cost\$($row[0])_$rep" $cc @{ REPRO_UI = $row[1]; REPRO_UI_TAGS = $row[2] }
            $pr = (& python -I $check --prof "$($r.Dir)\f5low.log")
            if ($pr -match 'head ([\d.]+) tail ([\d.]+)') { $head[$row[0]] += [double]$Matches[1]; $tail[$row[0]] += [double]$Matches[2] } else { Bad "cost $($row[0]) : no Prof line" }
        }
    }
    $med = { param($a) $s = @($a | Sort-Object); if ($s.Count) { $s[[int][math]::Floor(($s.Count - 1) / 2)] } else { [double]::NaN } }
    foreach ($row in $rows) { Note ("  {0,-5} head {1:N2}  tail {2:N2}   (medians of {3})" -f $row[0], (& $med $head[$row[0]]), (& $med $tail[$row[0]]), $tail[$row[0]].Count) }
    foreach ($pair in @(@('m3', 'm1hu'), @('m5', 'm1hu'), @('m4', 'm1h'))) {
        $dt = (& $med $tail[$pair[0]]) - (& $med $tail[$pair[1]])
        $dh = (& $med $head[$pair[0]]) - (& $med $head[$pair[1]])
        Note ("  {0} over {1}: tail {2:+0.000;-0.000} ms per generated picture ({3:+0.000;-0.000} ms per game frame at x5), head {4:+0.000;-0.000} ms per game frame" -f $pair[0], $pair[1], $dt, (4 * $dt), $dh)
        if ($dt -gt 0.1) { Bad "cost: $($pair[0]) is more than 0.1 ms over $($pair[1]) per generated picture" }
    }
}

if ($fail) { "FAIL ($fail)"; exit 1 }
'PASS'
