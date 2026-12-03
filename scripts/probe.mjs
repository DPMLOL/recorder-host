// Records ~9 s through the host, then prints the mean luma of each segment (16 = black).
//   node scripts/probe.mjs <out dir> <method: 1 = DXGI/BitBlt | 2 = WGC> [monitor | window]
// The game stand-in is the window in front when the probe starts (your terminal): the screen is shown only
// while it stays in front, and `window` captures that window alone.
// Env: HOST_EXE (default build\obs-install\bin\64bit\recorder-host.exe), FFMPEG (default: ffmpeg on PATH),
//      PROBE_EXPECT=black to require black segments (e.g. focus moved away for the whole run),
//      PROBE_SECONDS to record longer than 9 s (time to alt-tab by hand), PROBE_ENCODER to pick the encoder.
import { execFileSync, spawn, spawnSync } from 'node:child_process';
import { mkdirSync, readdirSync } from 'node:fs';
import { join, resolve } from 'node:path';

const [dir, method = '1', source = 'monitor'] = process.argv.slice(2);
if (!dir || !['monitor', 'window'].includes(source)) {
  console.error('usage: node scripts/probe.mjs <out dir> <1 | 2> [monitor | window]');
  process.exit(1);
}
const outDir = resolve(dir);
mkdirSync(outDir, { recursive: true });
const exe = process.env.HOST_EXE ?? resolve(import.meta.dirname, '../build/obs-install/bin/64bit/recorder-host.exe');
const ffmpeg = process.env.FFMPEG ?? 'ffmpeg';
const expectBlack = process.env.PROBE_EXPECT === 'black';
const seconds = Number(process.env.PROBE_SECONDS ?? 9);

// Foreground window as {hwnd, window}: window in OBS's title:class:exe form, ':' escaped as #3A.
const ps = `
[Console]::OutputEncoding = [Text.Encoding]::UTF8
Add-Type @'
using System; using System.Text; using System.Runtime.InteropServices;
public static class Fg {
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassName(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern int GetWindowThreadProcessId(IntPtr h, out int pid);
}
'@
$h = [Fg]::GetForegroundWindow(); $t = New-Object Text.StringBuilder 512; $c = New-Object Text.StringBuilder 256
[void][Fg]::GetWindowText($h, $t, 512); [void][Fg]::GetClassName($h, $c, 256); $p = 0; [void][Fg]::GetWindowThreadProcessId($h, [ref]$p)
$exe = (Get-Process -Id $p).ProcessName + '.exe'
$e = { param($s) $s -replace '#', '#22' -replace ':', '#3A' }
@{ hwnd = $h.ToInt64(); window = (& $e $t.ToString()) + ':' + (& $e $c.ToString()) + ':' + (& $e $exe) } | ConvertTo-Json -Compress`;
const fg = JSON.parse(execFileSync('powershell', ['-NoProfile', '-Command', ps], { encoding: 'utf8' }));
console.log('game stand-in', JSON.stringify(fg));

const t0 = Date.now();
const h = spawn(exe, [], { env: { ...process.env, RECORDER_HOST_DEBUG: '1' } });
const send = (o) => h.stdin.write(JSON.stringify(o) + '\n');
h.stdout.on('data', (d) => {
  for (const l of d.toString().split('\n')) {
    if (!l.trim()) continue;
    if (!/"segment"|"progress"|"levels"|"anchor"/.test(l)) console.log(((Date.now() - t0) / 1000).toFixed(2), 'OUT', l.slice(0, 300));
    if (l.includes('"ready"')) {
      send({
        cmd: 'start',
        id: 1,
        output: { segments: { directory: outDir, prefix: 'seg', seconds: 2 } },
        video: { source, method: Number(method), hwnd: fg.hwnd, window: fg.window, width: 1920, height: 1080, fps: 60, bitrateKbps: 12000, encoder: process.env.PROBE_ENCODER },
        audio: [],
      });
    }
  }
});
h.stderr.on('data', (d) => {
  for (const l of d.toString().split('\n')) {
    if (/dupl|monitor|window-capture|adapter|dxgi|wgc|winrt|error|warn/i.test(l)) console.log('ERR', l.slice(0, 240));
  }
});
setTimeout(() => send({ cmd: 'stop', id: 2 }), seconds * 1000);
setTimeout(() => send({ cmd: 'shutdown' }), (seconds + 3) * 1000);
h.on('exit', (code) => {
  console.log('host exit', code);
  const segments = readdirSync(outDir).filter((n) => n.startsWith('seg')).sort();
  if (!segments.length) {
    console.error('FAIL: no segment written');
    process.exit(1);
  }
  let wrong = 0;
  for (const f of segments) {
    const r = spawnSync(ffmpeg, ['-hide_banner', '-i', join(outDir, f), '-vf', 'signalstats,metadata=print', '-f', 'null', '-'], { encoding: 'utf8' });
    if (r.error) {
      console.error(`FAIL: cannot run ffmpeg (${ffmpeg}): ${r.error.message}`);
      process.exit(1);
    }
    const yavg = [...(r.stderr ?? '').matchAll(/YAVG=([\d.]+)/g)].map((m) => Number(m[1]));
    const mean = yavg.length ? yavg.reduce((a, b) => a + b, 0) / yavg.length : NaN;
    const ymax = Math.max(...[...(r.stderr ?? '').matchAll(/YMAX=([\d.]+)/g)].map((m) => Number(m[1])));
    console.log(`${f}: ${yavg.length} frames, mean YAVG ${mean.toFixed(1)}, YMAX ${ymax}`);
    const black = mean < 17;
    if (!yavg.length || black !== expectBlack) wrong++;
  }
  if (code !== 0 || wrong) {
    console.error(code !== 0 ? 'FAIL: host exited with an error' : `FAIL: ${wrong} segment(s) not ${expectBlack ? 'black' : 'showing an image'}`);
    process.exit(1);
  }
  console.log('PASS');
});
