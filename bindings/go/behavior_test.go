// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

package colibri_test

import (
	"context"
	"encoding/json"
	"errors"
	"io"
	"net/http"
	"net/http/httptest"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	colibri "github.com/corpus-core/colibri-stateless-go/v3"
)

func TestRevertedCall(t *testing.T) {
	const balanceOf = "0x70a0823100000000000000000000000037305b1cd40574e4c5ce33f8e8306be057fd7341"
	const transfer = "0xa9059cbb" // without arguments, so the contract reverts
	var f *fixture
	// The recorded state is enough for the reverted call, only the name of the trace differs.
	handler := colibri.RequestHandlerFunc(func(ctx context.Context, r *colibri.DataRequest) ([]byte, error) {
		c := *r
		c.Payload = json.RawMessage(strings.ReplaceAll(string(r.Payload), transfer, balanceOf))
		return f.respond(ctx, &c)
	})
	f, client := loadFixture(t, filepath.Join(testdata(t), "eth_call1"), colibri.WithRequestHandler(handler))
	params := []any{json.RawMessage(strings.Replace(string(f.Params[0]), balanceOf, transfer, 1)), "latest"}
	check := func(name string, result json.RawMessage, err error) {
		t.Helper()
		var revert interface {
			error
			ErrorCode() int
			ErrorData() any
		}
		if !errors.As(err, &revert) || revert.ErrorCode() != 3 || revert.ErrorData() != "0x" || result != nil {
			t.Errorf("%s: got %s, %v, want a RevertError", name, result, err)
		}
	}
	result, err := client.RPC(t.Context(), f.Method, params...)
	check("RPC", result, err)
	proof, err := client.CreateProof(t.Context(), f.Method, params...)
	if err != nil {
		t.Fatal(err)
	}
	result, err = client.VerifyProof(t.Context(), proof, f.Method, params...)
	check("VerifyProof", result, err)
}

func TestInvalidProofIsVerificationError(t *testing.T) {
	f, client := loadFixture(t, filepath.Join(testdata(t), "eth_getBalance1"))
	for name, proof := range map[string][]byte{
		"empty": nil, "garbled": []byte(strings.Repeat("\xaa", 1024)),
	} {
		_, err := client.VerifyProof(t.Context(), proof, f.Method, f.params()...)
		var verificationErr *colibri.VerificationError
		if !errors.As(err, &verificationErr) || verificationErr.Message == "" {
			t.Errorf("%s: got %T %v, want a VerificationError", name, err, err)
		}
	}
}

func TestTrustedCheckpointIsUsed(t *testing.T) {
	dir := filepath.Join(testdata(t), "trusted_block1")
	for _, name := range []string{"RPC", "VerifyProof"} {
		t.Run(name, func(t *testing.T) {
			var f *fixture
			var bootstrap atomic.Bool
			f, client := loadFixture(t, dir, colibri.WithRequestHandler(colibri.RequestHandlerFunc(
				func(ctx context.Context, r *colibri.DataRequest) ([]byte, error) {
					if r.Type == colibri.RequestCheckpointz {
						t.Errorf("asked a server for the checkpoint: %s", r.URL)
					}
					if strings.HasSuffix(r.URL, "/bootstrap/"+f.TrustedBlockhash) {
						bootstrap.Store(true)
					}
					return f.respond(ctx, r)
				})))
			var result json.RawMessage
			var err error
			if name == "RPC" {
				result, err = client.RPC(t.Context(), f.Method, f.params()...)
			} else {
				var proof []byte
				if proof, err = client.CreateProof(t.Context(), f.Method, f.params()...); err == nil {
					result, err = client.VerifyProof(t.Context(), proof, f.Method, f.params()...)
				}
			}
			if err != nil {
				t.Fatal(err)
			}
			assertJSON(t, result, f.ExpectedResult)
			if !bootstrap.Load() {
				t.Error("the sync did not start from the trusted checkpoint")
			}
		})
	}
}

// inNewProcess runs the calling test again in a process of its own, because the core keeps the
// block roots it verified, the default storage and more for the lifetime of the process.
func inNewProcess(t *testing.T, env ...string) bool {
	t.Helper()
	if os.Getenv("COLIBRI_TEST_CHILD") == t.Name() {
		return true
	}
	cmd := exec.Command(os.Args[0], "-test.run=^"+t.Name()+"$", "-test.v")
	cmd.Env = append(append(os.Environ(), "COLIBRI_TEST_CHILD="+t.Name()), env...)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("%v\n%s", err, out)
	}
	return false
}

func TestEveryManipulatedByteIsRejected(t *testing.T) {
	dir := filepath.Join(testdata(t), "eth_getBalance_electra")
	if !inNewProcess(t) {
		return
	}
	f, client := loadFixture(t, dir)
	proof, err := client.CreateProof(t.Context(), f.Method, f.params()...)
	if err != nil {
		t.Fatal(err)
	}
	// The signature is at the end of the proof and must be changed first: once the header was
	// accepted, its root is known in this process and the signature is not checked again. The
	// first 4 bytes are the version of the prover.
	for i := len(proof) - 1; i >= 4; i-- {
		proof[i] ^= 1
		if _, err := client.VerifyProof(t.Context(), proof, f.Method, f.params()...); err == nil {
			t.Fatalf("byte %d of %d was changed without an error", i, len(proof))
		}
		proof[i] ^= 1
	}
	if _, err := client.VerifyProof(t.Context(), proof, f.Method, f.params()...); err != nil {
		t.Fatal(err)
	}
}

func TestDefaultStorageDirectory(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "states")
	if !inNewProcess(t, "C4_STATES_DIR="+dir) {
		if files, err := os.ReadDir(dir); err != nil || len(files) == 0 {
			t.Fatalf("nothing was stored in C4_STATES_DIR: %v, %v", files, err)
		}
		return
	}
	if err := colibri.SetCheckpoint(colibri.Mainnet, "0x"+strings.Repeat("11", 32)); err != nil {
		t.Fatal(err)
	}
}

func TestRPCChecksLatestAge(t *testing.T) {
	f, client := loadFixture(t, filepath.Join(testdata(t), "eth_call1"), colibri.WithMaxLatestAge(time.Minute))
	t.Cleanup(func() { colibri.SetFixedTime(time.Time{}) })
	if err := colibri.SetFixedTime(time.Unix(1_640_995_200, 0)); err != nil {
		t.Fatal(err)
	}
	if _, err := client.RPC(t.Context(), f.Method, f.params()...); err != nil {
		t.Fatalf("at the fixed time: %v", err)
	}
	// Back to the system clock, for which the recording is too old.
	if err := colibri.SetFixedTime(time.Time{}); err != nil {
		t.Fatal(err)
	}
	_, err := client.RPC(t.Context(), f.Method, f.params()...)
	var rpcErr *colibri.RPCError
	if !errors.As(err, &rpcErr) || !strings.Contains(rpcErr.Message, "too old") {
		t.Fatalf("got %v, want an RPCError about the age", err)
	}
}

func TestLocalFixturesWithRPC(t *testing.T) {
	files, _ := filepath.Glob(filepath.Join(testdata(t), "*", "test.json"))
	for _, file := range files {
		dir := filepath.Dir(file)
		t.Run(filepath.Base(dir), func(t *testing.T) {
			f, client := loadFixture(t, dir)
			if f.RequiresChainStore || f.PAP || f.RemoteProver {
				t.Skip("covered by TestFixtures")
			}
			result, err := client.RPC(t.Context(), f.Method, f.params()...)
			if err != nil {
				t.Fatal(err)
			}
			assertJSON(t, result, f.ExpectedResult)
		})
	}
}

func TestWrongAnswerExcludesOnlyThatServer(t *testing.T) {
	var f *fixture
	serve := func(w http.ResponseWriter, r *http.Request) {
		body, _ := io.ReadAll(r.Body)
		request := &colibri.DataRequest{URL: strings.TrimPrefix(r.URL.String(), "/"), Payload: body, Encoding: colibri.EncodingJSON}
		if r.Header.Get("Accept") == "application/octet-stream" {
			request.Encoding = colibri.EncodingSSZ
		}
		data, err := f.respond(r.Context(), request)
		if err != nil {
			http.Error(w, err.Error(), http.StatusNotFound)
			return
		}
		w.Write(data)
	}
	var wrongCalls atomic.Int32
	down := httptest.NewServer(http.NotFoundHandler())
	defer down.Close()
	wrong := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		wrongCalls.Add(1)
		io.WriteString(w, `{"jsonrpc":"2.0","id":1,"error":{"code":-32602,"message":"unknown block"}}`)
	}))
	defer wrong.Close()
	good := httptest.NewServer(http.HandlerFunc(serve))
	defer good.Close()

	f, _ = loadFixture(t, filepath.Join(testdata(t), "eth_getBalance_electra"))
	client, err := colibri.New(f.ChainID, colibri.WithProvers(), colibri.WithEthRPCs(down.URL, wrong.URL, good.URL),
		colibri.WithBeaconAPIs(good.URL), colibri.WithCheckpointz(good.URL),
		colibri.WithMaxLatestAge(0), colibri.WithSkipForkSchedule(true))
	if err != nil {
		t.Fatal(err)
	}
	result, err := client.RPC(t.Context(), f.Method, f.params()...)
	if err != nil {
		t.Fatal(err)
	}
	assertJSON(t, result, f.ExpectedResult)
	if n := wrongCalls.Load(); n != 1 {
		t.Errorf("the server with the wrong answer was asked %d times", n)
	}
}

func TestProxyMode(t *testing.T) {
	const key = "s3cr3tApiKey0123456789"
	var request map[string]any
	prover := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if err := json.NewDecoder(r.Body).Decode(&request); err != nil {
			t.Error(err)
		}
		http.Error(w, "401 from https://rpc.example/v2/"+key, http.StatusBadGateway)
	}))
	defer prover.Close()
	if err := colibri.RegisterStorage(&colibri.MemoryStorage{}); err != nil {
		t.Fatal(err)
	}
	signer := "0x" + strings.Repeat("ab", 20)
	client, err := colibri.New(colibri.Mainnet, colibri.WithProverMode(colibri.ProverProxy), colibri.WithProvers(prover.URL),
		colibri.WithEthRPCs("https://rpc.example/v2/"+key, "https://rpc2.example"), colibri.WithBeaconAPIs("https://beacon.example"),
		colibri.WithCheckpointWitnessKeys(signer), colibri.WithLocalFallback(false), colibri.WithSkipForkSchedule(true))
	if err != nil {
		t.Fatal(err)
	}
	_, err = client.RPC(t.Context(), "eth_blockNumber")
	var rpcErr *colibri.RPCError
	if !errors.As(err, &rpcErr) || !strings.HasPrefix(rpcErr.Message, "remote proof failed (no local proving)") {
		t.Fatalf("got %v, want the failure of the prover", err)
	}
	for field, want := range map[string]string{
		"rpc": "https://rpc.example/v2/" + key + ",https://rpc2.example", "beacon": "https://beacon.example", "signers": signer,
	} {
		if request[field] != want {
			t.Errorf("%s: got %v, want %v", field, request[field], want)
		}
	}
	if strings.Contains(err.Error(), key) {
		t.Errorf("the error contains the API key of the RPC node: %v", err)
	}
}

func TestLightClientRequests(t *testing.T) {
	if err := colibri.RegisterStorage(&colibri.MemoryStorage{}); err != nil {
		t.Fatal(err)
	}
	for fullBlock, want := range map[bool]string{false: "eth_getBlockHeader", true: "eth_getBlockByNumber"} {
		ctx, cancel := context.WithCancel(t.Context())
		var method string
		client, err := colibri.New(colibri.Mainnet, colibri.WithSkipForkSchedule(true), colibri.WithLocalFallback(false),
			colibri.WithRequestHandler(colibri.RequestHandlerFunc(func(_ context.Context, r *colibri.DataRequest) ([]byte, error) {
				defer cancel()
				var payload struct{ Method string }
				err := json.Unmarshal(r.Payload, &payload)
				method = payload.Method
				return nil, errors.Join(err, errors.New("offline"))
			})))
		if err != nil {
			t.Fatal(err)
		}
		if err := client.RunLightClient(ctx, colibri.LightClientOptions{FullBlock: fullBlock, OnError: func(error) { cancel() }}); !errors.Is(err, context.Canceled) {
			t.Errorf("got %v", err)
		}
		if method != want {
			t.Errorf("FullBlock=%v requests %q, want %q", fullBlock, method, want)
		}
	}
}

func TestUnproofableMethod(t *testing.T) {
	if err := colibri.RegisterStorage(&colibri.MemoryStorage{}); err != nil {
		t.Fatal(err)
	}
	answer := `{"jsonrpc":"2.0","id":1,"result":"0x3b9aca00"}`
	client, err := colibri.New(colibri.Mainnet, colibri.WithRequestHandler(colibri.RequestHandlerFunc(
		func(_ context.Context, r *colibri.DataRequest) ([]byte, error) {
			if r.Type != colibri.RequestEthRPC || r.ChainID != colibri.Mainnet {
				t.Errorf("unexpected request %+v", r)
			}
			if answer == "" {
				return nil, errors.New("bad\x00tail")
			}
			return []byte(answer), nil
		})))
	if err != nil {
		t.Fatal(err)
	}
	if result, err := client.RPC(t.Context(), "eth_gasPrice"); err != nil || string(result) != `"0x3b9aca00"` {
		t.Errorf("got %s, %v", result, err)
	}
	var rpcErr *colibri.RPCError
	for _, test := range []struct{ answer, method, want string }{
		{`{"jsonrpc":"2.0","id":1,"error":{"code":-32000,"message":"no gas"}}`, "eth_gasPrice", "no gas"},
		{"", "eth_gasPrice", "bad"},
		{"", "eth_unknownMethod", "not supported"},
	} {
		answer = test.answer
		if _, err := client.RPC(t.Context(), test.method); !errors.As(err, &rpcErr) || !strings.Contains(rpcErr.Message, test.want) {
			t.Errorf("got %v, want an RPCError with %q", err, test.want)
		}
	}
}

func TestBeaconAPIRouting(t *testing.T) {
	f, recorded := loadFixture(t, filepath.Join(testdata(t), "trusted_block1"))
	proof, err := recorded.CreateProof(t.Context(), f.Method, f.params()...)
	if err != nil {
		t.Fatal(err)
	}
	var proverCalls, nodeCalls atomic.Int32
	count := func(n *atomic.Int32) *httptest.Server {
		s := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			n.Add(1)
			http.NotFound(w, r)
		}))
		t.Cleanup(s.Close)
		return s
	}
	prover, node := count(&proverCalls), count(&nodeCalls)
	client, err := colibri.New(f.ChainID, colibri.WithProvers(prover.URL), colibri.WithEthRPCs(node.URL),
		colibri.WithBeaconAPIs(node.URL), colibri.WithCheckpointz(node.URL),
		colibri.WithTrustedCheckpoint(f.TrustedBlockhash), colibri.WithMaxLatestAge(0))
	if err != nil {
		t.Fatal(err)
	}
	var httpErr *colibri.HTTPError
	var proofErr *colibri.ProofError
	_, err = client.CreateProof(t.Context(), f.Method, f.params()...)
	if !errors.As(err, &proofErr) || !errors.As(err, &httpErr) || proverCalls.Load() != 0 || nodeCalls.Load() == 0 {
		t.Errorf("CreateProof: %v, %d prover and %d node requests", err, proverCalls.Load(), nodeCalls.Load())
	}
	nodeCalls.Store(0)
	var verificationErr *colibri.VerificationError
	_, err = client.VerifyProof(t.Context(), proof, f.Method, f.params()...)
	if !errors.As(err, &verificationErr) || !errors.As(err, &httpErr) || proverCalls.Load() == 0 || nodeCalls.Load() != 0 {
		t.Errorf("VerifyProof: %v, %d prover and %d node requests", err, proverCalls.Load(), nodeCalls.Load())
	}
}

func TestHandlerWithWrongAnswerEnds(t *testing.T) {
	var f *fixture
	calls := 0
	handler := colibri.RequestHandlerFunc(func(ctx context.Context, r *colibri.DataRequest) ([]byte, error) {
		if strings.Contains(string(r.Payload), `"eth_getProof"`) {
			calls++
			return []byte(`{"jsonrpc":"2.0","id":1,"error":{"code":-32602,"message":"unknown block"}}`), nil
		}
		return f.respond(ctx, r)
	})
	f, client := loadFixture(t, filepath.Join(testdata(t), "eth_getBalance_electra"), colibri.WithRequestHandler(handler))
	ctx, cancel := context.WithTimeout(t.Context(), 10*time.Second)
	defer cancel()
	var rpcErr *colibri.RPCError
	if _, err := client.RPC(ctx, f.Method, f.params()...); !errors.As(err, &rpcErr) || calls != 1 {
		t.Errorf("got %v after %d calls, want an RPCError after one", err, calls)
	}
}

func TestJSONRPCErrorHasNoAPIKey(t *testing.T) {
	const key = "s3cr3tApiKey0123456789"
	if err := colibri.RegisterStorage(&colibri.MemoryStorage{}); err != nil {
		t.Fatal(err)
	}
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		io.WriteString(w, `{"jsonrpc":"2.0","id":1,"error":{"code":-32000,"message":"bad key `+key+`"}}`)
	}))
	defer server.Close()
	client, err := colibri.New(colibri.Mainnet, colibri.WithEthRPCs(server.URL+"/v2/"+key))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := client.RPC(t.Context(), "eth_gasPrice"); err == nil || strings.Contains(err.Error(), key) {
		t.Errorf("got %v, want an error without the API key", err)
	}
}

func TestVerifyProofPassesWitnessKeys(t *testing.T) {
	f, client := loadFixture(t, filepath.Join(testdata(t), "eth_getBalance1"))
	proof, err := client.CreateProof(t.Context(), f.Method, f.params()...)
	if err != nil {
		t.Fatal(err)
	}
	// The error of the core shows that it got the keys.
	colibri.SetUncheckedWitnessKeys(client, "0x"+strings.Repeat("ab", 21))
	if _, err := client.VerifyProof(t.Context(), proof, f.Method, f.params()...); err == nil || !strings.Contains(err.Error(), "invalid witness keys") {
		t.Errorf("got %v, want an error about the witness keys", err)
	}
}
