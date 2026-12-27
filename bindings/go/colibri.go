// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

// Package colibri proves and verifies Ethereum JSON-RPC responses.
//
// A [Client] answers RPC requests. The results of all methods which can be proven are verified
// against the sync committee of the chain, so the RPC node or prover they come from does not need to
// be trusted:
//
//	client, err := colibri.New(colibri.Mainnet)
//	if err != nil {
//		return err
//	}
//	balance, err := client.RPC(ctx, "eth_getBalance", address, "latest")
//
// Some methods, such as eth_gasPrice, can not be proven, and their results are NOT verified. See
// [Client.MethodSupport].
//
// The verification runs in the Colibri C core, which is linked statically through cgo. Programs
// need CGO_ENABLED=1 and a C++ toolchain to link.
//
// The core keeps its caches, the storage, the trusted checkpoints and the clock per process, not
// per client. Calls into the core are serialized; network requests run in parallel. All functions
// and methods of this package can be used from several goroutines.
package colibri

import (
	"encoding/json"
	"errors"
	"fmt"
	"time"

	"github.com/corpus-core/colibri-stateless-go/v3/internal/capi"
)

// MethodType tells how Colibri handles an RPC method.
type MethodType int

const (
	MethodUndefined    MethodType = 0 // the method is unknown
	MethodProofable    MethodType = 1 // the result is proven and verified
	MethodUnproofable  MethodType = 2 // the result can not be proven, [Client.RPC] returns it unverified
	MethodNotSupported MethodType = 3 // the method is not supported
	MethodLocal        MethodType = 4 // the result is computed locally, for example eth_chainId
)

// String returns the name of the method type.
func (t MethodType) String() string {
	switch t {
	case MethodProofable:
		return "proofable"
	case MethodUnproofable:
		return "unproofable"
	case MethodNotSupported:
		return "not supported"
	case MethodLocal:
		return "local"
	default:
		return "undefined"
	}
}

// MethodSupport returns how a method is handled on a chain. Pass the parameters of the request if
// they are known. [Client.MethodSupport] also takes the options of the client into account.
func MethodSupport(chainID uint64, method string, params ...any) (MethodType, error) {
	return methodSupport(chainID, 0, method, params)
}

func methodSupport(chainID uint64, flags uint32, method string, params []any) (MethodType, error) {
	if err := useDefaultStorage(); err != nil {
		return MethodUndefined, err
	}
	encoded, err := encodeRequest(method, params)
	if err != nil {
		return MethodUndefined, err
	}
	support, err := capi.MethodSupport(chainID, method, encoded, flags)
	if err != nil {
		return MethodUndefined, fmt.Errorf("colibri: method support of %q: %w", method, err)
	}
	return MethodType(support), nil
}

// DecodeProof converts a proof into JSON for inspection. It does not verify the proof. The error
// is a [*ProofError] if the bytes are not a well-formed proof.
func DecodeProof(proof []byte) (json.RawMessage, error) {
	text, err := capi.DecodeProof(proof)
	if err != nil {
		return nil, &ProofError{Message: err.Error()}
	}
	var decoded struct {
		Result json.RawMessage `json:"result"`
		Error  *string         `json:"error"`
	}
	if err := json.Unmarshal([]byte(text), &decoded); err != nil {
		return nil, fmt.Errorf("colibri: unexpected decoder answer: %w", err)
	}
	if decoded.Error != nil {
		return nil, &ProofError{Message: *decoded.Error}
	}
	return decoded.Result, nil
}

// SetCheckpoint sets the trusted checkpoint of a chain for the whole process. checkpoint is a
// beacon block root as 0x-prefixed hex string. It has no effect if the [Storage] already contains a
// sync state of the chain, see [WithTrustedCheckpoint].
func SetCheckpoint(chainID uint64, checkpoint string) error {
	if err := checkHex(checkpoint, 32, false); err != nil {
		return fmt.Errorf("colibri: invalid checkpoint: %w", err)
	}
	if err := useDefaultStorage(); err != nil {
		return err
	}
	if err := capi.SetCheckpoint(chainID, checkpoint); err != nil {
		return fmt.Errorf("colibri: set checkpoint: %w", err)
	}
	return nil
}

// SetFixedTime makes the verifier of the whole process use t instead of the system clock, for
// example to verify a recorded proof. The zero time restores the system clock.
func SetFixedTime(t time.Time) error {
	if t.IsZero() {
		capi.SetFixedTime(0)
		return nil
	}
	seconds := t.Unix()
	if seconds <= 0 {
		return errors.New("colibri: the fixed time must be after 1970")
	}
	capi.SetFixedTime(uint64(seconds))
	return nil
}

// ResetCaches clears the in-process caches of the prover and the verifier, for example between
// tests. It does not touch the [Storage], and beacon blocks verified before stay known.
func ResetCaches() error {
	if err := capi.ResetCaches(); err != nil {
		return fmt.Errorf("colibri: reset caches: %w", err)
	}
	return nil
}

// ConfigureChain registers a chain the core does not know, for the whole process. config is
// encoded as JSON object, for example:
//
//	err := colibri.ConfigureChain(map[string]any{
//		"chain_type":              "ethereum",
//		"chain_id":                424242,
//		"genesis_validators_root": "0x...",
//		"fork_epochs":             []uint64{0},
//		"fork_versions":           []string{"0x00000000", "0x01000000"},
//	})
//
// A chain can only be registered once.
func ConfigureChain(config any) error {
	encoded, err := encodeJSON(config)
	if err != nil {
		return fmt.Errorf("colibri: encode chain configuration: %w", err)
	}
	if err := capi.ConfigureChain(encoded); err != nil {
		return fmt.Errorf("colibri: %w", err)
	}
	return nil
}

// Version returns the version of the linked core, for example "3.2.5".
func Version() string {
	v := capi.VersionNumber()
	return fmt.Sprintf("%d.%d.%d", v>>16, v>>8&0xff, v&0xff)
}
