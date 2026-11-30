// Records ~9 s of the desktop through the host, then prints the mean luma of each segment (16 = black).
//   node scripts/probe.mjs <out dir> <method: 1 = DXGI | 2 = WGC>
// Env: HOST_EXE (default build\obs-install\bin\64bit\recorder-host.exe), FFMPEG (default: ffmpeg on PATH)
import { spawn, spawnSync } from 'node:child_process';
import { mkdirSync, readdirSync } from 'node:fs';
import { join, resolve } from 'node:path';

const [dir, method = '1'] = process.argv.slice(2);
if (!dir) {
  console.error('usage: node scripts/probe.mjs <out dir> <1 = DXGI | 2 = WGC>');
  process.exit(1);
}
const outDir = resolve(dir);
mkdirSync(outDir, { recursive: true });
const exe = process.env.HOST_EXE ?? resolve(import.meta.dirname, '../build/obs-install/bin/64bit/recorder-host.exe');
const ffmpeg = process.env.FFMPEG ?? 'ffmpeg';

const h = spawn(exe, [], { env: { ...process.env, RECORDER_HOST_DEBUG: '1' } });
const send = (o) => h.stdin.write(JSON.stringify(o) + '\n');
h.stdout.on('data', (d) => {
  for (const l of d.toString().split('\n')) {
    if (!l.trim()) continue;
    if (!/"segment"|"progress"|"levels"/.test(l)) console.log('OUT', l.slice(0, 300));
    if (l.includes('"ready"')) {
      send({
        cmd: 'start',
        id: 1,
        output: { segments: { directory: outDir, prefix: 'seg', seconds: 2 } },
        video: { source: 'monitor', method: Number(method), width: 1920, height: 1080, fps: 60, bitrateKbps: 12000 },
        audio: [],
      });
    }
  }
});
h.stderr.on('data', (d) => {
  for (const l of d.toString().split('\n')) {
    if (/dupl|monitor|adapter|dxgi|wgc|winrt|error|warn|output \d/i.test(l)) console.log('ERR', l.slice(0, 240));
  }
});
setTimeout(() => send({ cmd: 'stop', id: 2 }), 9000);
setTimeout(() => send({ cmd: 'shutdown' }), 12000);
h.on('exit', (code) => {
  console.log('host exit', code);
  let black = 0;
  for (const f of readdirSync(outDir).filter((n) => n.startsWith('seg')).sort()) {
    const r = spawnSync(ffmpeg, ['-hide_banner', '-i', join(outDir, f), '-vf', 'signalstats,metadata=print:key=lavfi.signalstats.YAVG', '-f', 'null', '-'], { encoding: 'utf8' });
    const yavg = [...(r.stderr ?? '').matchAll(/YAVG=([\d.]+)/g)].map((m) => Number(m[1]));
    const mean = yavg.length ? (yavg.reduce((a, b) => a + b, 0) / yavg.length).toFixed(1) : 'n/a';
    console.log(`${f}: ${yavg.length} frames, mean YAVG ${mean}`);
    if (!yavg.length || Number(mean) < 17) black++;
  }
  if (code !== 0 || black) {
    console.error(code !== 0 ? 'FAIL: host exited with an error' : `FAIL: ${black} black or empty segment(s)`);
    process.exit(1);
  }
  console.log('PASS');
});
