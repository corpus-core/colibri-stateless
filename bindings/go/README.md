# Colibri Stateless for Go

Verified Ethereum JSON-RPC for Go. Colibri proves responses against the sync committee of the chain,
so the RPC node or prover they come from does not need to be trusted. It supports Ethereum, Gnosis
Chain, OP-Stack chains, Arbitrum and RollupX.

Some methods, such as `eth_gasPrice`, can not be proven. Their results are returned **without
verification**. See the [supported RPC methods](https://www.colibri-stateless.tech/specification/specifications/ethereum/supported-rpc-methods)
and the [exceptions](https://corpus-core.gitbook.io/specification-colibri-stateless/developer-guide/bindings/go#methods-without-verification),
or ask `Client.MethodSupport`.

```bash
go get github.com/corpus-core/colibri-stateless-go/v3
```

```go
client, err := colibri.New(colibri.Mainnet)
if err != nil {
	return err
}
balance, err := client.RPC(ctx, "eth_getBalance", address, "latest") // json.RawMessage
```

## Requirements

- `CGO_ENABLED=1`, the default if a C compiler is installed, and a C++ standard library to link
- Go 1.24 or newer
- Linux (glibc 2.35 or newer) or macOS 11 or newer, on amd64 or arm64

The module contains the C core as a static library. There is nothing to download or to build, and
`go mod vendor` works. Only the bridge symbols of the library (`c4go_*`) are visible, so it can be
used in the same program as go-ethereum, which has its own copies of blst and other C libraries. Alpine Linux (musl) and
Windows are not supported yet.

## Documentation

- [API reference](https://pkg.go.dev/github.com/corpus-core/colibri-stateless-go/v3)
- [Guide](https://corpus-core.gitbook.io/specification-colibri-stateless/developer-guide/bindings/go)

## Development

The repository `corpus-core/colibri-stateless-go` only contains releases. The sources are in
[`bindings/go`](https://github.com/corpus-core/colibri-stateless/tree/dev/bindings/go) of
[colibri-stateless](https://github.com/corpus-core/colibri-stateless); please open issues and pull
requests there.

## License

MIT, see `LICENSE`. The licenses of the libraries linked into the static library are in
`THIRD_PARTY_LICENSES`.
