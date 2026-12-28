: Prover Service

This Docker image provides the **Colibri Prover Server**, the backend component of the Colibri Stateless ecosystem. It generates cryptographic proofs for blockchain data that can be verified by ultra-light clients.

## Quick Start

### Pull from GitHub Container Registry

```bash
# Latest release
docker pull ghcr.io/corpus-core/colibri-prover:latest

# Development version
docker pull ghcr.io/corpus-core/colibri-prover:dev

# Main branch
docker pull ghcr.io/corpus-core/colibri-prover:main

# Specific version
docker pull ghcr.io/corpus-core/colibri-prover:v1.0.0
```

### Run the Server

```bash
docker run -p 8090:8090 ghcr.io/corpus-core/colibri-prover:latest
```

The server will be available at `http://localhost:8090`.

## Available Tags

| Tag | Description | Platform | Update Frequency |
|-----|-------------|----------|------------------|
| `latest` | Latest stable release | amd64, arm64 | On version release |
| `vX.Y.Z` | Specific version (e.g., v1.0.0) | amd64, arm64 | Fixed version |
| `main` | Latest from main branch | amd64 | On every commit to main |
| `dev` | Development version | amd64 | On every commit to dev |

**Recommendation:** Use `latest` or a specific version tag (e.g., `v1.0.0`) for production deployments.

### Docker Compose

**Production setup with Memcached (recommended):**
```yaml
version: '3.8'

services:
  colibri-prover:
    image: ghcr.io/corpus-core/colibri-prover:latest
    pull_policy: always
    container_name: colibri_prover
    restart: unless-stopped
    init: true
    stop_signal: SIGTERM
    stop_grace_period: 120s
    ports:
      - "8090:8090"
    environment:
      - PORT=8090
      - CHAIN_ID=1
      - MEMCACHED_HOST=memcached
      - BEACON_EVENTS=true  # Proactively cache new blocks for fast 'latest' queries
      - RPC=https://eth-mainnet.g.alchemy.com/v2/YOUR_API_KEY,https://ethereum-rpc.publicnode.com
      - BEACON=https://lodestar-mainnet.chainsafe.io/
    healthcheck:
      test: ["CMD-SHELL", "curl -fsS http://127.0.0.1:$${PORT}/health || exit 1"]
      interval: 30s
      timeout: 5s
      retries: 3
      start_period: 60s
    depends_on:
      memcached:
        condition: service_healthy

  memcached:
    image: memcached:alpine
    container_name: memcached_prover
    restart: unless-stopped
    command: memcached -m 2048  # Limit memory to 2GB (adjust based on your needs)
    healthcheck:
      test: ["CMD", "sh", "-c", "echo stats | nc 127.0.0.1 11211"]
      interval: 10s
      timeout: 5s
      retries: 5
      start_period: 5s
```

**Memcached memory configuration:**
- `-m 512` → 512 MB (minimal setup)
- `-m 1024` → 1 GB (small-medium load)
- `-m 2048` → 2 GB (recommended for production)
- `-m 4096` → 4 GB (high-traffic environments)

Save this as `docker-compose.yml` and run:

```bash
docker compose up -d
```

**Note:** Using Memcached is **highly recommended** for production. The prover server caches almost all external requests in Memcached (TTL: 24h), which significantly reduces load on RPC/Beacon endpoints and improves response times.

### Performance Tips

For optimal performance in production:

1. **Enable Memcached** - Caches all external requests (24h TTL)
2. **Enable Beacon Events** (`BEACON_EVENTS=true`) - Proactively caches new blocks as they arrive
3. **Configure Memcached memory** - At least 2GB for production (`-m 2048`)
4. **Use multiple RPC/Beacon endpoints** - For redundancy and load balancing

**Result:** With this setup, `'latest'` queries are served from cache with minimal latency, and the server can handle high request volumes efficiently.

## Architecture

Colibri Stateless consists of two components:

- **Prover (this image)** - Backend server that generates cryptographic proofs
- **Verifier** - Ultra-light client that verifies proofs (available as bindings for JS/TS, Swift, Kotlin, Python)

```mermaid
flowchart LR
    V[Verifier<br/>Light Client] -->|Request + Proof| P[Prover<br/>Server]
    P -->|Blockchain Data| RPC[RPC Node]
    P -->|Proof Response| V
```

The verifier can be integrated into:
- ✅ Web applications (JavaScript/TypeScript)
- ✅ Mobile apps (Swift, Kotlin)
- ✅ Desktop applications (Python)
- ✅ Embedded systems

## Features

- ✅ Ethereum Mainnet support
- ✅ Layer-2 support (Optimism, and more coming)
- ✅ Efficient proof generation with Merkle proofs
- ✅ BLS signature aggregation
- ✅ Sync committee proof support
- ✅ Lightweight single-threaded architecture (libuv)
- ✅ Built-in caching (~100MB internal cache)
- ✅ External caching via Memcached (recommended, 24h TTL)
- ✅ Stateless verification model

## Resource Requirements

The prover server itself is **lightweight** (uses libuv, single-threaded, ~100MB internal cache). Most load comes from fetching data and building Merkle proofs.

**For the Prover Server:**
- CPU: 1-2 cores
- RAM: 512 MB - 1 GB
- Storage: 1-5 GB (for data directory)

**For Memcached (recommended, caches external requests with 24h TTL):**
- RAM: 1-4 GB (configurable, see examples below)

**Recommended total for production setup (Prover + Memcached):**
- CPU: 2 cores
- RAM: 2-4 GB
- Storage: 10-20 GB

## Building Locally

If you want to build the image yourself:

```bash
docker build -t colibri-prover -f bindings/docker/Dockerfile .
```

## Multi-Architecture Support

Multi-platform images (both architectures) are **only available for releases**:
- `latest` - Latest stable release (linux/amd64, linux/arm64)
- `vX.Y.Z` - Version tags like v1.0.0 (linux/amd64, linux/arm64)

Development and main branch builds use single platform for faster builds:
- `main` - Main branch (linux/amd64 only)
- `dev` - Development branch (linux/amd64 only)

Docker will automatically pull the correct image for your platform. For production use, we recommend using a specific release tag to get multi-architecture support.

## Configuration

The server can be configured via:
- **Command-line flags:** `--port 8090` or `-p 8090`
- **Environment variables:** `PORT=8090` (recommended for Docker Compose)

### Key Configuration Options

| Option | Flag | Environment Variable | Default | Description |
|--------|------|---------------------|---------|-------------|
| Port | `-p, --port` | `PORT` | `8090` | Port to listen on |
| Chain ID | `-c, --chain_id` | `CHAIN_ID` | `1` | Chain ID (1=Mainnet, 10=Optimism) |
| Log Level | `-l, --log_level` | `LOG_LEVEL` | `0` | Log verbosity (0-3) |
| RPC Endpoints | `-r, --rpc` | `RPC` | (defaults) | Ethereum RPC (comma-separated) |
| Beacon Nodes | `-b, --beacon` | `BEACON` | (defaults) | Beacon nodes (comma-separated) |
| Data Directory | `-d, --data` | `DATA` | - | Data directory for caching |
| Memcached Host | `-m, --memcached_host` | `MEMCACHED_HOST` | `localhost` | Memcached hostname (highly recommended!) |
| Memcached Port | `-P, --memcached_port` | `MEMCACHED_PORT` | `11211` | Memcached port |
| Beacon Events | `-e, --beacon_events` | `BEACON_EVENTS` | `false` | Enable proactive caching via beacon event streaming (recommended for production) |

**Important caching notes:**

- **Memcached:** Almost all external requests are cached with a 24h TTL, dramatically reducing load on RPC/Beacon endpoints and improving response times.

- **Beacon Events (`BEACON_EVENTS=true`):** When enabled, the server proactively caches new blocks as soon as the Beacon API reports them. This means requests with `'latest'` get extremely fast responses from cache instead of fetching data on-demand. **Highly recommended for production!**

### Example with Custom Configuration (CLI)

```bash
docker run -p 8090:8090 \
  -v $(pwd)/data:/data \
  ghcr.io/corpus-core/colibri-prover:latest \
  /app/server \
    --port 8090 \
    --chain_id 1 \
    --log_level 2 \
    --rpc https://eth-mainnet.g.alchemy.com/v2/YOUR_API_KEY
```

### Example with Environment Variables

```bash
docker run -p 8090:8090 \
  -v $(pwd)/data:/data \
  -e PORT=8090 \
  -e CHAIN_ID=1 \
  -e RPC=https://eth-mainnet.g.alchemy.com/v2/YOUR_API_KEY \
  ghcr.io/corpus-core/colibri-prover:latest
```

Refer to the [main documentation](https://corpus-core.gitbook.io/specification-colibri-stateless) or run `--help` for all options.

## License

### ⚠️ Important License Information

This Docker image contains the **Colibri Prover Server**, which is licensed under a **dual-license model**:

**For Non-Commercial Use: PolyForm Noncommercial License 1.0.0**

- ✅ **Free for:**
  - Personal projects and research
  - Academic and educational use
  - Testing and evaluation
  - Non-profit organizations
  - Open source projects (non-revenue generating)

- ❌ **NOT allowed without commercial license:**
  - Commercial production use
  - Revenue-generating services
  - Enterprise deployments

**For Commercial Use: Commercial License Required**

If you plan to use this prover server for any commercial or revenue-generating purposes, you must obtain a commercial license.

📧 **Contact for commercial licensing:** [jork@corpus.io](mailto:jork@corpus.io)

**License Details:**
- License file: [src/server/LICENSE.POLYFORM](https://github.com/corpus-core/colibri-stateless/blob/main/src/server/LICENSE.POLYFORM)
- Official text: [polyformproject.org/licenses/noncommercial/1.0.0](https://polyformproject.org/licenses/noncommercial/1.0.0/)

**Note:** The rest of the Colibri Stateless project (verifier library and bindings) is MIT-licensed and free for commercial use.

### Security

This image is built from source using GitHub Actions with:
- Regular security updates
- Minimal base image (Debian Bookworm Slim)
- No unnecessary dependencies
- Multi-stage build for smaller attack surface

## Use Cases

### For Verifier Developers

Use this prover server to provide proof data to your light client applications:

```typescript
// JavaScript/TypeScript Example
import Colibri from "@corpus-core/colibri-stateless";

const client = new Colibri({
  prover: ['http://your-prover-server:8090']
});

const block = await client.request('eth_getBlockByNumber', ['latest', false]);
console.log("Latest block:", block.number);
```

### For Infrastructure Providers

Run your own prover infrastructure to:
- Provide verified blockchain data to applications
- Reduce dependency on centralized RPC providers
- Enable trustless light client operations

## Related Packages

- **JavaScript/TypeScript:** [@corpus-core/colibri-stateless](https://www.npmjs.com/package/@corpus-core/colibri-stateless)
- **Python:** [colibri-stateless](https://pypi.org/project/colibri-stateless/)
- **Swift:** [Swift Package](https://github.com/corpus-core/colibri-stateless)
- **Kotlin/Java:** [Maven Central](https://central.sonatype.com/artifact/io.corpus.colibri/colibri-stateless)

## Documentation & Support

- **Full Documentation:** [corpus-core.gitbook.io/specification-colibri-stateless](https://corpus-core.gitbook.io/specification-colibri-stateless)
- **Source Code:** [github.com/corpus-core/colibri-stateless](https://github.com/corpus-core/colibri-stateless)
- **Issues & Support:** [GitHub Issues](https://github.com/corpus-core/colibri-stateless/issues)



:: Benchmarks

## Summary

With realistic client traffic, a single prover instance serves 340 requests/s in remote mode at a p95 latency of 200 ms, using about 1.7 cores and 140–300 MB of RAM, with its event loop 74 % busy at that rate; capacity scales horizontally with multiple stateless instances behind a load balancer. The realistic figures come from measurements on our production setup in December 2026 with a development build of version 3.2.3 (`v3.2.3-18`), which fixes the eviction of the in-memory cache, validates large upstream responses in worker threads and no longer rescans block receipts on the event loop; the worst-case figures are from November 2026 (v3.1.1) and have not been repeated yet. Further improvements are planned (see Outlook).

| Metric | Value |
| --- | --- |
| Capacity per prover instance (remote mode) | 340 req/s measured with realistic traffic, not yet saturated (plan 200); 8–10 req/s in the worst case (plan 7) |
| CPU | about 5 ms per request with realistic traffic; about 1.2 cores at 240 req/s and 1.7 cores at 340 req/s, with the event loop 58 % and 74 % busy |
| RAM per instance | 140–300 MB, short peaks up to about 650 MB |
| memcached per chain | 2–4 GB; at 4 GB no evictions in our tests |
| Requests to EL/beacon nodes per client request | about 1.7 with realistic traffic, mainly `eth_getProof` and `eth_createAccessList` for `eth_call`; about 1.0 reach the nodes, the rest is served by memcached |
| Response size to the client | `eth_call` about 11 KB, `eth_blockNumber` 61 bytes to 1.2 KB; 18 KB on average in our realistic mix |
| Period store, Ethereum mainnet | 1.4 GB for about 2 years of history, grows about 0.7 GB/year |
| Period store, Gnosis | 2.9 GB for about 2.8 years of history, grows about 1 GB/year |
| Kona bridge per OP Stack chain | 0.15–0.2 cores, 170–330 MB; Base: about 0.45 cores, 2.5 GB |

The load on the prover depends heavily on the client mode: in hybrid mode only a fraction of it reaches the prover.

## Architecture

The prover is a stateless service that fetches chain data from the provider's execution and beacon nodes and combines it into proofs; its load is mostly I/O.

&#91;embedded content: Components of a prover deployment for one chain\]

- **Prover instances** are interchangeable, so the load balancer can distribute requests freely. Each instance runs an event loop for I/O and worker threads for building proofs, and keeps a 100 MB in-memory cache of Merkle tries.
- **memcached** caches almost all upstream responses for 24 hours and is shared by all instances of a chain.
- **Period store** keeps block roots and headers per sync period for historical proofs; a prover in slave mode syncs it from a master.
- **Kona bridge** is needed only for OP Stack chains: it collects sequencer preconfirmations from the peer-to-peer network and hands them to the prover.

## Client modes

The verifier in the client can use the prover in three modes; all capacity figures in this document apply to remote mode, the worst case for the prover.

| Mode | What the prover delivers | Load on the prover | Load on the provider's RPC/beacon nodes |
| --- | --- | --- | --- |
| local | nothing | none | client fetches all data directly |
| hybrid | block header proofs only, via GET | very low | client fetches execution data directly |
| remote | a complete proof for every RPC request | high, see Load behavior | indirect, through the prover |

In hybrid mode, responses are cacheable by a CDN: permanently for concrete block numbers (`immutable`), and with a 6 s TTL for `latest`. The prover also follows the beacon client's event stream and caches every new block ahead of time. Cache misses happen almost only for outdated clients that still need to fetch light client updates. Hybrid mode exists to scale to large request volumes.

## Baseline resource usage

Without client load, a prover needs almost no CPU; the largest steady consumer is the Kona bridge for OP Stack chains, especially Base. Values below are 24-hour averages from cAdvisor across our hosts, CPU in cores.

| Component | CPU avg | CPU p95 | RAM (RSS) |
| --- | --- | --- | --- |
| Prover, L1 chains (Ethereum, Gnosis) | 0.01–0.04 | up to 0.06 | 150–250 MB, short peaks up to 650 MB |
| Prover, L2 chains (OP Stack, Arbitrum) | 0.01–0.02 | 0.03 | under 20 MB |
| memcached | 0.01–0.02 | 0.04 | the configured limit |
| Kona bridge for OP Mainnet, Zora, Ink, Unichain | 0.15–0.21 | 0.24–0.31 | 170–330 MB |
| Kona bridge for Base | 0.42 | 0.46 | about 2.5 GB |

The L1 provers hold a fixed internal proof cache of 100 MB (Merkle tries of receipts and blocks), which accounts for most of their RAM. The Kona bridge joins the OP Stack peer-to-peer network to collect sequencer preconfirmations; it runs once per chain, next to the provers, and does not scale with client load.

## Load behavior and capacity

With realistic client traffic, one prover instance served 340 requests/s at a p95 latency of 200 ms using about 1.7 cores, and was not saturated at that rate; a worst-case mix saturates it at about 10 requests/s. We ran two profiles against one Ethereum mainnet instance in 5-minute stages of fixed request rates:

- **Realistic:** the method mix of a public RPC provider (Chainstack statistics, without `eth_chainId`, which the verifier answers locally): about 55 % `eth_call`, 13 % `eth_getTransactionReceipt`, 10 % `eth_blockNumber`, 7 % `eth_getBalance`, 5 % each `eth_getBlockByNumber` and `eth_getTransactionByHash`, 3 % `eth_getLogs`. Requests carry the client state and, for 70 % of them, the hash of the block the client already knows (`last_block_hash`). State and block queries (`eth_call`, `eth_getBalance`, `eth_getBlockByNumber`) ask for `latest` in 99 % of the cases, as real clients do; older blocks are reached through transactions, receipts and logs, of which 80 % lie in the latest 64 blocks, 15 % in the last 27 hours and 5 % up to two years back. Measured in December 2026 with a development build of v3.2.3 (`v3.2.3-18`) in two consecutive runs (140–220 and 240–340 requests/s), each with its own random sample of transactions and addresses.
- **Worst case:** no client state, so a light client bootstrap (about 25 KB) is fetched and attached to every response; a mix dominated by full blocks, receipts and logs; half of the requests target older blocks up to two years back. Measured with v3.1.1.


![Latency of one Ethereum mainnet prover with realistic traffic. p95 stays below 250 ms and p99 below 600 ms from 140 to 340 requests/s.](chart.png)

| Profile | Target load | Achieved | p50 latency | p95 latency | p99 latency | CPU (cores) | Event loop busy | Upstream requests/s |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| realistic | 140 req/s | 137.3 req/s | 32 ms | 122 ms | 0.35 s | 0.76 | 37 % | 221 |
| realistic | 160 req/s | 157.0 req/s | 32 ms | 121 ms | 0.29 s | 0.82 | 39 % | 252 |
| realistic | 180 req/s | 176.7 req/s | 36 ms | 130 ms | 0.30 s | 0.97 | 45 % | 284 |
| realistic | 200 req/s | 196.4 req/s | 37 ms | 138 ms | 0.33 s | 1.03 | 49 % | 315 |
| realistic | 220 req/s | 215.9 req/s | 41 ms | 146 ms | 0.33 s | 1.12 | 54 % | 366 |
| realistic | 240 req/s | 239.8 req/s | 39 ms | 169 ms | 0.48 s | 1.24 | 58 % | 365 |
| realistic | 260 req/s | 259.8 req/s | 37 ms | 149 ms | 0.35 s | 1.30 | 61 % | 393 |
| realistic | 280 req/s | 279.7 req/s | 38 ms | 165 ms | 0.40 s | 1.39 | 63 % | 422 |
| realistic | 300 req/s | 299.7 req/s | 42 ms | 193 ms | 0.47 s | 1.51 | 67 % | 463 |
| realistic | 320 req/s | 319.6 req/s | 49 ms | 234 ms | 0.58 s | 1.55 | 71 % | 528 |
| realistic | 340 req/s | 339.6 req/s | 49 ms | 198 ms | 0.44 s | 1.65 | 74 % | 576 |
| worst case | 2 req/s | 1.8 req/s | 117 ms | – | 2.1 s | about 0.25 | – | 9.5 |
| worst case | 5 req/s | 4.5 req/s | 140 ms | – | 2.6 s | about 0.55 | – | 21 |
| worst case | 10 req/s | 9.1 req/s | 467 ms | – | 5.1 s | about 1.0 | – | 41 |
| worst case | 20 req/s | 15.4 req/s (overload) | 517 ms | – | 22 s | 0.8–1.0 | – | about 45 |

The worst-case rows were measured with v3.1.1 in November 2026 and have not been repeated with the current build.

- **CPU per request:** about 5 ms with realistic traffic, of which about 2.2–2.5 ms run on the event loop; 50–100 ms in the worst case (v3.1.1). The event loop is the limiting resource: it was 74 % busy at 340 requests/s and grew by about 1.6 ms per additional request, so we expect saturation at 400–500 requests/s. Rates above 340 requests/s have not been measured yet.
- **Latency per method** (realistic, 340 req/s): `eth_blockNumber` p50 3 ms, p95 37 ms; `eth_getBlockByNumber` p50 4 ms, p95 40 ms; `eth_getTransactionByHash` p50 40 ms, p95 0.16 s; `eth_getBalance` p50 40 ms, p95 0.14 s; `eth_getLogs` p50 47 ms, p95 0.18 s; `eth_call` p50 64 ms, p95 0.22 s; `eth_getTransactionReceipt` p50 69 ms, p95 0.22 s.
- **Response sizes** (realistic): `eth_call` 11 KB, `eth_getTransactionReceipt` and `eth_getBalance` 5 KB, `eth_getTransactionByHash` 3 KB, `eth_blockNumber` 1.1 KB, `eth_getLogs` 2–5 KB, `eth_getBlockByNumber` about 200 KB; 18 KB on average across the mix.
- **Errors:** 0.07–0.12 % of the requests failed in the run from 240 to 340 requests/s. Most were `eth_getLogs` requests for the newest block, which the prover rejected because the block was not signed by a following block yet; from 300 requests/s on, 10–23 of about 90,000 requests per stage also ran into the client timeout of 30 s. In the run from 140 to 220 requests/s 1.8–1.9 % failed at every stage, independent of the load: receipt and transaction requests for a few of the sampled blocks were rejected as not signed yet throughout the run, which we are still investigating.
- **Overload:** beyond the saturation point requests queue up, latency rises to tens of seconds and the health check eventually restarts the instance. Until load shedding is in place, the instance count should leave headroom (see Deployment).
- **Earlier builds:** `v3.2.3-14` needed about 8 ms of CPU per request and reached 50 % event-loop load at 130 requests/s, because it rescanned the block receipts on every pass of a proof. v3.2.1 saturated at 30–35 requests/s with a p95 latency of 1.2 s, because the in-memory cache evicted its newest entries once it was full and the event loop rebuilt them for almost every request.

For planning we use **200 requests/s per instance for realistic traffic** and 7 requests/s per instance for the worst case. At 200 requests/s the event loop was 49 % busy and p95 latency was 138 ms, which leaves a margin to the measured 340 requests/s for traffic that repeats queries less often than the test (see Load on the upstream nodes).

## Load on the upstream nodes

In remote mode, each client request triggers 2–4 requests to the execution and beacon nodes; memcached absorbs 40–75 % of them, depending on how often clients ask for the same data.

| Workload | Client load | Upstream requests | Per client request | memcached hit rate | Reaching the nodes per client request |
| --- | --- | --- | --- | --- | --- |
| Repetitive queries (integration test suite) | about 2 req/s | 3.6 req/s | 1.9 | 72–75 % | about 0.5 |
| Realistic profile (4 GB memcached) | 140 req/s | 221 req/s | 1.6 | 27 % | about 1.2 |
| Realistic profile (4 GB memcached) | 340 req/s | 576 req/s | 1.7 | 38 % | about 1.0 |
| Worst case, widely spread blocks | 10 req/s | 41 req/s | 4.1 | 39 % | about 2.5 |

With realistic traffic most upstream requests are `eth_getProof` and `eth_createAccessList`, both triggered by `eth_call`; with block-heavy traffic, beacon blocks (`/eth/v2/beacon/blocks`), beacon headers and `eth_getBlockReceipts` dominate. The prover received about 150 KB from the nodes per client request with realistic traffic and about 390 KB with block-heavy traffic. Upstream latency stayed at 5–30 ms per request on our nodes.

The memcached hit rate in the realistic test comes from the test itself: almost every `eth_call` asked for a different address at the newest block, and each new block creates new cache keys, as responses for the newest block are cached for 12 s only. The test draws its `eth_call` parameters from a fixed set of a few thousand combinations of contract and address, so the hit rate rises with the request rate, from 27 % at 140 requests/s to 38 % at 340 requests/s. At 240–340 requests/s memcached served 36 % of the `eth_getProof` requests, 23 % of the `eth_createAccessList` requests and 99 % of the `eth_getBlockReceipts` requests. The high rate for receipts does not depend on the test: the prover never forwards `eth_getTransactionReceipt` to the nodes, but fetches `eth_getBlockReceipts` once per block and keeps the Merkle trie of the receipts in its in-memory cache, so requests for any other transaction of the same block are served from the caches. `eth_getTransactionByHash` is likewise answered from the transaction cache for recent blocks. Since v3.2.3 the in-memory cache evicts its least recently used entries instead of its newest ones, so these entries stay available under load. Real users concentrate on popular contracts and addresses, so we expect a higher hit rate in production; traffic that never repeats a query would instead send all `eth_getProof` and `eth_createAccessList` requests to the nodes.

Independent of client load, each prover also keeps a permanent connection to the beacon event stream, fetches every new block as it arrives, and periodically backfills the period store (see Storage).

## Storage

The only persistent storage that grows is the period store, which holds per sync period the block roots and headers needed for historical proofs; it currently takes 1.4 GB for Ethereum mainnet and 2.9 GB for Gnosis.

| Chain | Sync period length | Periods stored | History covered | Size | Per period | Growth per year |
| --- | --- | --- | --- | --- | --- | --- |
| Ethereum mainnet | about 27.3 h | 638 | about 2 years | 1.4 GB | about 2.2 MB | about 0.7 GB |
| Gnosis | about 11.4 h | 2,185 | about 2.8 years | 2.9 GB | about 1.3 MB | about 1 GB |

- The store only grows; retention can be capped if historical proofs are needed only for a limited time range.
- In slave mode (see Deployment) a prover fetches period data from a master on demand, so its local store stays small unless a full sync is configured.
- The Kona bridge stores preconfirmation payloads on disk but removes them after a TTL, so its storage does not grow.
- memcached and the prover cache live in RAM only.

We recommend 10–20 GB of disk per chain, which leaves room for several years of growth.

## Node requirements

In theory any beacon node that implements the Beacon API completely works, but only a few clients do so in practice; we recommend Lodestar or Nimbus, and Lodestar where clients use the `safe` or `justified` block tags.

**Beacon (consensus) client**

- A complete and correct Beacon API implementation. Recommended: Lodestar or Nimbus.
- Proofs for `historical_summaries` in the beacon state, needed for proofs of blocks older than the current sync committee period. Supported by Lodestar and Nimbus.
- Proofs from the beacon state for the justified checkpoint. When a client asks for the block tag `safe` or `justified`, the prover proves that the block really is that block. Currently only Lodestar offers the required endpoint.
- Light client API (`light_client/bootstrap`, `light_client/updates`).
- Server-sent event stream for `head` and `finalized_checkpoint`, used to cache new blocks ahead of time.

**Execution client**

- `eth_getProof` (EIP-1186) must return state at least back to the latest finalized block.
- The `debug` namespace must be enabled; the prover currently relies on it.
- `eth_getBlockReceipts`, `eth_getLogs`, `eth_createAccessList` and the standard block and transaction methods.
- For `eth_getProof` and `eth_call` on older blocks, the corresponding historical state.

Our [ETH Node Checker](https://beacon-check.colibri-proof.tech/) tests an execution or beacon endpoint and checks whether all RPC and Beacon API requests the prover needs are answered correctly. Several endpoints per client type can be configured as a comma-separated list; the prover balances requests by health and latency, and reports methods a node does not support through its metrics.

## Recommended deployment

Run one prover instance per 200 requests/s of expected peak traffic behind a load balancer, give each instance two CPU cores, and share one memcached of 2–4 GB per chain between them. One instance used about 1.2 cores at 240 requests/s and 1.7 cores at 340 requests/s, split between the event loop and the worker threads; the single-threaded event loop limits an instance, so more than two cores per instance do not add capacity.

| Target load (remote mode) | Instances, realistic traffic | Instances, worst case | RAM incl. memcached | Egress to clients | Traffic from nodes |
| --- | --- | --- | --- | --- | --- |
| 10 req/s | 1 | 2 | 2.5–4.5 GB | about 1.5 Mbit/s | about 12 Mbit/s |
| 50 req/s | 1 | 7–8 | 2.5–6 GB | about 7 Mbit/s | about 60 Mbit/s |
| 100 req/s | 1 | 14–16 | 2.5–8 GB | about 14 Mbit/s | about 120 Mbit/s |
| 200 req/s | 1–2 | 28–30 | 2.5–12 GB | about 29 Mbit/s | about 240 Mbit/s |
| 400 req/s | 2–3 | 57–60 | 3–20 GB | about 58 Mbit/s | about 480 Mbit/s |

These are planning values based on 200 requests/s per instance for realistic traffic and 7 for the worst case; the traffic columns assume realistic traffic (worst case: about 8× the egress and 2.5× the node traffic). We recommend at least two instances per chain for redundancy. Add the Kona bridges for OP Stack chains on top (see Baseline resource usage). Placing the provers in the same network as the nodes keeps the upstream traffic local.

**Configuration**

- `MEMCACHED_HOST`: memcached with `-m 2048` to `-m 4096` and `-I 8m`, as some cached items exceed memcached's default item size limit of 1 MB.
- `BEACON_EVENTS=true`: caches new blocks as soon as the beacon client announces them, so `latest` queries are served from cache.
- `DATA`: a persistent volume for the period store.
- Slave mode via `period_master_url`: the prover fetches period store data from a master (we can provide ours) instead of building two years of history itself. Slaves do not generate the ZK proofs for sync committee transitions, so they need no proving key and incur no proving costs.
- Health check on `/health` with a generous timeout (for example 10 s and 5 retries). Under overload the endpoint answers late, and a strict check combined with automatic restarts turns a load peak into an outage.

## Monitoring

Each prover exposes Prometheus metrics at `/metrics`; the event-loop idle ratio is the best single signal that an instance is reaching its limit.

| Metric | What it tells you |
| --- | --- |
| `colibri_event_loop_idle_ratio` | Share of time the event loop is idle; near 0 means the instance is saturated |
| `colibri_public_requests_total`, `colibri_public_errors_total` | Client requests and errors |
| `colibri_method_requests_total`, `colibri_method_duration_milliseconds_total`, `colibri_method_size_bytes_total` | Requests, total time and response bytes per method; label `type` separates client (`public`) from upstream (`eth`, `beacon`) calls |
| `colibri_eth_requests_total`, `colibri_beacon_requests_total` and their `_cached_total` | Upstream requests and how many were served from memcached |
| `colibri_server_healthy`, `colibri_server_ewma_latency_ms` | Health and latency of each configured node |
| `colibri_method_unsupported_servers` | Methods a configured node does not support |
| `colibri_process_resident_memory_bytes`, `colibri_process_cpu_*_seconds_total` | Memory and CPU of the process |
| `colibri_period_sync_lag_slots` | How far the period store lags behind the chain head |

We also recommend the standard memcached exporter: a steady eviction rate (`memcached_items_evicted_total`) means memcached is too small.

## Outlook

We are working on raising the capacity per instance, so the figures in this document are a conservative baseline rather than a ceiling.

- **Event loop:** large upstream responses are now validated in worker threads, and block receipts are no longer scanned repeatedly. Next we move the remaining work (Merkle proofs for historical blocks, validation of `eth_getProof` responses) off the event loop, so that one instance can use more than one core.
- **Load shedding:** answering with HTTP 503 above a configurable number of open requests, so that the load balancer moves traffic to another instance instead of queueing it.
- **Latency metrics:** histograms per method, so p95 and p99 latency can be monitored directly.

We will share updated measurements once these changes are released.
