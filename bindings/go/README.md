<img src="https://github.com/corpus-core/colibri-stateless/raw/dev/c4_logo.png" alt="Colibri Logo" width="300"/>

# Colibri Stateless for Go

**Verify Ethereum RPC data cryptographically — without running a full node.**

[![Go Reference](https://pkg.go.dev/badge/github.com/corpus-core/colibri-stateless-go/v3.svg)](https://pkg.go.dev/github.com/corpus-core/colibri-stateless-go/v3)
![License](https://img.shields.io/badge/license-MIT-green.svg)

[**Website**](https://www.corpuscore.tech/colibri) · [**Go Guide**](https://www.colibri-stateless.tech/specification/developer-guide/bindings/go) · [**Whitepaper**](https://www.colibri-stateless.tech/whitepaper) · [**Privacy (PAP)**](https://www.colibri-stateless.tech/pap) · [**Main Repository**](https://github.com/corpus-core/colibri-stateless)

Colibri proves JSON-RPC responses against the sync committee of the chain, so the RPC node or prover
they come from does not need to be trusted. This module contains the C core of
[Colibri Stateless](https://github.com/corpus-core/colibri-stateless) as a static library and a Go API
for it.

## Why Colibri?

- **Verified RPC**: balances, storage, calls, transactions, receipts, logs and blocks are checked with
  Merkle proofs and BLS signatures.
- **On demand**: it only works when you send a request. There is no sync in the background and no node
  to run.
- **Portable proofs**: one process can create a proof, and another one verify it without trusting the
  first.
- **Complete logs**: `WithLogsCompleteness` also proves that `eth_getLogs` left nothing out.
- **Transaction simulation**: `colibri_simulateTransaction` runs a transaction on verified state before
  it is signed.
- **Privacy**: with Pragmatic Adaptive Privacy (PAP), calls are executed locally instead of being
  revealed to a prover or RPC node.

## Installation

```bash
go get github.com/corpus-core/colibri-stateless-go/v3
```

| | |
|---|---|
| **Go** | 1.24 or newer, with `CGO_ENABLED=1` (the default if a C compiler is installed) |
| **Linux** | amd64 and arm64, glibc 2.35 or newer, C++ standard library |
| **macOS** | amd64 and arm64, macOS 11 or newer |

Alpine Linux (musl) and [Windows](https://github.com/corpus-core/colibri-stateless/issues/504) are not
supported yet.

There is nothing else to download or to build, and `go mod vendor` works. Only the bridge symbols of
the library (`c4go_*`) are visible, so it can be used in the same program as go-ethereum, which has its
own copies of blst and other C libraries.

## Quick start

```go
package main

import (
	"context"
	"encoding/json"
	"fmt"
	"log"
	"time"

	colibri "github.com/corpus-core/colibri-stateless-go/v3"
)

func main() {
	client, err := colibri.New(colibri.Mainnet)
	if err != nil {
		log.Fatal(err)
	}
	ctx, cancel := context.WithTimeout(context.Background(), time.Minute)
	defer cancel()

	result, err := client.RPC(ctx, "eth_getBalance", "0xd8dA6BF26964aF9D7eEd9e03E53415D37aA96045", "latest")
	if err != nil {
		log.Fatal(err)
	}
	var balance string
	if err := json.Unmarshal(result, &balance); err != nil {
		log.Fatal(err)
	}
	fmt.Println("verified balance:", balance)
}
```

Without options, a client uses public servers. For production, configure your own:

```go
client, err := colibri.New(colibri.Mainnet,
	colibri.WithProvers("https://prover.example.com"),
	colibri.WithEthRPCs("https://rpc.example.com"),
	colibri.WithBeaconAPIs("https://beacon.example.com"),
	colibri.WithPrivacyMode(colibri.PrivacyBasic))
```

`WithProvers()` without arguments creates all proofs in your process, without any prover. The
[guide](https://www.colibri-stateless.tech/specification/developer-guide/bindings/go) describes all
options, the prover modes, errors and the storage.

## Results without verification

Some methods, such as `eth_gasPrice`, can not be proven. `RPC` returns the answer of the RPC node for
them **without verification**. The
[supported RPC methods](https://www.colibri-stateless.tech/specification/specifications/ethereum/supported-rpc-methods)
show which methods are proven. In addition, these requests are not verified:

- `eth_estimateGas`, unless `WithPrivacyMode(colibri.PrivacyBasic)` is set
- requests for the block tags `pending` and `earliest`, also in the filter of `eth_getLogs`

`Client.MethodSupport` tells whether the result of a request is verified.

## Supported chains

Chains with built-in endpoints:

| | |
|---|---|
| **Ethereum** | `Mainnet`, `Sepolia` |
| **Gnosis Chain** | `Gnosis`, `Chiado` |
| **OP-Stack** | `Optimism`, `Base`, `Unichain`, `Zora`, `Ink` |
| **Arbitrum** | `Arbitrum` |
| **EEZ** | `RollupX` |

## Documentation & Links

| | |
|---|---|
| **Go guide** | [Developer guide for the Go bindings](https://www.colibri-stateless.tech/specification/developer-guide/bindings/go) |
| **Go API reference** | [pkg.go.dev](https://pkg.go.dev/github.com/corpus-core/colibri-stateless-go/v3) |
| **Main repository** | [corpus-core/colibri-stateless](https://github.com/corpus-core/colibri-stateless) |
| **Product website** | [corpuscore.tech/colibri](https://www.corpuscore.tech/colibri) |
| **Whitepaper** | [General whitepaper](https://www.colibri-stateless.tech/whitepaper) |
| **Privacy concept (PAP)** | [Privacy whitepaper](https://www.colibri-stateless.tech/pap) |
| **Specification & developer docs** | [Colibri Stateless Specification](https://www.colibri-stateless.tech/specification) |
| **Threat model** | [What is verified, and what has to be trusted](https://www.colibri-stateless.tech/specification/specifications/ethereum/threat-model) |

## Development

The repository [colibri-stateless-go](https://github.com/corpus-core/colibri-stateless-go) only contains
releases and is overwritten by each of them. The sources are in
[`bindings/go`](https://github.com/corpus-core/colibri-stateless/tree/dev/bindings/go) of
[colibri-stateless](https://github.com/corpus-core/colibri-stateless). Please open
[issues](https://github.com/corpus-core/colibri-stateless/issues) and pull requests there.

## License

MIT, see [LICENSE](https://github.com/corpus-core/colibri-stateless/blob/dev/LICENSE). The licenses of
the libraries linked into the static library are in `THIRD_PARTY_LICENSES`.
