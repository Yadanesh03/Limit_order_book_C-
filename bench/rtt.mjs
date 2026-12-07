// Compares order round-trip latency with the server's two polling modes.
// Starts its own servers (simulator off) and alternates between the modes.
//
//   node bench/rtt.mjs [build dir]
import { spawn, spawnSync } from 'node:child_process';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const ROUNDS = 7;
const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const dir = path.resolve(process.argv[2] ?? path.join(root, 'build'));
const bin = (n) => path.join(dir, process.platform === 'win32' ? `${n}.exe` : n);
const MODES = [{ name: 'blocking (default)', args: [] }, { name: '--busy-poll', args: ['--busy-poll'] }];
let port = 19000 + Math.floor(Math.random() * 900);

async function measure(args) {
  port++;
  const server = spawn(bin('lob_server'), ['--port', String(port), '--no-sim', '--web', path.join(root, 'web'), ...args],
    { stdio: ['ignore', 'pipe', 'inherit'] });
  const gone = new Promise((res) => server.once('exit', res));
  try {
    await new Promise((res, rej) => {
      server.once('error', rej);
      server.once('exit', (c) => rej(new Error(`server exited with ${c}`)));
      server.stdout.on('data', (d) => { if (String(d).includes('listening')) res(); });
    });
    const r = spawnSync(bin('lob_rtt_bench'), [String(port)], { encoding: 'utf8' });
    if (r.status !== 0) throw new Error(r.error?.message ?? r.stderr);
    return Object.fromEntries([...r.stdout.matchAll(/^(\w+)\s+p50 (\S+) p99 (\S+) p99\.9 (\S+) max (\S+)/gm)]
      .map((m) => [m[1], m.slice(2).map(Number)]));
  } finally {
    server.kill();
    await gone;
  }
}

const median = (v) => [...v].sort((a, b) => a - b)[v.length >> 1];
for (const m of MODES) m.runs = [];
for (let r = 0; r < ROUNDS; r++) for (const m of MODES) m.runs.push(await measure(m.args));

console.log(`Order round trip over loopback TCP, microseconds (median of ${ROUNDS} runs, 20,000 orders each)`);
console.log(`  ${'server mode'.padEnd(20)} ${'op'.padEnd(7)}${['p50', '(min-max)', 'p99', 'p99.9', 'worst max'].map((h) => h.padStart(13)).join('')}`);
for (const m of MODES) {
  for (const op of ['ADD', 'CANCEL']) {
    const col = (i) => m.runs.map((x) => x[op][i]);
    const p50 = col(0);
    console.log(`  ${m.name.padEnd(20)} ${op.padEnd(7)}${[median(p50).toFixed(1), `(${Math.min(...p50).toFixed(1)}-${Math.max(...p50).toFixed(1)})`,
      median(col(1)).toFixed(1), median(col(2)).toFixed(1), Math.max(...col(3)).toFixed(0)].map((v) => v.padStart(13)).join('')}`);
  }
}
