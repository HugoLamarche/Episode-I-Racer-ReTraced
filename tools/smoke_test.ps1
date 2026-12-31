# The release's smoke test: one EP1ReTraced run on its own (no game) goes through the 25 tracks, each from 4 views along
# its lap (its spline split equally), each view path traced (settled) then as the classic picture (the game's look):
# a picture of each and its speed (EP1ReTraced --smoke-batch). Then a report: dist\smoke\index.html, each track's
# views with a slider between the two pictures, whether it ran (crash, log errors, black pictures), and its speed,
# also added to dist\smoke_history.csv (the report shows the change since the run before, per track).
#   smoke_test.ps1                 the test (the packaged EP1ReTraced when there is one, else build\release's)
#   -Tracks 115,1                  only those tracks (models)
#   -Exe <EP1ReTraced.exe>              another EP1ReTraced; -Size WxH (1600x900)
#   -DataSet <name>                another data set (data\<name>\: its materials and looks; its own history)
# A crash: the run goes on from the next track (the crash reported on its track). The game need not run; nothing
# of the user's is touched (settings of its own, in the report's folder; no input taken: the mouse stays the user's).
param([string]$Tracks = '', [string]$Exe = '', [string]$Size = '1600x900', [string]$DataSet = '',
      [string]$Out = '')
if (-not $Out) { $Out = if ($DataSet) { "$PSScriptRoot\..\dist\smoke-$DataSet" } else { "$PSScriptRoot\..\dist\smoke" } }
$ErrorActionPreference = 'Stop'
$repo = [IO.Path]::GetFullPath("$PSScriptRoot\..")

# The 25 tracks (swe1r.cpp's trackName), in the game's order by circuit.
$all = [ordered]@{
    115 = 'Boonta Training Course'; 128 = 'Ando Prime Centrum'; 129 = 'Inferno'; 130 = "Beedo's Wild Ride";
    131 = 'Howler Gorge'; 132 = 'Andobi Mountain Run'; 133 = 'Aquilaris Classic'; 134 = 'Sunken City';
    135 = "Bumpy's Breakers"; 136 = "Scrapper's Run"; 137 = "Dethro's Revenge"; 138 = 'Abyss';
    139 = 'Baroo Coast'; 140 = 'Grabvine Gateway'; 141 = 'Fire Mountain Rally'; 142 = 'Mon Gazza Speedway';
    143 = 'Spice Mine Run'; 144 = 'Zugga Challenge'; 145 = 'Vengeance'; 148 = 'Executioner';
    231 = 'The Gauntlet'; 232 = 'Malastare 100'; 233 = 'Dug Derby'; 315 = "Sebulba's Legacy"; 1 = 'The Boonta Classic'
}
$names = @{} # (by model: an ordered dictionary's [int] would index by position)
foreach ($k in $all.Keys) { $names[[int]$k] = $all[[object]$k] }
$list = if ($Tracks) { @($Tracks -split '[,\s]+' | Where-Object { $_ } | ForEach-Object { [int]$_ }) } else { @($all.Keys | ForEach-Object { [int]$_ }) }
$Views = 4

if (-not $Exe) {
    $packaged = "$PSScriptRoot\..\dist\EP1ReTraced\ep1-retraced\app\EP1ReTraced.exe"
    $Exe = if (Test-Path $packaged) { $packaged } else { "$repo\build\release\EP1ReTraced.exe" }
}
$Exe = [IO.Path]::GetFullPath($Exe)
if (-not (Test-Path $Exe)) { throw "no EP1ReTraced at $Exe" }
$Out = [IO.Path]::GetFullPath($Out)
if (Test-Path $Out) { Get-ChildItem $Out -Force | Remove-Item -Recurse -Force } # (its contents: the folder may be open)
New-Item -ItemType Directory -Force "$Out\pictures", "$Out\logs" | Out-Null
[IO.File]::WriteAllLines("$Out\settings.ini", [string[]]@('[standalone]'))
$version = (& git -C $repo log -1 --format='%cd %h' --date=format:'%Y.%m.%d')
$started = Get-Date

# The runs: from the first track not done yet, until every one is (a crash: the next run from the track after).
$crashes = @{}
$logText = ''
for ($run = 1; $run -le $list.Count + 1; ++$run) {
    $done = @{}
    if (Test-Path "$Out\pictures\smoke.txt") {
        foreach ($l in Get-Content "$Out\pictures\smoke.txt") {
            if ($l -match '^(-?\d+) (-?\d+) (\S+)') {
                if ($Matches[3] -eq 'failed' -or ([int]$Matches[2] -eq $Views - 1 -and $Matches[3] -eq 'classic')) { $done[[int]$Matches[1]] = $true }
            }
        }
    }
    $left = @($list | Where-Object { -not $done.ContainsKey($_) -and -not $crashes.ContainsKey($_) })
    if (-not $left.Count) { break }
    $log = "$Out\logs\run$run.log"
    $argList = @('--settings', "`"$Out\settings.ini`"", '--sdr', '--size', $Size, '--smoke-batch', "`"$Out\pictures`"",
                 '--smoke-tracks', ($left -join ','))
    if ($DataSet) { $argList += @('--data-set', $DataSet) }
    Write-Host "Run $run`: $($left.Count) track(s) from $($names[$left[0]])"
    $p = Start-Process -FilePath $Exe -ArgumentList $argList -WorkingDirectory (Split-Path $Exe) -PassThru -Wait `
                       -RedirectStandardOutput $log -RedirectStandardError "$log.err"
    $logText += (Get-Content $log -Raw -ErrorAction SilentlyContinue) + "`n" + (Get-Content "$log.err" -Raw -ErrorAction SilentlyContinue) + "`n"
    if ($p.ExitCode -ne 0) {
        # The track it was on: the first one asked for and not finished.
        $finished = @{}
        foreach ($l in Get-Content "$Out\pictures\smoke.txt" -ErrorAction SilentlyContinue) {
            if ($l -match '^(-?\d+) (-?\d+) (\S+)' -and ($Matches[3] -eq 'failed' -or ([int]$Matches[2] -eq $Views - 1 -and $Matches[3] -eq 'classic'))) { $finished[[int]$Matches[1]] = $true }
        }
        $on = $left | Where-Object { -not $finished.ContainsKey($_) } | Select-Object -First 1
        if ($null -eq $on) { break }
        $crashes[[int]$on] = "EP1ReTraced stopped on it (exit code $($p.ExitCode); its log: logs\run$run.log)"
    }
}
$seconds = [math]::Round(((Get-Date) - $started).TotalSeconds)

# The log, track by track (its lines after the track's load line).
$trackLog = @{}
$current = $null
foreach ($l in ($logText -split "`r?`n")) {
    if ($l -match '^SWE1R: model (-?\d+)') { $current = [int]$Matches[1] }
    if ($null -ne $current) { if (-not $trackLog.ContainsKey($current)) { $trackLog[$current] = @() }; $trackLog[$current] += $l }
}
$upscaler = if ($logText -match 'Upscaler: ([^\r\n]+)') { $Matches[1].Trim() } else { '' }

Add-Type -AssemblyName System.Drawing
# How bright a picture is on average, and how much of it is near black (0..1 each), from a grid of its pixels.
function Measure-Picture($path) {
    $b = [Drawing.Bitmap]::FromFile($path)
    try {
        $sum = 0.0; $dark = 0; $n = 0
        for ($y = 4; $y -lt $b.Height; $y += [math]::Max(1, [int]($b.Height / 60))) {
            for ($x = 4; $x -lt $b.Width; $x += [math]::Max(1, [int]($b.Width / 80))) {
                $c = $b.GetPixel($x, $y)
                $l = (0.2126 * $c.R + 0.7152 * $c.G + 0.0722 * $c.B) / 255.0
                $sum += $l; if ($l -lt 0.02) { $dark++ }; $n++
            }
        }
        return @{ mean = $sum / $n; dark = $dark / $n }
    } finally { $b.Dispose() }
}

# The results: smoke.txt's lines ("model view kind frameMs pass=ms ..."), per track and view.
$lines = @{}
foreach ($l in Get-Content "$Out\pictures\smoke.txt" -ErrorAction SilentlyContinue) {
    $f = $l -split ' '
    if ($f.Count -lt 3) { continue }
    $key = "$($f[0])"
    if (-not $lines.ContainsKey($key)) { $lines[$key] = @() }
    $lines[$key] += , $f
}
$results = @()
foreach ($model in $list) {
    $r = [ordered]@{ model = [int]$model; name = $names[[int]$model]; problems = @(); triangles = ''; views = @() }
    if ($crashes.ContainsKey([int]$model)) { $r.problems += $crashes[[int]$model] }
    $tl = @($trackLog[[int]$model])
    if ($tl.Count -and $tl[0] -match ': (\d+) triangles') { $r.triangles = $Matches[1] }
    foreach ($m in $tl | Where-Object { $_ -match '(?i)VK_ERROR|validation error|exception|could not|failed' }) { $r.problems += $m.Trim() }
    $own = @($lines["$model"])
    foreach ($f in $own | Where-Object { $_[2] -eq 'failed' }) { $r.problems += "it did not load: $($f[3..($f.Count - 1)] -join ' ')" }
    for ($v = 0; $v -lt $Views; ++$v) {
        $view = [ordered]@{ view = $v }
        foreach ($kind in 'pathtraced', 'classic') {
            $f = $own | Where-Object { [int]$_[1] -eq $v -and $_[2] -eq $kind } | Select-Object -First 1
            if (-not $f) { continue }
            $st = [ordered]@{ frameMs = [double]$f[3] }
            foreach ($pair in $f[4..($f.Count - 1)]) { $kv = $pair -split '='; if ($kv.Count -eq 2) { $st[$kv[0]] = [double]$kv[1] } }
            $view[$kind] = $st
            $picture = "$Out\pictures\$model-$v-$kind.png"
            if (-not (Test-Path $picture)) { $r.problems += "view $($v + 1) $kind`: no picture"; continue }
            $s = Measure-Picture $picture
            if ($s.dark -gt 0.9) { $r.problems += "view $($v + 1) $kind`: the picture is black ($([math]::Round($s.dark * 100))% near black)" }
            $view["$($kind)Brightness"] = [math]::Round($s.mean, 3)
        }
        if (-not $view.Contains('pathtraced') -and -not $crashes.ContainsKey([int]$model) -and -not ($own | Where-Object { $_[2] -eq 'failed' })) {
            $r.problems += "view $($v + 1): not rendered"
        }
        $r.views += , $view
    }
    # The track's speed: its views' average.
    foreach ($kind in 'pathtraced', 'classic') {
        $vs = @($r.views | Where-Object { $_.Contains($kind) } | ForEach-Object { $_[$kind] })
        if (-not $vs.Count) { continue }
        $avg = [ordered]@{}
        foreach ($k in $vs[0].Keys) { $avg[$k] = [math]::Round((($vs | ForEach-Object { $_[$k] }) | Measure-Object -Average).Average, 3) }
        $r["$($kind)Avg"] = $avg
    }
    $r.ok = $r.problems.Count -eq 0
    $results += [pscustomobject]$r
}

# The history: a row per track, view and kind; each track's change since the run before (its views' average GPU time).
$history = if ($DataSet) { "$PSScriptRoot\..\dist\smoke_history-$DataSet.csv" } else { "$PSScriptRoot\..\dist\smoke_history.csv" }
$when = $started.ToString('yyyy-MM-dd HH:mm')
if (Test-Path $history) {
    $old = Import-Csv $history | Where-Object { $_.kind -eq 'pathtraced' }
    foreach ($r in $results) {
        $rows = @($old | Where-Object { [int]$_.model -eq $r.model })
        if (-not $rows.Count -or -not $r.pathtracedAvg) { continue }
        $last = ($rows | Sort-Object when | Select-Object -Last 1).when
        $mine = @($rows | Where-Object { $_.when -eq $last })
        $r.pathtracedAvg.beforeGpuMs = [math]::Round((($mine | ForEach-Object { [double]$_.gpuMs }) | Measure-Object -Average).Average, 3)
        $r.pathtracedAvg.beforeCommit = $mine[0].commit
    }
}
$rows = foreach ($r in $results) {
    foreach ($v in $r.views) {
        foreach ($kind in 'pathtraced', 'classic') {
            if (-not $v.Contains($kind)) { continue }
            $st = $v[$kind]
            [pscustomobject][ordered]@{ when = $when; commit = $version; model = $r.model; view = $v.view; kind = $kind
                frameMs = $st.frameMs; gpuMs = $st.total; trace = $st.trace; dlss = $st.dlss; encode = $st['ui+encode']; scene = $st.scene; upscaler = $upscaler }
        }
    }
}
if ($rows) { $rows | Export-Csv $history -NoTypeInformation -Append -Encoding UTF8 }

# The report.
$ok = @($results | Where-Object { $_.ok }).Count
$json = ConvertTo-Json @($results) -Depth 6 -Compress
$html = @'
<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>EP1ReTraced smoke test</title>
<style>
:root { --bg: #111317; --card: #1b1e24; --line: #2c313a; --text: #e6e8eb; --dim: #9aa3ad; --ok: #3fb97a; --bad: #e5534b; --accent: #6cb6ff; }
* { box-sizing: border-box; }
body { margin: 0; background: var(--bg); color: var(--text); font: 15px/1.45 system-ui, "Segoe UI", sans-serif; }
header { padding: 20px 24px 8px; } h1 { margin: 0 0 4px; font-size: 22px; } .dim { color: var(--dim); }
.bar { display: flex; flex-wrap: wrap; gap: 8px; align-items: center; padding: 8px 24px 12px; position: sticky; top: 0; background: var(--bg); z-index: 2; border-bottom: 1px solid var(--line); }
button { background: var(--card); color: var(--text); border: 1px solid var(--line); border-radius: 6px; padding: 5px 10px; font: inherit; cursor: pointer; }
button.on { border-color: var(--accent); color: var(--accent); }
main { display: grid; grid-template-columns: repeat(auto-fill, minmax(min(100%, 560px), 1fr)); gap: 16px; padding: 16px 24px 40px; }
.card { background: var(--card); border: 1px solid var(--line); border-radius: 10px; overflow: hidden; }
.card h2 { font-size: 16px; margin: 0; } .head { display: flex; justify-content: space-between; gap: 8px; padding: 10px 12px; align-items: center; flex-wrap: wrap; }
.views { display: flex; gap: 4px; } .views button { padding: 2px 9px; font-size: 13px; }
.badge { font-size: 12px; padding: 2px 8px; border-radius: 99px; white-space: nowrap; } .badge.ok { background: #1d3b2c; color: var(--ok); } .badge.bad { background: #3d1f1d; color: var(--bad); }
.cmp { position: relative; aspect-ratio: 16 / 9; background: #000; cursor: ew-resize; user-select: none; touch-action: none; }
.cmp img { position: absolute; inset: 0; width: 100%; height: 100%; object-fit: cover; pointer-events: none; }
.cmp .top { clip-path: inset(0 0 0 var(--cut)); } .cmp .line { position: absolute; top: 0; bottom: 0; left: var(--cut); width: 2px; background: #fff; box-shadow: 0 0 4px #000; }
.cmp .lbl { position: absolute; top: 8px; font-size: 12px; background: #000a; padding: 2px 6px; border-radius: 4px; } .cmp .l { left: 8px; } .cmp .r { right: 8px; }
.meta { padding: 8px 12px 12px; font-size: 13px; } .meta ul { margin: 4px 0 0; padding-left: 18px; color: var(--bad); }
.slow { color: var(--bad); } .fast { color: var(--ok); }
.perf { padding: 12px 24px 4px; overflow-x: auto; } .perf table { border-collapse: collapse; font-size: 13px; min-width: 760px; width: 100%; }
.perf th, .perf td { padding: 5px 8px; border-bottom: 1px solid var(--line); text-align: right; white-space: nowrap; } .perf th { color: var(--dim); font-weight: 600; cursor: pointer; user-select: none; }
.perf td:first-child, .perf th:first-child { text-align: left; } .perf caption { text-align: left; color: var(--dim); padding: 4px 0 8px; }
dialog { background: #000; border: 0; padding: 0; max-width: 96vw; } dialog::backdrop { background: #000c; } dialog .cmp { width: min(96vw, calc(90vh * 16 / 9)); }
</style></head><body>
<header><h1>EP1ReTraced smoke test</h1><div class="dim" id="sum"></div></header>
<div class="bar"><span class="dim">Show:</span><button data-f="all" class="on">All</button><button data-f="bad">Problems</button>
<span class="dim" style="margin-left:12px">Slider:</span><button data-s="0">Classic</button><button data-s="50" class="on">Half</button><button data-s="100">Path traced</button>
<span class="dim" style="margin-left:12px">View:</span><button data-v="0" class="on">1</button><button data-v="1">2</button><button data-v="2">3</button><button data-v="3">4</button>
<span class="dim" style="margin-left:12px">Drag a picture to compare; click to enlarge.</span></div>
<section class="perf"><table id="perf"><caption></caption><thead></thead><tbody></tbody></table></section>
<main id="grid"></main><dialog id="big"></dialog>
<script>
const R = __RESULTS__, META = __META__;
document.getElementById('sum').textContent = `${META.ok} of ${R.length} tracks without problems · data set: ${META.dataSet || 'data (the main set)'} · ${META.version} · ${META.exe} · ${META.when} · ${META.seconds} s`;
let cut = 50, filter = 'all', allView = 0;
const shown = {}; // a track's view chosen on its card
function cmp(m, v) {
  const d = document.createElement('div'); d.className = 'cmp'; d.style.setProperty('--cut', cut + '%');
  d.innerHTML = `<img src="pictures/${m}-${v}-classic.png" alt="classic"><img class="top" src="pictures/${m}-${v}-pathtraced.png" alt="path traced"><div class="line"></div><span class="lbl l">Classic</span><span class="lbl r">Path traced</span>`;
  let drag = false, moved = false;
  const at = e => { const b = d.getBoundingClientRect(); d.style.setProperty('--cut', Math.min(100, Math.max(0, (e.clientX - b.left) / b.width * 100)) + '%'); };
  d.addEventListener('pointerdown', e => { drag = true; moved = false; d.setPointerCapture(e.pointerId); });
  d.addEventListener('pointermove', e => { if (drag) { moved = true; at(e); } });
  d.addEventListener('pointerup', e => { drag = false; if (!moved && !d.closest('dialog')) open(m, v); else if (!moved) at(e); });
  return d;
}
function open(m, v) { const g = document.getElementById('big'); g.replaceChildren(cmp(m, v)); g.showModal(); }
document.getElementById('big').addEventListener('click', e => { if (e.target.id === 'big') e.target.close(); });
const fmt = v => v == null ? '-' : (+v).toFixed(2);
function change(a) {
  if (!a || a.beforeGpuMs == null || !a.total) return null;
  return (a.total - a.beforeGpuMs) / a.beforeGpuMs * 100;
}
function card(r) {
  const c = document.createElement('div'); c.className = 'card';
  const v = shown[r.model] ?? allView;
  const head = document.createElement('div'); head.className = 'head';
  head.innerHTML = `<h2>${r.name} <span class="dim">(${r.model})</span></h2>`;
  const vb = document.createElement('div'); vb.className = 'views';
  for (let i = 0; i < 4; ++i) { const b = document.createElement('button'); b.textContent = i + 1; b.title = ['The start', 'A quarter of the lap', 'Halfway', 'Three quarters'][i];
    b.className = i === v ? 'on' : ''; b.onclick = () => { shown[r.model] = i; c.replaceWith(card(r)); }; vb.appendChild(b); }
  head.appendChild(vb);
  head.insertAdjacentHTML('beforeend', `<span class="badge ${r.ok ? 'ok' : 'bad'}">${r.ok ? 'OK' : r.problems.length + ' problem' + (r.problems.length > 1 ? 's' : '')}</span>`);
  c.appendChild(head);
  c.appendChild(cmp(r.model, v));
  const vs = r.views[v] || {}, pt = vs.pathtraced || {}, cl = vs.classic || {}, avg = r.pathtracedAvg || {}, d = change(avg);
  const meta = document.createElement('div'); meta.className = 'meta';
  meta.innerHTML = `<span class="dim">View ${v + 1}: GPU ${fmt(pt.total)} ms path traced (trace ${fmt(pt.trace)}, DLSS ${fmt(pt.dlss)}, encode ${fmt(pt['ui+encode'])}), ${fmt(cl.total)} ms with the classic picture shown</span><br>` +
    `<span class="dim">The track: ${r.triangles || '?'} triangles, GPU ${fmt(avg.total)} ms on average</span>` +
    (d == null ? '' : ` <span class="${d > 5 ? 'slow' : d < -5 ? 'fast' : 'dim'}">${d >= 0 ? '+' : ''}${d.toFixed(0)}% since ${avg.beforeCommit}</span>`) +
    (r.problems.length ? '<ul>' + r.problems.map(p => `<li>${p.replace(/</g, '&lt;')}</li>`).join('') + '</ul>' : '');
  c.appendChild(meta);
  return c;
}
function draw() {
  const g = document.getElementById('grid'); g.replaceChildren();
  for (const r of R) if (filter !== 'bad' || !r.ok) g.appendChild(card(r));
}
const on = (sel, b) => document.querySelectorAll(sel).forEach(x => x.classList.toggle('on', x === b));
document.querySelectorAll('[data-f]').forEach(b => b.onclick = () => { filter = b.dataset.f; on('[data-f]', b); draw(); });
document.querySelectorAll('[data-s]').forEach(b => b.onclick = () => { cut = 100 - +b.dataset.s; on('[data-s]', b); draw(); });
document.querySelectorAll('[data-v]').forEach(b => b.onclick = () => { allView = +b.dataset.v; for (const k in shown) delete shown[k]; on('[data-v]', b); draw(); });
// The speed table: a row per track (its 4 views' average, path traced), sortable; the slowest fifth in red.
const A = r => r.pathtracedAvg || {};
const cols = [['Track', r => r.name], ['GPU ms', r => A(r).total], ['Slowest view', r => Math.max(...r.views.map(v => v.pathtraced?.total ?? 0)) || null],
  ['Trace', r => A(r).trace], ['DLSS', r => A(r).dlss], ['Encode', r => A(r)['ui+encode']], ['Since last', r => change(A(r))],
  ['Classic shown', r => r.classicAvg?.total], ['Triangles', r => +r.triangles || null]];
let sortBy = 1, sortDown = true;
function table() {
  const t = document.getElementById('perf'), gpus = R.map(r => A(r).total).filter(v => v != null).sort((a, b) => b - a);
  const slow = gpus.length > 3 ? gpus[Math.floor(gpus.length * 0.2)] : Infinity;
  t.querySelector('caption').textContent = `GPU time, path traced, each track's 4 views averaged (about a second each, so roughly; the frame rate is the display's)` +
    (META.upscaler ? ' · ' + META.upscaler : '') + ' · history: ' + META.history;
  t.querySelector('thead').innerHTML = '<tr>' + cols.map((c, i) => `<th data-i="${i}">${c[0]}${i === sortBy ? (sortDown ? ' ▾' : ' ▴') : ''}</th>`).join('') + '</tr>';
  const rows = [...R].sort((a, b) => { const x = cols[sortBy][1](a), y = cols[sortBy][1](b);
    if (x == null) return 1; if (y == null) return -1; const c = typeof x === 'string' ? x.localeCompare(y) : x - y; return sortDown ? -c : c; });
  t.querySelector('tbody').innerHTML = rows.map(r => '<tr>' + cols.map((c, i) => { const v = c[1](r);
    const cls = i === 1 && v != null && v >= slow ? 'slow' : i === 6 && v != null ? (v > 5 ? 'slow' : v < -5 ? 'fast' : '') : '';
    const text = v == null ? '-' : i === 0 ? v : i === 8 ? Math.round(v) : i === 6 ? (v >= 0 ? '+' : '') + v.toFixed(0) + '%' : v.toFixed(2);
    return `<td class="${cls}">${text}</td>`; }).join('') + '</tr>').join('');
  t.querySelectorAll('th').forEach(h => h.onclick = () => { const i = +h.dataset.i; sortDown = i === sortBy ? !sortDown : i !== 0; sortBy = i; table(); });
}
table();
draw();
</script></body></html>
'@
$meta = @{ ok = $ok; dataSet = $DataSet; version = $version; exe = $Exe; when = $when; seconds = $seconds; upscaler = $upscaler
           history = [IO.Path]::GetFullPath($history) } | ConvertTo-Json -Compress
$html = $html.Replace('__RESULTS__', $json).Replace('__META__', $meta)
[IO.File]::WriteAllText("$Out\index.html", $html, [Text.UTF8Encoding]::new($false))
"$ok of $($results.Count) tracks without problems ($seconds s). Report: $Out\index.html"
if ($ok -ne $results.Count) { exit 1 }
