// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

// Package conflicttest links Colibri and go-ethereum into one program. Both contain blst and other
// C libraries in different versions. The test shows that the program links and that each side
// still works while the other one is used.
//
// It is a module of its own, so the released module does not depend on go-ethereum.
package conflicttest

import (
	"bytes"
	"context"
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"

	"github.com/ethereum/go-ethereum/crypto"
	"github.com/ethereum/go-ethereum/crypto/kzg4844"
	blst "github.com/supranational/blst/bindings/go"

	colibri "github.com/corpus-core/colibri-stateless-go/v3"
)

const recording = "../../../test/data/eth_getBalance_electra"

type storage struct{ colibri.MemoryStorage }

func (s *storage) Get(key string) ([]byte, error) {
	if value, err := s.MemoryStorage.Get(key); err == nil {
		return value, nil
	}
	return os.ReadFile(filepath.Join(recording, key))
}

// respond returns the recorded response, see mockName in the tests of the module.
func respond(_ context.Context, r *colibri.DataRequest) ([]byte, error) {
	name := r.URL
	if name == "" {
		var payload struct {
			Method string
			Params []json.RawMessage
		}
		if err := json.Unmarshal(r.Payload, &payload); err != nil {
			return nil, err
		}
		name = payload.Method
		for _, p := range payload.Params {
			name += "_" + strings.Trim(string(p), `"`)
		}
	}
	name = strings.Map(func(c rune) rune {
		if strings.ContainsRune("/., :=?\"&[]{}", c) {
			return '_'
		}
		return c
	}, name)
	return os.ReadFile(filepath.Join(recording, name[:min(len(name), 100)]+"."+string(r.Encoding)))
}

// verify creates and verifies a proof. This includes the BLS signature of a sync committee, but only
// in the first round: the core then knows the block root for the lifetime of the process.
func verify(t *testing.T) {
	var fixture struct {
		Method         string
		Params         []any
		ChainID        uint64 `json:"chain_id"`
		ExpectedResult string `json:"expected_result"`
	}
	data, err := os.ReadFile(filepath.Join(recording, "test.json"))
	if err == nil {
		err = json.Unmarshal(data, &fixture)
	}
	if err != nil {
		t.Error(err)
		return
	}
	client, err := colibri.New(fixture.ChainID, colibri.WithProvers(), colibri.WithMaxLatestAge(0),
		colibri.WithSkipForkSchedule(true), colibri.WithRequestHandler(colibri.RequestHandlerFunc(respond)))
	if err != nil {
		t.Error(err)
		return
	}
	result, err := client.RPC(t.Context(), fixture.Method, fixture.Params...)
	if err != nil {
		t.Error(err)
		return
	}
	if string(result) != `"`+fixture.ExpectedResult+`"` {
		t.Errorf("got %s, want %s", result, fixture.ExpectedResult)
	}
}

func signBLS(t *testing.T) {
	dst := []byte("BLS_SIG_BLS12381G2_XMD:SHA-256_SSWU_RO_POP_")
	key := blst.KeyGen(bytes.Repeat([]byte{7}, 32))
	pub := new(blst.P1Affine).From(key)
	sig := new(blst.P2Affine).Sign(key, []byte("message"), dst)
	if !sig.Verify(true, pub, true, []byte("message"), dst) {
		t.Error("blst rejected a valid signature")
	}
	if sig.Verify(true, pub, true, []byte("other"), dst) {
		t.Error("blst accepted a wrong signature")
	}
}

func proveKZG(t *testing.T) {
	var blob kzg4844.Blob
	blob[31] = 1
	commitment, err := kzg4844.BlobToCommitment(&blob)
	if err != nil {
		t.Error(err)
		return
	}
	proof, err := kzg4844.ComputeBlobProof(&blob, commitment)
	if err != nil {
		t.Error(err)
		return
	}
	if err := kzg4844.VerifyBlobProof(&blob, commitment, proof); err != nil {
		t.Error(err)
	}
}

func signSecp256k1(t *testing.T) {
	key, err := crypto.GenerateKey()
	if err != nil {
		t.Error(err)
		return
	}
	hash := crypto.Keccak256([]byte("message"))
	sig, err := crypto.Sign(hash, key)
	if err != nil {
		t.Error(err)
		return
	}
	pub, err := crypto.SigToPub(hash, sig)
	if err != nil || !pub.Equal(&key.PublicKey) {
		t.Errorf("recovered a wrong key: %v", err)
	}
}

func TestColibriNextToGoEthereum(t *testing.T) {
	if err := kzg4844.UseCKZG(true); err != nil {
		t.Fatalf("run with -tags ckzg: %v", err)
	}
	if err := colibri.RegisterStorage(&storage{}); err != nil {
		t.Fatal(err)
	}
	for range 3 {
		if err := colibri.ResetCaches(); err != nil {
			t.Fatal(err)
		}
		var wg sync.WaitGroup
		for _, use := range []func(*testing.T){verify, signBLS, proveKZG, signSecp256k1} {
			wg.Add(1)
			go func() {
				defer wg.Done()
				use(t)
			}()
		}
		wg.Wait()
	}
}
