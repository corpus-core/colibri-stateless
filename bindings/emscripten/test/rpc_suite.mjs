// Shared RPC/proof fixture suite, executed against both the WASM runtime
// (rpc.test.mjs) and the native Node.js addon (native.test.mjs).

import assert from 'node:assert';
import * as fs from 'node:fs';
import { inspect } from 'node:util';
import { fileURLToPath } from 'node:url';
import { dirname, join } from 'node:path';

const __dirname = dirname(fileURLToPath(import.meta.url));
export const testdir = join(__dirname, '../../../test/data');

// node:assert inspects AssertionError.actual/expected with depth 2, so nested
// RPC fields collapse to `[Object]`. Compare ourselves and report only the
// differing paths, with color, and without attaching the full trees.
const MISSING = Symbol('missing');
const useColor = !process.env.NO_COLOR && process.env.FORCE_COLOR !== '0';
const paint = (code, text) => useColor ? `\x1b[${code}m${text}\x1b[0m` : text;

function inspectVal(value) {
    if (value === MISSING) return paint('2', '(missing)');
    return inspect(value, {
        depth: Infinity,
        colors: useColor,
        compact: true,
        breakLength: 100,
        maxStringLength: 200,
        maxArrayLength: 20,
    });
}

function isPlainObject(value) {
    return value !== null && typeof value === 'object' && !Array.isArray(value) && !ArrayBuffer.isView(value);
}

function collectDiffs(actual, expected, path, diffs) {
    if (Object.is(actual, expected)) return;

    if (isPlainObject(actual) && isPlainObject(expected)) {
        const keys = new Set([...Object.keys(actual), ...Object.keys(expected)]);
        for (const key of keys) {
            const next = path ? `${path}.${key}` : key;
            const aHas = Object.hasOwn(actual, key);
            const eHas = Object.hasOwn(expected, key);
            if (!aHas) diffs.push({ path: next, actual: MISSING, expected: expected[key] });
            else if (!eHas) diffs.push({ path: next, actual: actual[key], expected: MISSING });
            else collectDiffs(actual[key], expected[key], next, diffs);
        }
        return;
    }

    if (Array.isArray(actual) && Array.isArray(expected)) {
        const n = Math.max(actual.length, expected.length);
        for (let i = 0; i < n; i++) {
            const next = path ? `${path}[${i}]` : `[${i}]`;
            if (i >= actual.length) diffs.push({ path: next, actual: MISSING, expected: expected[i] });
            else if (i >= expected.length) diffs.push({ path: next, actual: actual[i], expected: MISSING });
            else collectDiffs(actual[i], expected[i], next, diffs);
        }
        return;
    }

    diffs.push({ path: path || '(root)', actual, expected });
}

function assertDeepEqual(actual, expected, message) {
    const diffs = [];
    collectDiffs(actual, expected, '', diffs);
    if (diffs.length === 0) return;

    const lines = [`${message} (${diffs.length} difference${diffs.length === 1 ? '' : 's'})`, ''];
    for (const diff of diffs) {
        lines.push(`  ${paint('1;36', diff.path)}`);
        lines.push(`    ${paint('31', 'actual:  ')} ${inspectVal(diff.actual)}`);
        lines.push(`    ${paint('32', 'expected:')} ${inspectVal(diff.expected)}`);
        lines.push('');
    }

    // A plain Error keeps node:test from re-inspecting the full trees (depth 2
    // -> `[Object]`) and from appending a `+ undefined / - undefined` assert diff.
    const err = new Error(lines.join('\n'));
    err.name = 'AssertionError';
    Error.captureStackTrace(err, assertDeepEqual);
    throw err;
}

function create_cache(dir) {
    return {
        cacheable(req) {
            return true;
        },
        get(req) {
            let name = ''
            if (req.url) {
                // Mirror `c4_req_mockname` in src/util/state.c: cache-friendly proof URLs of the
                // form `proof/<method>/<block>/<version>/<zk|std>/<c4>` are compressed to
                // `proof/<method>/<block>` so fixtures survive client-version bumps, zk toggles
                // and client-state changes.
                if (req.url.startsWith('proof/')) {
                    const rest = req.url.slice(6)
                    const firstSlash = rest.indexOf('/')
                    const secondSlash = firstSlash >= 0 ? rest.indexOf('/', firstSlash + 1) : -1
                    if (firstSlash >= 0 && secondSlash >= 0)
                        name = 'proof/' + rest.slice(0, secondSlash)
                    else
                        name = req.url
                } else {
                    name = req.url
                }
            }
            else if (req.payload)
                name = req.payload.method + req.payload.params.map(p => '_' + ((typeof p == 'string' ? p : JSON.stringify(p)))).join('')


            for (let i = 0; i < name.length; i++) {
                switch (name[i]) {
                    case '/':
                    case '.':
                    case ',':
                    case ' ':
                    case ':':
                    case '=':
                    case '?':
                    case '"':
                    case '&':
                    case '[':
                    case ']':
                    case '{':
                    case '}':
                        name = name.slice(0, i) + '_' + name.slice(i + 1)
                        break;
                    default:
                        break;
                }
            }

            if (name.length > 100) name = name.slice(0, 100)
            name = name + '.' + req.encoding


            //            console.log(`::: ${dir}/${name}`)

            if (fs.existsSync(`${dir}/${name}`))
                return fs.readFileSync(`${dir}/${name}`);
            throw new Error(`Testdata not found for: ${dir}/${name} for ${JSON.stringify(req, null, 2)}`)
        },
        set(req, data) {
        }
    }
}

/**
 * Registers a fixture-backed storage on the Colibri class and returns the
 * client config for the given fixture directory under test/data.
 * @param Colibri the Colibri client class
 * @param name fixture directory name (e.g. 'eth_getBalance1')
 * @return {test_conf, conf} the parsed test.json and the client config
 */
export async function setup_fixture(Colibri, name) {
    await Colibri.reset_caches();
    const dir = `${testdir}/${name}`;
    const cache = {}
    Colibri.register_storage({
        get: (key) => {
            try {
                let data = cache[key] ?? fs.readFileSync(`${dir}/${key}`);
                if (data && key.startsWith('tx_pending_')) {
                    data = Buffer.from(data);
                    const now = BigInt(Math.floor(Date.now() / 1000));
                    for (let i = 0; i + 40 <= data.length; i += 40)
                        data.writeBigUInt64LE(now, i + 32);
                }
                return data;
            } catch (e) {
                return null;
            }
        },
        set: async (key, value) => {
            cache[key] = value;
        },
        del: (key) => {
            delete cache[key];
        }
    })

    const test_conf = JSON.parse(fs.readFileSync(`${dir}/test.json`, 'utf8'));
    // The fixtures under test/data are static recordings whose `latest`
    // blocks are inevitably stale, so disable the freshness check here
    // (otherwise `eth_call`/simulate proofs fail with "proof for latest
    // too old"). The check itself is covered by test_verify_call_freshness.
    // Recorded fixtures also lack a mock for the Beacon-API fork-schedule
    // endpoint; skip the refresh so the test harness only needs the
    // request/response pairs it already stores.
    const conf = { chainId: test_conf.chain_id, cache: create_cache(dir), max_latest_age_seconds: 0, skip_fork_schedule: true }
    if (test_conf.trusted_blockhash)
        conf.trusted_checkpoint = test_conf.trusted_blockhash
    if (test_conf.include_code)
        conf.include_code = true
    if ('use_accesslist' in test_conf)
        conf.use_accesslist = test_conf.use_accesslist
    if (test_conf.pap)
        conf.privacy_mode = "basic";
    if (test_conf.remote_prover) {
        // createProof() always builds locally. Remote fixtures only record the
        // fetched proof (e.g. eth_blockNumber.ssz), not intern preconf/RPC inputs,
        // so the suite must go through rpc() + C4_PROVER_MODE_REMOTE.
        conf.prover = ["http://mock-prover"];
        conf.prover_mode = test_conf.prover_mode || "remote";
    } else
        conf.prover = [];
    return { test_conf, conf };
}

/**
 * Registers all fixture tests from test/data on the given node:test context.
 * @param t node:test context
 * @param Colibri the Colibri client class (default export of the module under test)
 * @param decode_proof optional decode_proof function; when given, each created proof is also decoded
 */
export async function run_rpc_suite(t, Colibri, decode_proof) {
    await t.test('should load module', async () => {
        const c4 = new Colibri();
        const result = await c4.getMethodSupport('eth_getTransactionByHash');
        assert.strictEqual(result, 1 /*MethodType.PROOFABLE*/, 'Method should be proofable');
    });

    if (decode_proof)
        await t.test('decode_proof rejects unknown formats', async () => {
            // first byte 0xff selects an unknown chain type -> no request container
            await assert.rejects(() => decode_proof(new Uint8Array([0xff, 0xff, 0xff, 0xff, 0xff])), /Unknown proof format/);
        });

    if (decode_proof)
        await t.test('decode_proof rejects bytes that are no valid proof', async () => {
            // short input selects the Ethereum request container; it must be checked, not walked
            await assert.rejects(() => decode_proof(new Uint8Array([])), /Invalid proof: /);
            await assert.rejects(() => decode_proof(new Uint8Array([0, 0, 1, 0, 0xff, 0xff, 0xff, 0xff])), /Invalid proof: /);
        });

    await t.test('the "latest" freshness bound follows set_fixed_time', async () => {
        const { test_conf, conf } = await setup_fixture(Colibri, 'eth_call1');
        const c4 = new Colibri({ ...conf, max_latest_age_seconds: 60 });
        const proof = await c4.createProof(test_conf.method, test_conf.params);
        try {
            // A clock long before the recorded block: the block counts as fresh.
            await Colibri.set_fixed_time(1_640_995_200);
            assertDeepEqual(await c4.verifyProof(test_conf.method, test_conf.params, proof), test_conf.expected_result, 'fresh at the fixed time');
            // A clock long after it: the same proof is too old.
            await Colibri.set_fixed_time(4_000_000_000);
            await assert.rejects(() => c4.verifyProof(test_conf.method, test_conf.params, proof), /too old/);
        } finally {
            await Colibri.set_fixed_time(0);
        }
    });

    const tests = fs.readdirSync(testdir).filter(f => fs.existsSync(`${testdir}/${f}/test.json`));
    for (const test of tests) {
        await t.test(`run ${test}`, async () => {
            const { test_conf, conf } = await setup_fixture(Colibri, test);
            if (test_conf.requires_chain_store) return;

            const c4 = new Colibri(conf);

            // PAP and remote-prover fixtures cannot rebuild the proof locally.
            // rpc() fetches the recorded proof from the mock prover and verifies it.
            if (conf.privacy_mode == "basic" || test_conf.remote_prover) {
                const result = await c4.rpc(test_conf.method, test_conf.params);
                assertDeepEqual(result, test_conf.expected_result, 'Proof should be valid');
                return;
            }

            // benchmark createProof
            const createProofStart = performance.now();
            const proof = await c4.createProof(test_conf.method, test_conf.params)
            const createProofEnd = performance.now();
            const createProofDuration = createProofEnd - createProofStart;

            assert.strictEqual(proof.length > 0, true, 'Proof should be non-empty');

            if (decode_proof) {
                const decoded = await decode_proof(proof);
                assert.ok(decoded && typeof decoded === 'object', 'decoded proof should be an object');
                await assert.rejects(() => decode_proof(proof.subarray(0, proof.length >> 1)), /Invalid proof: /, 'half a proof should not decode');
            }

            // benchmark verifyProof
            const verifyProofStart = performance.now();
            const result = await c4.verifyProof(test_conf.method, test_conf.params, proof);
            const verifyProofEnd = performance.now();
            const verifyProofDuration = verifyProofEnd - verifyProofStart;

            const totalDuration = createProofDuration + verifyProofDuration;

            if (process.env.BENCHMARK) {
                console.log(`\n=== Benchmark for ${test} ===`);
                console.log(`createProof: ${createProofDuration.toFixed(2)}ms`);
                console.log(`verifyProof: ${verifyProofDuration.toFixed(2)}ms`);
                console.log(`Total: ${totalDuration.toFixed(2)}ms`);
                console.log(`================================\n`);
            }
            assertDeepEqual(result, test_conf.expected_result, 'Proof should be valid');
        });
    }
}
