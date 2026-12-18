/**
 * Copyright (c) 2025,2026 corpus.core GmbH
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of
 * this software and associated documentation files (the "Software"), to deal in
 * the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
 * the Software, and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
 * FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * SPDX-License-Identifier: MIT
 */
import type { C4Runtime } from './runtime.js';
import { Config as C4Config, DataRequest } from './types.js';
import { default_config } from './chains.js';

export type AcceptKind = 'json' | 'octet';

function joinPath(base: string, path?: string): string {
  if (!path) return base;
  if (!path.length) return base;
  if (base.endsWith('/')) return base + path;
  return base + (path.startsWith('/') ? path : '/' + path);
}

/**
 * @param servers List of base URLs
 * @param path Optional path to append to server URL
 * @param method HTTP method
 * @param payload Optional JSON payload (POST)
 * @param accept Response type hint
 * @param excludeMask Bitmask to skip servers by index
 * @return Uint8Array of response bytes and nodeIndex used
 */
export async function fetch_from_servers(
  servers: string[],
  path: string,
  method: 'GET' | 'POST',
  payload?: any,
  accept: AcceptKind = 'json',
  excludeMask = 0,
  fetchFn: typeof globalThis.fetch = globalThis.fetch,
  maxAge?: number
): Promise<{ data: Uint8Array, nodeIndex: number }> {
  let lastError = 'All nodes failed';
  let nodeIndex = 0;
  // Normalize the method: the C layer emits lowercase ("get"/"post"); fetch expects an
  // uppercase token for standard methods.
  const httpMethod = String(method).toUpperCase();
  const headers: Record<string, string> = {
    'Accept': accept === 'json' ? 'application/json' : 'application/octet-stream',
  };
  // Content-Type only describes the request body, so it is only relevant when we actually send a
  // payload (POST). Cache-friendly GET requests (e.g. hybrid block proofs) carry no body.
  if (payload) headers['Content-Type'] = 'application/json';
  // Freshness bound for shared caches/CDNs: never accept a response older than `maxAge` seconds
  // (used for `latest` block proofs so a CDN cannot serve a stale head).
  if (maxAge && maxAge > 0) headers['Cache-Control'] = `max-age=${Math.floor(maxAge)}`;
  for (const server of servers) {
    if (excludeMask & (1 << nodeIndex)) {
      nodeIndex++;
      continue;
    }
    try {
      const response = await fetchFn(joinPath(server, path), {
        method: httpMethod,
        body: payload ? JSON.stringify(payload) : undefined,
        headers,
      });
      if (!response.ok) {
        lastError = `HTTP error! Status: ${response.status}, Details: ${await response.text()}`;
        nodeIndex++;
        continue;
      }
      const bytes = await response.blob().then(b => b.arrayBuffer());
      return { data: new Uint8Array(bytes), nodeIndex };
    } catch (e) {
      lastError = 'Request to ' + joinPath(server, path) + (payload ? ' with payload ' + JSON.stringify(payload) : '') + ' failed: ' + (  (e instanceof Error) ? e.message : String(e));
    }
    nodeIndex++;
  }
  throw new Error(lastError);
}

// --- Higher level helpers used by Colibri client ---


function log(msg: string) {
  console.error(msg);
}

/**
 * Posts a JSON-RPC payload across multiple URLs and returns result or proof bytes.
 * @param urls Ordered list of RPC endpoints
 * @param payload JSON-RPC payload (id will be set to 1 if not provided)
 * @param as_proof Expect octet-stream (true) or JSON result (false)
 * @return result value for JSON or raw bytes for proofs
 */
// Branded error type for JSON-RPC responses that carry revert data
// (EIP-3668 / CCIP-Read style). The brand lets the catch block distinguish
// deterministic node responses from transport-layer errors (Node `fetch`
// throws TypeErrors whose `code` is a string like 'ENOTFOUND') so failover
// continues for transient issues but not for verified reverts.
class JsonRpcRevertError extends Error {
  readonly code?: number;
  readonly data: unknown;
  constructor(message: string, code: number | undefined, data: unknown) {
    super(message);
    this.name = 'JsonRpcRevertError';
    if (typeof code === 'number') this.code = code;
    this.data = data;
  }
}

export async function fetch_rpc(urls: string[], payload: any, as_proof: boolean = false, fetchFn: typeof globalThis.fetch = globalThis.fetch): Promise<any> {
  let last_error = 'All nodes failed';
  for (const url of urls) {
    try {
      const response = await fetchFn(url, {
        method: 'POST',
        body: JSON.stringify({ id: 1, jsonrpc: '2.0', ...payload }),
        headers: {
          'Content-Type': 'application/json',
          'Accept': as_proof ? 'application/octet-stream' : 'application/json',
        },
      });
      if (response.ok) {
        if (!as_proof) {
          const res = await response.json();
          if (res.error) {
            // Preserve `error.data` for JSON-RPC errors that carry revert
            // bytes (e.g. eth_call revert with code 3 + ABI-encoded
            // OffchainLookup payload). These are deterministic per-block
            // responses; failover would just produce the same answer. All
            // other errors (rate limits, invalid params, node-internal)
            // remain transient and fall through to the next URL.
            if (res.error.data !== undefined)
              throw new JsonRpcRevertError(res.error.message || 'execution reverted', res.error.code, res.error.data);
            last_error = res.error?.message || res.error;
            continue;
          }
          return res.result;
        }
        const bytes = await response.blob().then(blob => blob.arrayBuffer());
        return new Uint8Array(bytes);
      } else {
        last_error = `HTTP error! Status: ${response.status}, Details: ${await response.text()}`;
      }
    } catch (e) {
      // Only short-circuit on revert errors we built ourselves above.
      // Node's `fetch` (undici) throws TypeErrors whose `code` is a string
      // (e.g. 'ENOTFOUND', 'UND_ERR_HEADERS_TIMEOUT') -- those must still
      // fall through to the next URL so multi-RPC failover keeps working.
      if (e instanceof JsonRpcRevertError) throw e;
      last_error = 'Request to ' + url + ' failed: ' + ((e instanceof Error) ? e.message : String(e));
    }
  }
  throw new Error(last_error);
}

function configuredRpcs(conf: C4Config): string[] {
  return conf.rpcs || [...((conf.prover || []).map(p => p + (p.endsWith('/') ? '' : '/') + 'unverified_rpc'))];
}

/**
 * RPC list for one ETH-RPC request.
 *
 * The configured chain keeps `conf.rpcs` (including when that chain is already
 * the L1). A request for the L1 of a different chain uses `conf.l1Rpcs`, or the
 * built-in defaults for the chain id returned by the runtime. Any other chain,
 * and chain id 0, is an error.
 */
function ethRpcServers(runtime: C4Runtime, req: DataRequest, conf: C4Config): string[] {
  const configured = Number(conf.chainId);
  const want = Number(req.chain_id || 0);
  if (!want) throw new Error('chain_id was not set on the eth_rpc request');
  if (want === configured) {
    if (req.payload?.method === 'eth_getProof' && conf.oblivious_nodes?.length)
      return [...conf.oblivious_nodes];
    return configuredRpcs(conf);
  }
  const l1 = Number(runtime.getL1ChainId(BigInt(configured)));
  if (want === l1) {
    if (conf.l1Rpcs && conf.l1Rpcs.length) return [...conf.l1Rpcs];
    const defaults = default_config[String(l1)]?.rpcs;
    if (defaults && defaults.length) return [...defaults];
  }
  throw new Error(`no RPC configured for chain_id ${want}`);
}

/**
 * Handles a C4 data request by fetching from configured servers, setting the
 * response or error back into the C context, and leveraging cache if present.
 * @param runtime The active runtime the request originated from
 * @param req DataRequest descriptor from C
 * @param conf Colibri configuration
 */
export async function handle_request(runtime: C4Runtime, req: DataRequest, conf: C4Config) {
  // Honor a requested delay before (re-)executing (e.g. oblivious-node retry backoff).
  if (req.delay && req.delay > 0) await new Promise(resolve => setTimeout(resolve, req.delay));
  let servers: string[] = [];
  try {
    if (!req.type || req.type === 'eth_rpc') servers = ethRpcServers(runtime, req, conf);
    else switch (req.type) {
    case 'checkpointz':
      // The checkpointz answer is the trust anchor that vouches for what the prover sends
      // (bootstrap root, CheckpointProof cross-check). The prover must never be asked for it:
      // it would then supply its own anchor. Same server list as the other bindings.
      servers = [...(conf.checkpointz || []), ...(conf.beacon_apis || [])];
      break;
    case 'beacon_api':
      servers = [...(conf.beacon_apis || []), ...(conf.prover || [])];
      break;
    case 'prover':
      servers = [...(conf.prover || [])];
      break;
    default:
      servers = configuredRpcs(conf);
      break;
    }
  } catch (e) {
    runtime.reqSetError(req, (e instanceof Error) ? e.message : String(e), 0);
    return;
  }
  let path = (req.type == 'eth_rpc' && req.payload)
    ? `rpc: ${req.payload?.method}(${req.payload?.params.join(',')})`
    : req.url;

  let cacheable = conf.cache && conf.cache.cacheable(req);
  if (cacheable && conf.cache) {
    const data = await conf.cache.get(req);
    if (data) {
      if (conf.debug) log(`::: ${path} (len=${data.length} bytes) CACHED`);
      runtime.reqSetResponse(req, data, 0);
      if (conf.onTransfer) conf.onTransfer(data.length, req);
      return;
    }
  }
  try {
    const accept = req.encoding == 'json' ? 'json' : 'octet';
    const fetchFn = conf.fetch || globalThis.fetch;
    const { data, nodeIndex } = await fetch_from_servers(servers, req.url || '', req.method as any, req.payload, accept as any, req.exclude_mask, fetchFn, req.ttl);
    runtime.reqSetResponse(req, data, nodeIndex);
    if (conf.onTransfer) conf.onTransfer(data.length, req);
    if (conf.debug) log(`::: ${path} (len=${data.length} bytes) FETCHED`);
    if (conf.cache && cacheable) conf.cache.set(req, data);
  } catch (e) {
    const last_error = (e instanceof Error) ? e.message : String(e);
    runtime.reqSetError(req, last_error, 0);
    if (conf.debug) log(`::: ${path} (Error: ${last_error})`);
  }
}


