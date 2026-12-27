// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

package colibri_test

import (
	"context"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
	"time"

	colibri "github.com/corpus-core/colibri-stateless-go/v3"
)

// These tests replay the recordings in test/data, the same ones the other bindings use, see
// bindings/emscripten/test/rpc_suite.mjs. The core is process-wide state, so no test here may run
// in parallel.

// testdata returns the directory with the recordings. It is not part of the released module.
func testdata(t testing.TB) string {
	dir := os.Getenv("COLIBRI_TESTDATA")
	if dir == "" {
		dir = filepath.Join("..", "..", "test", "data")
	}
	if _, err := os.Stat(dir); err != nil {
		t.Skipf("no recordings: %v", err)
	}
	return dir
}

// fixture is a test.json file.
type fixture struct {
	dir                string
	Method             string            `json:"method"`
	Params             []json.RawMessage `json:"params"`
	ChainID            uint64            `json:"chain_id"`
	ExpectedResult     json.RawMessage   `json:"expected_result"`
	TrustedBlockhash   string            `json:"trusted_blockhash"`
	IncludeCode        bool              `json:"include_code"`
	UseAccessList      *bool             `json:"use_accesslist"`
	PAP                bool              `json:"pap"`
	RemoteProver       bool              `json:"remote_prover"`
	ProverMode         string            `json:"prover_mode"`
	RequiresChainStore bool              `json:"requires_chain_store"`
}

func (f *fixture) params() []any {
	params := make([]any, len(f.Params))
	for i, p := range f.Params {
		params[i] = p
	}
	return params
}

// loadFixture resets the core, registers the storage of the recording and creates a client which
// gets its responses from the recording.
func loadFixture(t testing.TB, dir string, extra ...colibri.Option) (*fixture, *colibri.Client) {
	t.Helper()
	f := &fixture{dir: dir}
	data, err := os.ReadFile(filepath.Join(dir, "test.json"))
	if err != nil {
		t.Fatal(err)
	}
	if err := json.Unmarshal(data, f); err != nil {
		t.Fatal(err)
	}
	if err := colibri.ResetCaches(); err != nil {
		t.Fatal(err)
	}
	if err := colibri.RegisterStorage(&fixtureStorage{dir: dir}); err != nil {
		t.Fatal(err)
	}

	options := []colibri.Option{
		colibri.WithProvers(),
		colibri.WithRequestHandler(colibri.RequestHandlerFunc(f.respond)),
		// The recorded blocks are old, and most recordings have no fork schedule.
		colibri.WithMaxLatestAge(0),
		colibri.WithSkipForkSchedule(true),
		colibri.WithIncludeCode(f.IncludeCode),
		colibri.WithTrustedCheckpoint(f.TrustedBlockhash),
	}
	if f.UseAccessList != nil {
		options = append(options, colibri.WithAccessList(*f.UseAccessList))
	}
	if f.PAP {
		options = append(options, colibri.WithPrivacyMode(colibri.PrivacyBasic))
	}
	if f.RemoteProver {
		mode, ok := map[string]colibri.ProverMode{
			"":             colibri.ProverRemote,
			"local":        colibri.ProverLocal,
			"remote":       colibri.ProverRemote,
			"hybrid":       colibri.ProverHybrid,
			"proxy":        colibri.ProverProxy,
			"light_client": colibri.ProverLightClient,
		}[f.ProverMode]
		if !ok {
			t.Fatalf("unknown prover_mode %q", f.ProverMode)
		}
		options = append(options, colibri.WithProvers("http://mock-prover"), colibri.WithProverMode(mode))
	}
	client, err := colibri.New(f.ChainID, append(options, extra...)...)
	if err != nil {
		t.Fatal(err)
	}
	return f, client
}

// respond is the request handler of a recording.
func (f *fixture) respond(_ context.Context, r *colibri.DataRequest) ([]byte, error) {
	name, err := mockName(r)
	if err != nil {
		return nil, err
	}
	return os.ReadFile(filepath.Join(f.dir, name))
}

// mockName returns the file name of a recorded response, see c4_req_mockname in src/util/state.c.
func mockName(r *colibri.DataRequest) (string, error) {
	name := r.URL
	if name == "" {
		var payload struct {
			Method string            `json:"method"`
			Params []json.RawMessage `json:"params"`
		}
		if err := json.Unmarshal(r.Payload, &payload); err != nil {
			return "", fmt.Errorf("payload %s: %w", r.Payload, err)
		}
		name = payload.Method
		for _, param := range payload.Params {
			var text string
			if json.Unmarshal(param, &text) != nil {
				var compact strings.Builder
				for _, c := range string(param) {
					if !strings.ContainsRune(" \n\r\t", c) {
						compact.WriteRune(c)
					}
				}
				text = compact.String()
			}
			name += "_" + text
		}
	} else if parts := strings.SplitN(name, "/", 4); parts[0] == "proof" && len(parts) == 4 {
		// The rest of the URL depends on the client version and state.
		name = strings.Join(parts[:3], "/")
	}
	name = strings.Map(func(c rune) rune {
		if strings.ContainsRune("/., :=?\"&[]{}", c) {
			return '_'
		}
		return c
	}, name)
	return name[:min(len(name), 100)] + "." + r.Encoding, nil
}

// fixtureStorage reads the state of a recording and keeps changes in memory.
type fixtureStorage struct {
	colibri.MemoryStorage
	dir string
}

func (s *fixtureStorage) Get(key string) ([]byte, bool) {
	value, ok := s.MemoryStorage.Get(key)
	if !ok {
		var err error
		if value, err = os.ReadFile(filepath.Join(s.dir, key)); err != nil {
			return nil, false
		}
	}
	if strings.HasPrefix(key, "tx_pending_") {
		// Entries of 40 bytes with the time they were added at the end. They must not be expired.
		value = append([]byte{}, value...)
		for i := 0; i+40 <= len(value); i += 40 {
			binary.LittleEndian.PutUint64(value[i+32:], uint64(time.Now().Unix()))
		}
	}
	return value, true
}

func assertJSON(t *testing.T, got, want json.RawMessage) {
	t.Helper()
	var g, w any
	if err := json.Unmarshal(got, &g); err != nil {
		t.Fatalf("result %q: %v", got, err)
	}
	if err := json.Unmarshal(want, &w); err != nil {
		t.Fatalf("expected result %q: %v", want, err)
	}
	if !reflect.DeepEqual(g, w) {
		t.Fatalf("wrong result\n got: %s\nwant: %s", got, want)
	}
}

func assertInvalidProof(t *testing.T, proof []byte, prefix string) {
	t.Helper()
	_, err := colibri.DecodeProof(proof)
	var proofErr *colibri.ProofError
	if !errors.As(err, &proofErr) || !strings.HasPrefix(proofErr.Message, prefix) {
		t.Fatalf("got error %v, want a ProofError starting with %q", err, prefix)
	}
}

func TestFixtures(t *testing.T) {
	files, err := filepath.Glob(filepath.Join(testdata(t), "*", "test.json"))
	if err != nil || len(files) == 0 {
		t.Fatalf("no recordings found: %v", err)
	}
	for _, file := range files {
		dir := filepath.Dir(file)
		t.Run(filepath.Base(dir), func(t *testing.T) {
			f, client := loadFixture(t, dir)
			if f.RequiresChainStore {
				t.Skip("needs a chain store")
			}
			if f.PAP || f.RemoteProver {
				result, err := client.RPC(t.Context(), f.Method, f.params()...)
				if err != nil {
					t.Fatal(err)
				}
				assertJSON(t, result, f.ExpectedResult)
				return
			}

			proof, err := client.CreateProof(t.Context(), f.Method, f.params()...)
			if err != nil {
				t.Fatal(err)
			}
			decoded, err := colibri.DecodeProof(proof)
			if err != nil {
				t.Fatal(err)
			}
			if !json.Valid(decoded) || decoded[0] != '{' {
				t.Fatalf("the decoded proof is no JSON object: %.80s", decoded)
			}
			assertInvalidProof(t, proof[:len(proof)/2], "Invalid proof: ")

			result, err := client.VerifyProof(t.Context(), proof, f.Method, f.params()...)
			if err != nil {
				t.Fatal(err)
			}
			assertJSON(t, result, f.ExpectedResult)
		})
	}
}

func TestDecodeProofRejectsInvalidBytes(t *testing.T) {
	assertInvalidProof(t, []byte{0xff, 0xff, 0xff, 0xff, 0xff}, "Unknown proof format")
	assertInvalidProof(t, nil, "Invalid proof: ")
	assertInvalidProof(t, []byte{0, 0, 1, 0, 0xff, 0xff, 0xff, 0xff}, "Invalid proof: ")
}

func TestLatestAgeFollowsFixedTime(t *testing.T) {
	f, client := loadFixture(t, filepath.Join(testdata(t), "eth_call1"), colibri.WithMaxLatestAge(time.Minute))
	proof, err := client.CreateProof(t.Context(), f.Method, f.params()...)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { colibri.SetFixedTime(time.Time{}) })

	if err := colibri.SetFixedTime(time.Unix(1_640_995_200, 0)); err != nil {
		t.Fatal(err)
	}
	result, err := client.VerifyProof(t.Context(), proof, f.Method, f.params()...)
	if err != nil {
		t.Fatal(err)
	}
	assertJSON(t, result, f.ExpectedResult)

	if err := colibri.SetFixedTime(time.Unix(4_000_000_000, 0)); err != nil {
		t.Fatal(err)
	}
	_, err = client.VerifyProof(t.Context(), proof, f.Method, f.params()...)
	var verificationErr *colibri.VerificationError
	if !errors.As(err, &verificationErr) || !strings.Contains(verificationErr.Message, "too old") {
		t.Fatalf("got %v, want a VerificationError about the age", err)
	}
}

func TestManipulatedProofIsRejected(t *testing.T) {
	f, client := loadFixture(t, filepath.Join(testdata(t), "eth_getBalance_electra"))
	proof, err := client.CreateProof(t.Context(), f.Method, f.params()...)
	if err != nil {
		t.Fatal(err)
	}
	// Every changed byte must lead to an error or, if it is not significant, to the same result.
	rejected := 0
	for i := 0; i < len(proof); i += max(1, len(proof)/64) {
		manipulated := append([]byte{}, proof...)
		manipulated[i] ^= 1
		result, err := client.VerifyProof(t.Context(), manipulated, f.Method, f.params()...)
		if err != nil {
			rejected++
			continue
		}
		assertJSON(t, result, f.ExpectedResult)
	}
	if rejected == 0 {
		t.Fatal("no manipulated proof was rejected")
	}
}

func TestMethodSupport(t *testing.T) {
	for method, want := range map[string]colibri.MethodType{
		"eth_getTransactionByHash": colibri.MethodProofable,
		"eth_chainId":              colibri.MethodLocal,
	} {
		got, err := colibri.MethodSupport(colibri.Mainnet, method)
		if err != nil || got != want {
			t.Errorf("%s: got %v, %v, want %v", method, got, err, want)
		}
	}
	if _, err := colibri.MethodSupport(colibri.Mainnet, "eth\x00call"); err == nil {
		t.Error("a method with a NUL byte was accepted")
	}
}
