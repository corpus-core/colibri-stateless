: Bindings

:: Go

Go bindings for the Colibri stateless prover/verifier. They verify JSON-RPC responses against the sync
committee of the chain, with the C core linked statically through cgo.

## Installation

```bash
go get github.com/corpus-core/colibri-stateless-go/v3
```

The module contains the static library for each supported platform, so there is no download at build
time and `go mod vendor` works.

| | |
|---|---|
| Go | 1.24 or newer, with `CGO_ENABLED=1` |
| Linux | amd64 and arm64, glibc 2.35 or newer, `libstdc++` |
| macOS | amd64 and arm64, macOS 11 or newer |

Alpine Linux (musl) and Windows are not supported yet. Without cgo, or on another platform, the build
stops with the undefined identifier
`colibri_needs_CGO_ENABLED_1_and_linux_or_darwin_on_amd64_or_arm64`.

Only the bridge functions of the library are visible to the linker. Programs can therefore also use
go-ethereum and other modules with their own copy of blst.

## Quick start

```go
package main

import (
	"context"
	"fmt"
	"log"

	colibri "github.com/corpus-core/colibri-stateless-go/v3"
)

func main() {
	client, err := colibri.New(colibri.Mainnet)
	if err != nil {
		log.Fatal(err)
	}
	block, err := client.RPC(context.Background(), "eth_blockNumber")
	if err != nil {
		log.Fatal(err)
	}
	fmt.Println(string(block))
}
```

Parameters are passed as Go values and encoded as JSON. The result is a `json.RawMessage`, which can
be decoded into any type, including the ones of go-ethereum.

### Methods without verification

Some methods, such as `eth_gasPrice`, can not be proven. `RPC` returns the answer of the RPC node for
them **without verification**. The [supported RPC methods](https://www.colibri-stateless.tech/specification/specifications/ethereum/supported-rpc-methods)
show which methods are proven. In addition, these requests are not verified:

- `eth_estimateGas`, unless `WithPrivacyMode(colibri.PrivacyBasic)` is set
- requests for the block tags `pending` and `earliest`, also in the filter of `eth_getLogs`

`MethodSupport` takes the options and the parameters into account. Use it if your application must not
use unverified data:

```go
support, err := client.MethodSupport("eth_getBalance", address, "pending")
if err != nil {
	return err
}
if support == colibri.MethodUnproofable {
	return errors.New("the result would not be verified")
}
```

## Client

`colibri.New(chainID, options...)` checks all options and returns an error for invalid ones.

| Method | Description |
|---|---|
| `RPC(ctx, method, params...)` | executes a request and verifies the result, except for methods that can not be proven |
| `CreateProof(ctx, method, params...)` | creates a proof in this process |
| `VerifyProof(ctx, proof, method, params...)` | verifies a proof and returns the result |
| `MethodSupport(method, params...)` | tells whether a method can be proven |
| `RunLightClient(ctx, options)` | keeps the latest block header cached |

### Options

| Option | Default | Description |
|---|---|---|
| `WithProvers` | public provers | provers; without arguments, proofs are created locally. Unknown chains get a prover for all chains |
| `WithEthRPCs` | public nodes | execution layer RPC nodes |
| `WithL1EthRPCs` | public nodes | RPC nodes of the L1 an L2 settles on |
| `WithBeaconAPIs` | public nodes | Beacon API nodes |
| `WithCheckpointz` | public servers | checkpoint servers |
| `WithObliviousNodes` | none | nodes for `eth_getProof` which can not see what is requested |
| `WithTrustedCheckpoint` | none | beacon block root to start from, see [Trusted checkpoint](#trusted-checkpoint) |
| `WithCheckpointWitnessKeys` | none | signers required for checkpoints; excludes ZK sync |
| `WithProverMode` | `ProverAuto` | where proofs are created, see below |
| `WithLocalFallback` | `true` | prove locally if the prover fails, instead of returning an error |
| `WithPrivacyMode` | `PrivacyNone` | `PrivacyBasic` enables Pragmatic Adaptive Privacy |
| `WithZKProof` | `false` | sync with ZK proofs |
| `WithIncludeCode` | `false` | add the contract code to call proofs |
| `WithAccessList` | `true` | use `eth_createAccessList` instead of `debug_traceCall` |
| `WithLogsCompleteness` | `false` | also prove that `eth_getLogs` has no missing logs |
| `WithMaxLatestAge` | 60 s | maximum age of the block for `latest`, 0 disables the check. Not checked for EEZ chains such as RollupX |
| `WithSkipWSPCheck` | `false` | skip the weak subjectivity check; needs another trust anchor |
| `WithSkipForkSchedule` | `false` | only use the forks known to this version |
| `WithRequestTimeout` | 30 s | limit for a single HTTP request |
| `WithHTTPClient` | `http.Client{}` | HTTP client, for example with a proxy. Redirects to other hosts are always refused |
| `WithRequestHandler` | none | answer data requests without HTTP |

### Prover modes

| Mode | Description |
|---|---|
| `ProverAuto` | `ProverRemote` if there are provers, otherwise `ProverLocal` |
| `ProverLocal` | creates proofs from the RPC and Beacon API nodes, without any prover |
| `ProverRemote` | fetches proofs from a prover |
| `ProverHybrid` | fetches the proof of the block header from a prover, everything else from the RPC nodes |
| `ProverProxy` | like remote, but the prover uses the nodes of the client. Their URLs, including API keys, are sent to the prover |
| `ProverLightClient` | hybrid, combined with `RunLightClient` |

### Trusted checkpoint

`WithTrustedCheckpoint` and `SetCheckpoint` only have an effect as long as the storage has no sync state
of the chain. A state from an earlier run stays trusted, even if it was synced from another checkpoint.
Use an empty storage, for example `&colibri.MemoryStorage{}`, if the checkpoint has to be the trust
anchor.

## Errors

| Type | Meaning |
|---|---|
| `*RevertError` | the call was verified and reverted. It implements `rpc.DataError` of go-ethereum |
| `*RPCError` | `RPC` has no verified result |
| `*ProofError` | a proof could not be created or decoded |
| `*VerificationError` | `VerifyProof` rejected the proof, or could not fetch data needed to check it |
| `*HTTPError` | a request to a server failed; found with `errors.As` in the errors above |

`*RPCError`, `*ProofError` and `*VerificationError` have a `Message` and the failed requests in
`RequestErrors`.

If the context ends, its error is returned after all running requests stopped. Error messages only
name scheme and host of a server, because URLs often contain API keys.

## Storage

The verifier stores the sync committees it verified. By default they are files in the directory given
by `C4_STATES_DIR`, or else in `colibri/states` in the cache directory of the user. The state is trusted
when it is read again, so others must not be able to write to it.

`colibri.RegisterStorage` replaces the storage, for example by `&colibri.MemoryStorage{}` or an own
type. Call it before `colibri.New`:

```go
type Storage interface {
	Get(key string) ([]byte, error) // fs.ErrNotExist if there is no value
	Set(key string, value []byte) error
	Delete(key string) error
}
```

The core calls these methods while it is locked. They must not call functions of the package.
An error ends the request; in particular, a state that can not be read is not replaced by a new one.

## Process-wide state

The caches of the core, the storage, the trusted checkpoints, chains added with `ConfigureChain` and
the time set by `SetFixedTime` belong to the process, not to a client. Clients can be used from several
goroutines: calls into the core run one after the other, network requests run in parallel.

## Development

```bash
bindings/go/scripts/build_native.sh   # builds the static library, needs CMake
cd bindings/go
go test -race ./...                   # includes the recordings in test/data
cd conflicttest && go test -tags ckzg ./...   # together with go-ethereum
```

`scripts/package.sh` assembles the content of the release repository
[colibri-stateless-go](https://github.com/corpus-core/colibri-stateless-go), and
`scripts/test_package.sh` uses the result like an application would. Every release `vX.Y.Z` is
published there with the same tag. The module path contains the major version, so it has to be changed
for a new one.
