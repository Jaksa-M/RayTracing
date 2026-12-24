# Runs the Editor benchmark for every combination of scene, BVH method, device (CPU/GPU), BVH width and camera view, Repeats times.
# Every run is a separate Editor process, so runs don't affect each other. All results are appended to one CSV file.
# Build Editor in Release first. Examples (from the repository folder):
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1 -Repeats 10 -Devices gpu -Scenes crytek_sponza
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1 -Widths 2,4
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1 -LeafSizes 1,2,4,8,16
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1 -AdaptiveLeaves off,on -TraversalCosts 0.125,0.5,1,2
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1 -NearestFirst on,off
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1 -NearestFirst on,off -SkipBehindHit on,off
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1 -Devices cpu -Widths 4,8 -NodeLayouts aos,soa
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1 -Devices cpu -NodeLayouts aos,aos_ptr
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1 -Devices cpu -LeafTriangles indexed,packed
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1 -Devices cpu -Widths 4,8 -NodeAlign default,64
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1 -NodeOrders dfs,bfs,random
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1 -Devices cpu -Widths 4,8 -NodeLayouts aos,soa -BoxTests scalar,simd
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1 -Devices cpu -RenderModes pixel,wavefront
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1 -Devices cpu -RenderModes wavefront -RaySorts none,octant,morton,both -SortCameraRays off,on
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1 -Devices cpu -RenderModes wavefront -RaySorts none,octant,morton,both -Compare ray-sort
#   powershell -ExecutionPolicy Bypass -File Scripts\run_benchmarks.ps1 -DryRun
# -Compare measures all values of one setting in one Editor process, in turns (CPU only), because the CPU speed of separate
# processes can differ by more than the effect that is measured. Frames are split into -Rounds turns per value.
param(
    [int]$Repeats = 5,
    [int]$Frames = 100,
    [int]$Warmup = 10,
    [int]$Bounces = 3,
    [int]$Width = 1024,
    [int]$Height = 768,
    [string[]]$Methods = @("midpoint", "sah", "binned_sah"),
    [string[]]$Devices = @("cpu", "gpu"),
    [string[]]$Widths = @("2", "4", "8"), # children per BLAS node
    [string[]]$LeafSizes = @("2"), # max triangles in one BLAS leaf
    [string[]]$AdaptiveLeaves = @("off"), # "on" stops SAH splitting when a leaf is cheaper (midpoint runs only with "off")
    [string[]]$TraversalCosts = @("1"),   # SAH node costs used with adaptive leaves "on", "off" always runs with 1
    [string[]]$NearestFirst = @("on"),    # "off" visits children in stored order instead of nearest first
    [string[]]$SkipBehindHit = @("on"),   # "off" also visits boxes that are behind the closest hit so far
    [string[]]$NodeLayouts = @("aos"),    # "soa" stores BVH4/BVH8 child boxes as one array per coordinate, "aos_ptr" finds children by address (CPU only)
    [string[]]$NodeAlign = @("default"),  # "64" starts BVH4/BVH8 node arrays at a cache line boundary (CPU only)
    [string[]]$NodeOrders = @("dfs"),     # order of BLAS nodes in memory: dfs (build order), bfs (level by level), random (CPU and GPU)
    [string[]]$LeafTriangles = @("indexed"), # "packed" stores the triangle vertices of every leaf next to each other (CPU only)
    [string[]]$BoxTests = @("scalar"),   # "simd" tests all child boxes of a node at once with SSE/AVX (CPU BVH4/BVH8 only)
    [string[]]$RenderModes = @("pixel"), # "wavefront" traces one bounce of all pixels at a time instead of whole pixel paths (CPU only)
    [string[]]$RaySorts = @("none"),     # wavefront only: rays of every bounce sorted by octant of direction, Morton code of origin, or both
    [string[]]$SortCameraRays = @("off"), # wavefront with sorting only: "on" sorts the camera rays too
    [string]$Compare = "",     # setting measured in one process (CPU runs only): method, bvh-width, max-leaf, nearest-first, skip-behind-hit,
                               # node-layout, node-align, leaf-triangles, node-order, box-test, render-mode, ray-sort, sort-camera-rays
    [int]$Rounds = 5,          # with -Compare: turns per value, Frames must be a multiple of it
    [string[]]$Scenes = @(),   # names from the $scene_list below, empty means all
    [int]$MaxAttempts = 3,     # a failed run (crash, error) is started again, at most this many times in total
    [int]$TimeoutMinutes = 30, # a run that takes longer is stopped and counts as failed
    [string]$Out = "",         # CSV file, default is Benchmarks\results.csv
    [switch]$DryRun            # only print the runs, don't start them
)

# Scenes to benchmark. Obj is relative to the Editor folder. Views are camera preset names saved in the Editor,
# empty Views means the initial camera of the scene. Example: Views = @("crytek_1", "crytek_2", "crytek_3")
$scene_list = @(
    @{ Name = "dabrovic_sponza"; Obj = "../Resources/sponza/sponza.obj";        Scale = 1.0;  Views = @() },
    @{ Name = "crytek_sponza";   Obj = "../Resources/crytek_sponza/sponza.obj"; Scale = 0.01; Views = @() }
)

$ErrorActionPreference = "Stop"
$invariant = [Globalization.CultureInfo]::InvariantCulture # numbers always with "." (Serbian Windows would write 0,01)

# "-Devices cpu,gpu" given through -File arrives as one string "cpu,gpu", so it is split here
$Methods = @($Methods -split ",")
$Devices = @($Devices -split ",")
$Widths = @($Widths -split ",")
$LeafSizes = @($LeafSizes -split ",")
$AdaptiveLeaves = @($AdaptiveLeaves -split ",")
$TraversalCosts = @($TraversalCosts -split ",")
$NearestFirst = @($NearestFirst -split ",")
$SkipBehindHit = @($SkipBehindHit -split ",")
$NodeLayouts = @($NodeLayouts -split ",")
$NodeAlign = @($NodeAlign -split ",")
$NodeOrders = @($NodeOrders -split ",")
$LeafTriangles = @($LeafTriangles -split ",")
$BoxTests = @($BoxTests -split ",")
$RenderModes = @($RenderModes -split ",")
$RaySorts = @($RaySorts -split ",")
$SortCameraRays = @($SortCameraRays -split ",")
$Scenes = @($Scenes -split "," | Where-Object { $_ -ne "" })

$root = Split-Path -Parent $PSScriptRoot
$editor_dir = Join-Path $root "Editor"
$exe = Join-Path $root "x64\Release\Editor.exe" # Visual Studio builds into the solution folder
$presets_file = Join-Path $root "Cameras\saved_presets.txt"
if ($Out -eq "") { $Out = Join-Path $root "Benchmarks\results.csv" }
elseif (-not [IO.Path]::IsPathRooted($Out)) { $Out = Join-Path (Get-Location) $Out }
$log_dir = Join-Path $root ("Benchmarks\logs\" + (Get-Date -Format "yyyy-MM-dd_HH-mm-ss"))

# ---------- Checks before starting, so a long run doesn't fail in the middle ----------
$problems = @()
if (-not (Test-Path $exe)) { $problems += "Editor.exe not found: $exe (build Editor in Release)" }
foreach ($m in $Methods) { if ($m -notin @("midpoint", "sah", "binned_sah")) { $problems += "Unknown method '$m' (midpoint, sah, binned_sah)" } }
foreach ($d in $Devices) { if ($d -notin @("cpu", "gpu")) { $problems += "Unknown device '$d' (cpu, gpu)" } }
foreach ($w in $Widths) { if ($w -notin @("2", "4", "8")) { $problems += "Unknown BVH width '$w' (2, 4, 8)" } }
foreach ($l in $LeafSizes) { if ($l -notmatch "^[1-9][0-9]*$") { $problems += "Wrong leaf size '$l' (whole number, at least 1)" } }
foreach ($a in $AdaptiveLeaves) { if ($a -notin @("off", "on")) { $problems += "Unknown adaptive leaves value '$a' (off, on)" } }
foreach ($c in $TraversalCosts) { if ($c -notmatch "^[0-9]+(\.[0-9]+)?$") { $problems += "Wrong traversal cost '$c' (number like 0.5)" } }
foreach ($n in $NearestFirst) { if ($n -notin @("on", "off")) { $problems += "Unknown nearest first value '$n' (on, off)" } }
foreach ($s in $SkipBehindHit) { if ($s -notin @("on", "off")) { $problems += "Unknown skip behind hit value '$s' (on, off)" } }
foreach ($l in $NodeLayouts) { if ($l -notin @("aos", "soa", "aos_ptr")) { $problems += "Unknown node layout '$l' (aos, soa, aos_ptr)" } }
foreach ($a in $NodeAlign) { if ($a -notin @("default", "64")) { $problems += "Unknown node align '$a' (default, 64)" } }
foreach ($o in $NodeOrders) { if ($o -notin @("dfs", "bfs", "random")) { $problems += "Unknown node order '$o' (dfs, bfs, random)" } }
foreach ($l in $LeafTriangles) { if ($l -notin @("indexed", "packed")) { $problems += "Unknown leaf triangles value '$l' (indexed, packed)" } }
foreach ($b in $BoxTests) { if ($b -notin @("scalar", "simd")) { $problems += "Unknown box test '$b' (scalar, simd)" } }
foreach ($m in $RenderModes) { if ($m -notin @("pixel", "wavefront")) { $problems += "Unknown render mode '$m' (pixel, wavefront)" } }
foreach ($s in $RaySorts) { if ($s -notin @("none", "octant", "morton", "both")) { $problems += "Unknown ray sort '$s' (none, octant, morton, both)" } }
foreach ($c in $SortCameraRays) { if ($c -notin @("off", "on")) { $problems += "Unknown sort camera rays value '$c' (off, on)" } }

# -Compare setting -> field of a run in the list below
$compare_fields = [ordered]@{ "method" = "Method"; "bvh-width" = "Width"; "max-leaf" = "Leaf"; "nearest-first" = "Nearest"; "skip-behind-hit" = "Skip";
                              "node-layout" = "Layout"; "node-align" = "Align"; "leaf-triangles" = "LeafTriangles"; "node-order" = "Order";
                              "box-test" = "BoxTest"; "render-mode" = "RenderMode"; "ray-sort" = "RaySort"; "sort-camera-rays" = "SortCamera" }
if ($Compare -ne "") {
    if (-not $compare_fields.Contains($Compare)) { $problems += "Unknown compare setting '$Compare' (" + ($compare_fields.Keys -join ", ") + ")" }
    if ($Rounds -lt 1 -or $Frames % $Rounds -ne 0) { $problems += "Frames ($Frames) must be a multiple of Rounds ($Rounds)" }
    if ($Warmup -lt 1) { $problems += "Compare needs at least 1 warmup frame" }
}

# Leaf rules: "off" once with node cost 1, "on" once for every node cost
$leaf_rules = @()
foreach ($a in $AdaptiveLeaves) {
    if ($a -eq "off") { $leaf_rules += [pscustomobject]@{ Adaptive = "off"; Cost = "1" } }
    else { foreach ($c in $TraversalCosts) { $leaf_rules += [pscustomobject]@{ Adaptive = "on"; Cost = $c } } }
}

# Ray sorting of wavefront runs: "none" once, every other sort once for every camera rays value
$sort_setups = @()
foreach ($s in $RaySorts) {
    if ($s -eq "none") { $sort_setups += [pscustomobject]@{ Sort = "none"; Camera = "off" } }
    else { foreach ($c in $SortCameraRays) { $sort_setups += [pscustomobject]@{ Sort = $s; Camera = $c } } }
}
$no_sort = @([pscustomobject]@{ Sort = "none"; Camera = "off" })

$selected_scenes = @($scene_list | Where-Object { $Scenes.Count -eq 0 -or $_.Name -in $Scenes })
foreach ($s in $Scenes) { if ($s -notin $scene_list.Name) { $problems += "Unknown scene '$s' (" + ($scene_list.Name -join ", ") + ")" } }

$preset_names = @()
if (Test-Path $presets_file) {
    $preset_names = @(Get-Content $presets_file | Where-Object { $_ -match "^Name " } | ForEach-Object { $_.Substring(5) })
}
foreach ($scene in $selected_scenes) {
    if (-not (Test-Path (Join-Path $editor_dir $scene.Obj))) { $problems += "OBJ file not found: $($scene.Obj)" }
    foreach ($view in $scene.Views) {
        if ($view -notin $preset_names) { $problems += "Camera preset '$view' of $($scene.Name) not found in $presets_file" }
    }
}
if ($problems.Count -gt 0) {
    $problems | ForEach-Object { Write-Host "ERROR: $_" -ForegroundColor Red }
    exit 1
}

# Warn if code was changed after Editor.exe was built, the results would be from old code
$exe_time = (Get-Item $exe).LastWriteTime
$newer = @(Get-ChildItem (Join-Path $root "Renderer"), $editor_dir -Recurse -Include *.cpp, *.h | Where-Object { $_.LastWriteTime -gt $exe_time })
if ($newer.Count -gt 0) {
    Write-Host "WARNING: $($newer.Count) source file(s) changed after Editor.exe was built (e.g. $($newer[0].Name)). Rebuild Release?" -ForegroundColor Yellow
}

# ---------- List of runs ----------
# Repeat is the outer loop, so every combination is measured at different times (PC getting warm affects all of them equally)
$runs = @()
for ($r = 1; $r -le $Repeats; $r++) {
    foreach ($scene in $selected_scenes) {
        $views = @($scene.Views)
        if ($views.Count -eq 0) { $views = @("") }
        foreach ($method in $Methods) {
            foreach ($device in $Devices) {
                foreach ($bvh_width in $Widths) {
                    # Node layout and align change only CPU BVH4/BVH8 (BVH2 has AoS and AoS with pointers), other runs use the defaults
                    $layouts = if ($device -eq "gpu") { @("aos") }
                                elseif ($bvh_width -eq "2") { @($NodeLayouts | ForEach-Object { if ($_ -eq "soa") { "aos" } else { $_ } } | Select-Object -Unique) }
                                else { $NodeLayouts }
                    $aligns = if ($device -eq "gpu" -or $bvh_width -eq "2") { @("default") } else { $NodeAlign }
                    $leaf_modes = if ($device -eq "gpu") { @("indexed") } else { $LeafTriangles } # GPU has its own format
                    $box_tests = if ($device -eq "gpu" -or $bvh_width -eq "2") { @("scalar") } else { $BoxTests } # SIMD only for CPU BVH4/BVH8
                    $render_modes = if ($device -eq "gpu") { @("pixel") } else { $RenderModes }
                    foreach ($leaf_size in $LeafSizes) {
                        foreach ($rule in $leaf_rules) {
                            if ($method -eq "midpoint" -and $rule.Adaptive -eq "on") { continue } # midpoint has no adaptive leaves
                            foreach ($nearest in $NearestFirst) {
                                foreach ($skip in $SkipBehindHit) {
                                    foreach ($layout in $layouts) {
                                        # Align 64 has no effect on pointer nodes, so they run only with the default
                                        $layout_aligns = if ($layout -eq "aos_ptr") { @("default") } else { $aligns }
                                        foreach ($align in $layout_aligns) {
                                            foreach ($leaf_mode in $leaf_modes) {
                                                foreach ($order in $NodeOrders) {
                                                    foreach ($box_test in $box_tests) {
                                                        foreach ($render_mode in $render_modes) {
                                                            $sorts = if ($render_mode -eq "wavefront") { $sort_setups } else { $no_sort } # only wavefront sorts rays
                                                            foreach ($sort in $sorts) {
                                                                foreach ($view in $views) {
                                                                    $runs += [pscustomobject]@{ Repeat = $r; Scene = $scene; Method = $method; Device = $device; Width = $bvh_width;
                                                                                                Leaf = $leaf_size; Adaptive = $rule.Adaptive; Cost = $rule.Cost; Nearest = $nearest;
                                                                                                Skip = $skip; Layout = $layout; Align = $align; LeafTriangles = $leaf_mode;
                                                                                                Order = $order; BoxTest = $box_test; RenderMode = $render_mode;
                                                                                                RaySort = $sort.Sort; SortCamera = $sort.Camera; View = $view }
                                                                }
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

# -Compare: CPU runs that differ only in the compared setting become one run that measures all its values in turns
if ($Compare -ne "") {
    $field = $compare_fields[$Compare]
    $key_fields = @("Repeat", "Method", "Device", "Width", "Leaf", "Adaptive", "Cost", "Nearest", "Skip", "Layout", "Align", "LeafTriangles",
                    "Order", "BoxTest", "RenderMode", "RaySort", "SortCamera", "View") | Where-Object { $_ -ne $field }
    $grouped = @()
    $groups = @{} # key -> run in $grouped
    foreach ($run in $runs) {
        if ($run.Device -ne "cpu") { $grouped += $run; continue } # GPU times are stable between processes, so GPU runs stay separate
        $key = $run.Scene.Name + "|" + (($key_fields | ForEach-Object { $run.$_ }) -join "|")
        if ($groups.ContainsKey($key)) { $groups[$key].CompareValues += $run.$field }
        else {
            $first = $run.PSObject.Copy()
            $first | Add-Member -NotePropertyName CompareValues -NotePropertyValue @($run.$field)
            $groups[$key] = $first
            $grouped += $first
        }
    }
    $runs = $grouped
}

function Get-RunLabel($run) {
    $view_name = if ($run.View -eq "") { "initial" } else { $run.View }
    $adaptive = if ($run.Adaptive -eq "on") { " adaptive cost$($run.Cost)" } else { "" }
    $nearest = if ($run.Nearest -eq "off") { " unordered" } else { "" }
    $skip = if ($run.Skip -eq "off") { " noskip" } else { "" }
    $layout = if ($run.Layout -ne "aos") { " $($run.Layout)" } else { "" }
    $align = if ($run.Align -eq "64") { " align64" } else { "" }
    $packed = if ($run.LeafTriangles -eq "packed") { " packed" } else { "" }
    $order = if ($run.Order -ne "dfs") { " $($run.Order)" } else { "" }
    $simd = if ($run.BoxTest -eq "simd") { " simd" } else { "" }
    $wave = if ($run.RenderMode -eq "wavefront") { " wavefront" } else { "" }
    if ($run.RaySort -ne "none") { $wave += " sort-$($run.RaySort)" + $(if ($run.SortCamera -eq "on") { "+camera" } else { "" }) }
    $label = "{0} {1} {2} bvh{3} leaf{4}{5}{6}{7}{8}{9}{10}{11}{12}{13} {14} repeat {15}" -f $run.Scene.Name, $run.Method, $run.Device, $run.Width, $run.Leaf, $adaptive,
                                                                                              $nearest, $skip, $layout, $align, $packed, $order, $simd, $wave, $view_name, $run.Repeat
    if ($run.PSObject.Properties["CompareValues"]) { $label += " compare $Compare " + ($run.CompareValues -join "/") } # other fields show the first value
    return $label
}

function Get-RowCount($run) {
    if ($run.PSObject.Properties["CompareValues"]) { return $run.CompareValues.Count }
    return 1
}

Write-Host "Benchmark: $($runs.Count) runs, $Frames frames (+$Warmup warmup), ${Width}x${Height}, $Bounces bounces"
if ($Compare -ne "") { Write-Host "Compare: $Compare in one process (CPU), $Rounds rounds of $($Frames / $Rounds) frames (+$Warmup warmup) per value" }
Write-Host "Results: $Out"
if ($DryRun) {
    for ($i = 0; $i -lt $runs.Count; $i++) { Write-Host ("[{0}/{1}] {2}" -f ($i + 1), $runs.Count, (Get-RunLabel $runs[$i])) }
    exit 0
}
Write-Host "Logs: $log_dir"
New-Item -ItemType Directory -Force $log_dir | Out-Null

function Get-LineCount($path) {
    if (Test-Path $path) { return @(Get-Content $path).Count }
    return 0
}

# ---------- Running ----------
$failed = @()
$total_time = [Diagnostics.Stopwatch]::StartNew()
for ($i = 0; $i -lt $runs.Count; $i++) {
    $run = $runs[$i]
    $label = Get-RunLabel $run

    $arguments = "--benchmark --obj `"$($run.Scene.Obj)`" --scale $($run.Scene.Scale.ToString($invariant))" +
                 " --method $($run.Method) --device $($run.Device) --bvh-width $($run.Width) --width $Width --height $Height --bounces $Bounces" +
                 " --max-leaf $($run.Leaf) --adaptive-leaves $($run.Adaptive) --traversal-cost $($run.Cost) --nearest-first $($run.Nearest)" +
                 " --skip-behind-hit $($run.Skip) --node-layout $($run.Layout) --node-align $($run.Align) --leaf-triangles $($run.LeafTriangles) --node-order $($run.Order)" +
                 " --box-test $($run.BoxTest) --render-mode $($run.RenderMode) --ray-sort $($run.RaySort) --sort-camera-rays $($run.SortCamera)" +
                 " --warmup $Warmup --frames $Frames --out `"$Out`""
    if ($run.View -ne "") { $arguments += " --view `"$($run.View)`"" }
    if ($run.PSObject.Properties["CompareValues"]) { $arguments += " --compare $Compare=$($run.CompareValues -join ',') --rounds $Rounds" }
    $rows = Get-RowCount $run

    $ok = $false
    for ($attempt = 1; $attempt -le $MaxAttempts -and -not $ok; $attempt++) {
        Write-Host ("[{0}/{1}] {2} (attempt {3}) ... " -f ($i + 1), $runs.Count, $label, $attempt) -NoNewline
        $log = Join-Path $log_dir ("{0:D4}_{1}_attempt{2}" -f ($i + 1), ($label -replace " ", "_"), $attempt)
        $lines_before = Get-LineCount $Out
        $run_time = [Diagnostics.Stopwatch]::StartNew()

        $p = Start-Process -FilePath $exe -ArgumentList $arguments -WorkingDirectory $editor_dir -PassThru `
                           -RedirectStandardOutput "$log.out.txt" -RedirectStandardError "$log.err.txt"
        $null = $p.Handle # without this PowerShell loses the exit code
        if ($p.WaitForExit($TimeoutMinutes * 60 * 1000)) { $result = "exit code $($p.ExitCode)" }
        else {
            Stop-Process -Id $p.Id -Force
            $result = "timeout after $TimeoutMinutes min"
        }

        # Success means the Editor wrote its rows (even if it crashed afterwards while closing)
        $new_rows = (Get-LineCount $Out) - $lines_before
        if ($lines_before -eq 0 -and $new_rows -gt 0) { $new_rows-- } # header of a new file
        if ($new_rows -ge $rows) {
            $ok = $true
            Write-Host ("ok ({0:N0} s)" -f $run_time.Elapsed.TotalSeconds) -ForegroundColor Green
        } else {
            Write-Host "FAILED ($result), log: $log.err.txt" -ForegroundColor Red
            if ($new_rows -gt 0) { Write-Host "  $new_rows of $rows rows were written before it failed, remove them from the CSV" -ForegroundColor Yellow }
        }
    }
    if (-not $ok) { $failed += $label }
}

Write-Host ("Done in {0:N1} min: {1} of {2} runs ok" -f $total_time.Elapsed.TotalMinutes, ($runs.Count - $failed.Count), $runs.Count)
if ($failed.Count -gt 0) {
    Write-Host "Failed runs (after $MaxAttempts attempts):" -ForegroundColor Red
    $failed | ForEach-Object { Write-Host "  $_" -ForegroundColor Red }
    exit 1
}
exit 0
