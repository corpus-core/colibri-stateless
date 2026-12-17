#!/usr/bin/env node
/**
 * ZK guest-rotation migration check.
 *
 * Sends POST /proof requests to one or more provers, simulating clients of different
 * versions and sync states, and checks the `sync_data` section of every answer:
 *
 *  - A client below `--min-zk` asking for a ZK proof must NOT receive `ZKSyncData`
 *    (it pins the previous VK_PROGRAM_HASH and would reject the proof). It must get
 *    light client sync data or no sync data at all.
 *  - A request without `zk_proof` must never receive `ZKSyncData`.
 *  - With `--expect-zk`, a client at or above `--min-zk` with an empty state must
 *    receive `ZKSyncData` (a proof of the new guest exists on that prover).
 *
 * The client state (`c4`) is built like the verifier builds it: an empty state sends no
 * `c4`, a known period sends `0x01 || uint32_le(period)`.
 *
 * Optionally (`--verify-with <version>=<module path>`) every answer for an empty client
 * of that version is also verified with that version's colibri package, using an empty
 * in-memory storage. This runs the real verifier of an old release against the new
 * prover, including its own checkpointz bootstrap when no sync data was sent.
 *
 * Usage:
 *   node test/zk_migration_check.mjs --prover https://mainnet.colibri-proof.tech \
 *       [--prover http://localhost:8090] [--chain mainnet|sepolia|gnosis|<chainId>] \
 *       [--versions 3.0.3,3.2.4,3.2.5] [--min-zk 3.2.5] \
 *       [--states empty,0,1,10,20] [--period <current period>] \
 *       [--method eth_getBlockByNumber] [--params '["latest",false]'] \
 *       [--expect-zk] [--no-std] [--verify-with 3.2.4=/tmp/c4-3.2.4/node_modules/@corpus-core/colibri-stateless]
 *       [--config migration.json]
 *
 * `--states`: `empty` is a fresh client; a number N means the client knows period
 * `current - N` only. Pick one N beyond the weak subjectivity period (mainnet/sepolia:
 * 3682 epochs, about 14 periods; gnosis: 1500 epochs, about 3 periods), where the prover
 * answers with ZK or a CheckpointProof anchor instead of plain light client updates. `--config` reads the same options from a JSON file
 * (`{"prover":[...],"versions":[...],"states":[...],"verifyWith":{"3.2.4":"path"}}`).
 *
 * Exit code: 0 when every check passed, 1 otherwise.
 */

import * as fs from 'node:fs';
import { pathToFileURL } from 'node:url';

// ---------------------------------------------------------------------------
// Chain parameters (only used to derive the current sync committee period)
// ---------------------------------------------------------------------------

const CHAINS = {
  mainnet: { chainId: 1, genesis: 1606824023, secondsPerSlot: 12, slotsPerPeriod: 32 * 256 },
  sepolia: { chainId: 11155111, genesis: 1655733600, secondsPerSlot: 12, slotsPerPeriod: 32 * 256 },
  gnosis: { chainId: 100, genesis: 1638993340, secondsPerSlot: 5, slotsPerPeriod: 16 * 512 },
};

// C4_ETH_REQUEST_SYNCDATA_UNION selectors (src/chains/eth/ssz/verify_types.c)
const SYNC_NAMES = ['none', 'LCSyncData', 'ZKSyncData', 'ArbSignerSyncData'];
const SYNC_ZK = 2;
// C4_ETH_SYNCDATA_BOOTSTRAP_UNION selectors
const BOOTSTRAP_NAMES = ['none', 'DenebBootstrap', 'ElectraBootstrap', 'CheckpointProof', 'GloasBootstrap'];

// ---------------------------------------------------------------------------
// Arguments
// ---------------------------------------------------------------------------

function parseArgs(argv) {
  const opts = {
    prover: [],
    chain: 'mainnet',
    versions: ['3.0.3', '3.2.4', '3.2.5'],
    minZk: '3.2.5',
    states: ['empty', '0', '1', '10', '20'],
    period: null,
    method: 'eth_getBlockByNumber',
    params: '["latest",false]',
    expectZk: false,
    std: true,
    verifyWith: {},
    timeout: 120_000,
  };
  const list = (v) => v.split(',').map((s) => s.trim()).filter(Boolean);
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    const next = () => {
      if (i + 1 >= argv.length) throw new Error(`missing value for ${a}`);
      return argv[++i];
    };
    switch (a) {
      case '--config': Object.assign(opts, readConfig(next())); break;
      case '--prover': opts.prover.push(...list(next())); break;
      case '--chain': opts.chain = next(); break;
      case '--versions': opts.versions = list(next()); break;
      case '--min-zk': opts.minZk = next(); break;
      case '--states': opts.states = list(next()); break;
      case '--period': opts.period = Number(next()); break;
      case '--method': opts.method = next(); break;
      case '--params': opts.params = next(); break;
      case '--expect-zk': opts.expectZk = true; break;
      case '--no-std': opts.std = false; break;
      case '--timeout': opts.timeout = Number(next()); break;
      case '--verify-with': {
        const [v, p] = next().split('=');
        if (!v || !p) throw new Error('--verify-with expects <version>=<module path>');
        opts.verifyWith[v] = p;
        break;
      }
      case '-h':
      case '--help':
        console.log(fs.readFileSync(new URL(import.meta.url)).toString().split('*/')[0]);
        process.exit(0);
      default:
        throw new Error(`unknown argument ${a}`);
    }
  }
  if (!opts.prover.length) throw new Error('at least one --prover is required');
  return opts;
}

function readConfig(file) {
  const cfg = JSON.parse(fs.readFileSync(file, 'utf8'));
  const out = {};
  for (const k of ['prover', 'chain', 'versions', 'minZk', 'states', 'period', 'method', 'expectZk', 'std', 'verifyWith', 'timeout'])
    if (cfg[k] !== undefined) out[k] = cfg[k];
  if (cfg.params !== undefined) out.params = typeof cfg.params === 'string' ? cfg.params : JSON.stringify(cfg.params);
  if (out.states) out.states = out.states.map(String);
  return out;
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/** Packs `major.minor.patch` like `c4_version_number`. */
function versionNumber(v) {
  const [maj, min, pat] = v.replace(/^v/, '').split('.').map((x) => parseInt(x, 10) || 0);
  return ((maj & 0xff) << 16) | ((min & 0xff) << 8) | (pat & 0xff);
}

function chainParams(chain) {
  if (CHAINS[chain]) return CHAINS[chain];
  const byId = Object.values(CHAINS).find((c) => String(c.chainId) === String(chain));
  if (byId) return byId;
  throw new Error(`unknown chain ${chain}: use mainnet, sepolia, gnosis or pass --period`);
}

function currentPeriod(params) {
  const slot = Math.floor((Date.now() / 1000 - params.genesis) / params.secondsPerSlot);
  return Math.floor(slot / params.slotsPerPeriod);
}

/** Client state as `c4_state_deserialize` reads it: status 1 (periods) + uint32 LE periods. */
function clientState(state, period) {
  if (state === 'empty') return null;
  const p = period - Number(state);
  const buf = Buffer.alloc(5);
  buf[0] = 1;
  buf.writeUInt32LE(p, 1);
  return '0x' + buf.toString('hex');
}

const u32 = (b, o) => b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] * 2 ** 24);

/**
 * Reads the `sync_data` union of a `C4Request`:
 * fixed part = version(4) + offsets of data, proof, sync_data (4 bytes each).
 */
function inspectSyncData(bytes) {
  if (bytes.length < 16) throw new Error(`response too short (${bytes.length} bytes)`);
  const off = u32(bytes, 12);
  if (off > bytes.length) throw new Error('sync_data offset out of range');
  if (off === bytes.length) return { selector: 0, name: 'none', size: 0 };
  const selector = bytes[off];
  const body = bytes.subarray(off + 1);
  const info = { selector, name: SYNC_NAMES[selector] ?? `unknown(${selector})`, size: body.length };
  if (selector === 1 && body.length >= 8) {
    // ETH_LC_SYNCDATA: bootstrap (union) + update (list of unions)
    const bOff = u32(body, 0);
    const uOff = u32(body, 4);
    info.bootstrap = bOff < uOff ? (BOOTSTRAP_NAMES[body[bOff]] ?? `unknown(${body[bOff]})`) : 'none';
    info.updates = uOff < body.length ? u32(body, uOff) / 4 : 0;
  }
  return info;
}

function describe(info) {
  if (info.selector === 1) return `LCSyncData(bootstrap=${info.bootstrap}, updates=${info.updates})`;
  if (info.selector === 0) return 'none';
  return `${info.name} (${info.size} bytes)`;
}

async function requestProof(prover, body, timeout) {
  const res = await fetch(prover.replace(/\/+$/, '') + '/proof', {
    method: 'POST',
    headers: { 'Content-Type': 'application/json', Accept: 'application/octet-stream' },
    body: JSON.stringify(body),
    signal: AbortSignal.timeout(timeout),
  });
  const data = new Uint8Array(await res.arrayBuffer());
  if (!res.ok) throw new Error(`HTTP ${res.status}: ${Buffer.from(data).toString('utf8').slice(0, 300)}`);
  return data;
}

function memoryStorage() {
  const map = new Map();
  return {
    get: (key) => map.get(key) ?? null,
    set: (key, value) => map.set(key, new Uint8Array(value)),
    del: (key) => map.delete(key),
  };
}

const verifierModules = {};
async function verifyWith(modulePath, opts, chainId, prover, zk, proof) {
  if (!verifierModules[modulePath]) {
    const url = fs.existsSync(modulePath) && fs.statSync(modulePath).isDirectory()
      ? pathToFileURL(modulePath + '/index.node.js').href
      : pathToFileURL(modulePath).href;
    verifierModules[modulePath] = await import(url);
  }
  const Colibri = verifierModules[modulePath].default;
  Colibri.register_storage?.(memoryStorage());
  const client = new Colibri({ chainId, prover: [prover], zk_proof: zk });
  return client.verifyProof(opts.method, JSON.parse(opts.params), proof);
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

async function main() {
  const opts = parseArgs(process.argv.slice(2));
  const params = opts.period == null ? chainParams(opts.chain) : null;
  const period = opts.period ?? currentPeriod(params);
  const chainId = (CHAINS[opts.chain] ?? { chainId: Number(opts.chain) }).chainId;
  const minZk = versionNumber(opts.minZk);

  console.log(`chain=${opts.chain} period=${period} min-zk=${opts.minZk} method=${opts.method} ${opts.params}`);
  const results = [];

  for (const prover of opts.prover) {
    for (const version of opts.versions) {
      for (const state of opts.states) {
        for (const zk of opts.std ? [true, false] : [true]) {
          const c4 = clientState(state, period);
          const body = { method: opts.method, params: JSON.parse(opts.params), version: versionNumber(version) };
          if (c4) body.c4 = c4;
          if (zk) body.zk_proof = true;
          const label = `${prover} v${version} state=${state === 'empty' ? 'empty' : `P-${state}`} ${zk ? 'zk ' : 'std'}`;
          const row = { label, ok: true, notes: [] };
          try {
            const proof = await requestProof(prover, body, opts.timeout);
            const info = inspectSyncData(proof);
            row.sync = describe(info);
            const isZk = info.selector === SYNC_ZK;
            const accepts = versionNumber(version) >= minZk;
            if (isZk && !zk) { row.ok = false; row.notes.push('ZKSyncData without zk_proof'); }
            if (isZk && zk && !accepts) { row.ok = false; row.notes.push(`ZKSyncData sent to a client below ${opts.minZk}`); }
            if (!isZk && zk && accepts && state === 'empty' && opts.expectZk) { row.ok = false; row.notes.push('expected ZKSyncData for an empty client'); }
            if (state === 'empty' && opts.verifyWith[version]) {
              try {
                await verifyWith(opts.verifyWith[version], opts, chainId, prover, zk, proof);
                row.notes.push('verified');
              } catch (e) {
                row.ok = false;
                row.notes.push(`verify failed: ${e.message}`);
              }
            }
          } catch (e) {
            row.ok = false;
            row.sync = 'request failed';
            row.notes.push(e.message);
          }
          results.push(row);
          console.log(`${row.ok ? 'PASS' : 'FAIL'}  ${label}  ->  ${row.sync}${row.notes.length ? '  [' + row.notes.join('; ') + ']' : ''}`);
        }
      }
    }
  }

  const failed = results.filter((r) => !r.ok).length;
  console.log(`\n${results.length - failed}/${results.length} passed`);
  process.exit(failed ? 1 : 0);
}

main().catch((e) => {
  console.error(e.message);
  process.exit(1);
});
