// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

package colibri

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"math"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

const secret = "s3cr3t-Api%2Fkey-0123456789"

// offline is a request handler without any data, so no test depends on the network.
var offline = RequestHandlerFunc(func(context.Context, *DataRequest) ([]byte, error) {
	return nil, errors.New("offline")
})

func newClient(t *testing.T, chainID uint64, options ...Option) *Client {
	t.Helper()
	if err := RegisterStorage(&MemoryStorage{}); err != nil {
		t.Fatal(err)
	}
	c, err := New(chainID, options...)
	if err != nil {
		t.Fatal(err)
	}
	return c
}

// ethRPC returns a pending request for an RPC node.
func ethRPC() *pendingRequest {
	return newPendingRequest(statusRequest{Type: RequestEthRPC, ChainID: Mainnet, Method: "post", Encoding: EncodingJSON})
}

// serve starts a server that is stopped at the end of the test.
func serve(t *testing.T, handler http.HandlerFunc) *httptest.Server {
	server := httptest.NewServer(handler)
	t.Cleanup(server.Close)
	return server
}

func TestNewRejectsInvalidOptions(t *testing.T) {
	root := "0x" + strings.Repeat("ab", 32)
	address := strings.Repeat("cd", 20)
	for name, option := range map[string]Option{
		"URL without scheme":     WithProvers("example.com/" + secret),
		"URL without host":       WithEthRPCs("https:///" + secret),
		"unparsable URL":         WithBeaconAPIs("https://[::1/" + secret),
		"other scheme":           WithCheckpointz("ftp://example.com"),
		"short checkpoint":       WithTrustedCheckpoint(root[:64]),
		"checkpoint without 0x":  WithTrustedCheckpoint(root[2:] + "ab"),
		"checkpoint not hex":     WithTrustedCheckpoint("0x" + strings.Repeat("zz", 32)),
		"witness keys no 0x":     WithCheckpointWitnessKeys(address),
		"witness keys too short": WithCheckpointWitnessKeys("0x" + address[2:]),
		"witness keys empty hex": WithCheckpointWitnessKeys("0x"),
		"unknown prover mode":    WithProverMode(17),
		"unknown privacy mode":   WithPrivacyMode(-1),
		"negative age":           WithMaxLatestAge(-1),
		"negative timeout":       WithRequestTimeout(-1),
		"no HTTP client":         WithHTTPClient(nil),
		"remote without prover": func(c *config) {
			WithProverMode(ProverRemote)(c)
			WithProvers()(c)
		},
		"quote in proxy mode": func(c *config) {
			WithProverMode(ProverProxy)(c)
			WithEthRPCs(`https://rpc.example/"` + secret)(c)
		},
		"comma in proxy mode": func(c *config) {
			WithProverMode(ProverProxy)(c)
			WithBeaconAPIs("https://beacon.example/a,b")(c)
		},
	} {
		_, err := New(Mainnet, option)
		if err == nil {
			t.Errorf("%s: no error", name)
		} else if strings.Contains(err.Error(), secret) {
			t.Errorf("%s: the error contains the API key: %v", name, err)
		}
	}
	newClient(t, Mainnet, WithTrustedCheckpoint(root), WithCheckpointWitnessKeys("0x"+address+address))
}

func TestFlagsAndModes(t *testing.T) {
	c := newClient(t, Mainnet)
	if p, v := c.config.proverFlags(), c.config.verifyFlags(); p != 0 || v != 0 {
		t.Errorf("default flags: prover %#x, verify %#x", p, v)
	}
	c = newClient(t, Mainnet, WithIncludeCode(true), WithAccessList(false), WithZKProof(true), WithLogsCompleteness(true),
		WithSkipWSPCheck(true), WithSkipForkSchedule(true), WithLocalFallback(false), WithObliviousNodes("https://node.example"))
	if got, want := c.config.proverFlags(), uint32(1|1<<6|1<<7|1<<12); got != want {
		t.Errorf("prover flags %#x, want %#x", got, want)
	}
	if got, want := c.config.verifyFlags(), uint32(1<<1|1<<6|1<<7|1<<9|1<<12|1<<13|1<<14); got != want {
		t.Errorf("verify flags %#x, want %#x", got, want)
	}
	if got := newClient(t, Mainnet, WithPrivacyMode(PrivacyBasic)).config.verifyFlags(); got != 1<<1 {
		t.Errorf("privacy flags %#x", got)
	}

	for want, options := range map[int][]Option{
		0: {WithProvers()},
		1: {},
		2: {WithProverMode(ProverHybrid)},
		3: {WithProverMode(ProverProxy)},
		4: {WithProverMode(ProverLightClient)},
	} {
		c := newClient(t, Mainnet, options...)
		if got := c.config.resolvedMode().native(); got != want {
			t.Errorf("native mode %d, want %d", got, want)
		}
	}
	for age, want := range map[time.Duration]uint64{0: 0, time.Millisecond: 1, time.Second: 1, 61 * time.Second: 61, math.MaxInt64: math.MaxInt64/uint64(time.Second) + 1} {
		c.config.maxLatestAge = age
		if got := c.config.maxLatestAgeSeconds(); got != want {
			t.Errorf("maximum age %v: got %d seconds, want %d", age, got, want)
		}
	}
}

func TestServerSelection(t *testing.T) {
	lists := []Option{
		WithProvers("https://prover"), WithEthRPCs("https://rpc"), WithBeaconAPIs("https://beacon"),
		WithCheckpointz("https://checkpoint"),
	}
	l1 := newClient(t, Mainnet, lists...)
	oblivious := newClient(t, Mainnet, append(lists, WithObliviousNodes("https://oblivious"))...)
	noProver := newClient(t, Mainnet, append(lists, WithProvers())...)
	// RollupX settles on another chain than its own ID.
	l2 := newClient(t, RollupX, lists...)
	l2own := newClient(t, RollupX, append(lists, WithL1EthRPCs("https://l1"))...)
	if l2.l1ChainID == RollupX || len(DefaultEthRPCs(l2.l1ChainID)) == 0 {
		t.Fatalf("unexpected L1 %d of RollupX", l2.l1ChainID)
	}
	getProof := json.RawMessage(`{"method":"eth_getProof","params":[]}`)

	for name, test := range map[string]struct {
		client           *Client
		request          DataRequest
		beaconFromProver bool
		want             []string
	}{
		"checkpoint":              {l1, DataRequest{Type: RequestCheckpointz}, true, []string{"https://checkpoint", "https://beacon"}},
		"prover":                  {l1, DataRequest{Type: RequestProver}, false, []string{"https://prover"}},
		"beacon":                  {l1, DataRequest{Type: RequestBeaconAPI}, false, []string{"https://beacon"}},
		"beacon from prover":      {l1, DataRequest{Type: RequestBeaconAPI}, true, []string{"https://prover"}},
		"beacon without prover":   {noProver, DataRequest{Type: RequestBeaconAPI}, true, []string{"https://beacon"}},
		"own chain":               {l1, DataRequest{Type: RequestEthRPC, ChainID: Mainnet, Payload: getProof}, false, []string{"https://rpc"}},
		"oblivious proof":         {oblivious, DataRequest{Type: RequestEthRPC, ChainID: Mainnet, Payload: getProof}, false, []string{"https://oblivious"}},
		"oblivious other method":  {oblivious, DataRequest{Type: RequestEthRPC, ChainID: Mainnet, Payload: json.RawMessage(`{"method":"eth_call"}`)}, false, []string{"https://rpc"}},
		"no chain":                {l1, DataRequest{Type: RequestEthRPC}, false, nil},
		"foreign chain":           {l1, DataRequest{Type: RequestEthRPC, ChainID: Gnosis}, false, nil},
		"own chain of L2":         {l2, DataRequest{Type: RequestEthRPC, ChainID: RollupX}, false, []string{"https://rpc"}},
		"L1 of L2":                {l2, DataRequest{Type: RequestEthRPC, ChainID: l2.l1ChainID}, false, DefaultEthRPCs(l2.l1ChainID)},
		"L1 of L2 with own nodes": {l2own, DataRequest{Type: RequestEthRPC, ChainID: l2.l1ChainID}, false, []string{"https://l1"}},
		"unknown type":            {l1, DataRequest{Type: "intern"}, false, nil},
	} {
		if got := test.client.servers(&test.request, test.beaconFromProver); !slices.Equal(got, test.want) {
			t.Errorf("%s: got %v, want %v", name, got, test.want)
		}
	}
}

func TestFetchHTTP(t *testing.T) {
	var seen *http.Request
	var body string
	good := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		data, _ := io.ReadAll(r.Body)
		seen, body = r.Clone(context.Background()), string(data)
		io.WriteString(w, "answer")
	}))
	defer good.Close()
	bad := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.WriteHeader(http.StatusTooManyRequests)
		io.WriteString(w, "limit reached for "+r.URL.String())
	}))
	defer bad.Close()

	c := newClient(t, Mainnet, WithProvers(bad.URL+"/v2/"+secret, good.URL+"/base/"))
	request := newPendingRequest(statusRequest{Type: RequestProver, Method: "post", URL: "/proof/x?y=1", Encoding: EncodingSSZ, TTL: 12, Payload: json.RawMessage(`{"a":1}`)})
	response, index, err := c.fetch(t.Context(), request, false)
	if err != nil || string(response) != "answer" || index != 1 {
		t.Fatalf("got %q from server %d, %v", response, index, err)
	}
	if seen.Method != "POST" || seen.URL.String() != "/base/proof/x?y=1" || body != `{"a":1}` {
		t.Errorf("wrong request: %s %s %s", seen.Method, seen.URL, body)
	}
	for header, want := range map[string]string{
		"Accept": "application/octet-stream", "Content-Type": "application/json", "Cache-Control": "max-age=12",
	} {
		if got := seen.Header.Get(header); got != want {
			t.Errorf("%s: %q, want %q", header, got, want)
		}
	}
	if seen.Header.Get("Colibri-Version") == "" {
		t.Error("the version for the prover is missing")
	}

	request.excludeMask = 1 << 1
	_, _, err = c.fetch(t.Context(), request, false)
	var httpErr *HTTPError
	if !errors.As(err, &httpErr) || httpErr.StatusCode != http.StatusTooManyRequests {
		t.Fatalf("got %v, want the error of the first server", err)
	}
	if text := err.Error(); strings.Contains(text, "s3cr3t") || !strings.Contains(text, "limit reached") || !strings.Contains(text, bad.URL) {
		t.Errorf("wrong message: %s", text)
	}

	request.excludeMask = 1<<0 | 1<<1
	if _, _, err = c.fetch(t.Context(), request, false); err == nil || !strings.Contains(err.Error(), "excluded") {
		t.Errorf("got %v although all servers are excluded", err)
	}
}

func TestTransportErrorHasNoAPIKey(t *testing.T) {
	closed := httptest.NewServer(http.NotFoundHandler())
	closed.Close()
	server := strings.Replace(closed.URL, "http://", "http://user:"+secret+"@", 1) + "/v2/" + secret + "?key=" + secret
	c := newClient(t, Mainnet, WithEthRPCs(server))
	_, _, err := c.fetch(t.Context(), ethRPC(), false)
	if err == nil || strings.Contains(err.Error(), "s3cr3t") || !strings.Contains(err.Error(), closed.URL) {
		t.Errorf("wrong error: %v", err)
	}
}

func TestRequestTimeout(t *testing.T) {
	release := make(chan struct{})
	slow := httptest.NewServer(http.HandlerFunc(func(http.ResponseWriter, *http.Request) { <-release }))
	defer slow.Close()
	defer close(release)
	c := newClient(t, Mainnet, WithEthRPCs(slow.URL), WithRequestTimeout(20*time.Millisecond))
	_, _, err := c.fetch(t.Context(), ethRPC(), false)
	if !errors.Is(err, context.DeadlineExceeded) {
		t.Errorf("got %v, want a timeout", err)
	}
}

func TestRedact(t *testing.T) {
	const host = "https://rpc.example"
	for _, server := range []string{
		host + "/v2/" + secret,
		host + "/eth?apiKey=" + secret + "&block=latest",
		host + "/eth?" + secret,
		host + "/eth#" + secret,
		"https://alice:" + secret + "@rpc.example/eth",
		"https://" + secret + "@rpc.example/eth",
	} {
		for _, form := range []string{secret, strings.Replace(secret, "%2F", "%2f", 1), strings.Replace(secret, "%2F", "/", 1)} {
			text := newRedactor([]string{"https://other.example", server}).clean("HTTP 401 from " + server + ": bad key " + form + " for latest block")
			if strings.Contains(text, "s3cr3t") || strings.Contains(text, "0123456789") {
				t.Errorf("%s: the key is still in %q", server, text)
			}
			if !strings.Contains(text, "rpc.example") || !strings.Contains(text, "latest block") {
				t.Errorf("%s: too much was removed: %q", server, text)
			}
		}
	}
	plain := "execution failed on mainnet.colibri-proof.tech"
	if got := newRedactor([]string{"https://mainnet.colibri-proof.tech/execution"}).clean(plain); got != plain {
		t.Errorf("got %q", got)
	}
}

func TestRPCReportsFailedRequests(t *testing.T) {
	bad := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		http.Error(w, "out of order", http.StatusServiceUnavailable)
	}))
	defer bad.Close()
	c := newClient(t, Mainnet, WithProvers(bad.URL), WithEthRPCs(bad.URL), WithBeaconAPIs(bad.URL), WithCheckpointz(bad.URL))
	_, err := c.RPC(t.Context(), "eth_getBalance", "0x"+strings.Repeat("00", 20), "latest")
	var rpcErr *RPCError
	var httpErr *HTTPError
	if !errors.As(err, &rpcErr) || !errors.As(err, &httpErr) || httpErr.StatusCode != http.StatusServiceUnavailable {
		t.Fatalf("got %v, want an RPCError with an HTTPError", err)
	}
}

func TestLocalModeDoesNotUseProvers(t *testing.T) {
	prover := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		t.Errorf("request to the prover: %s", r.URL)
	}))
	defer prover.Close()
	var requests atomic.Int32
	node := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		requests.Add(1)
		w.WriteHeader(http.StatusNotFound)
	}))
	defer node.Close()
	c := newClient(t, Mainnet, WithProverMode(ProverLocal), WithProvers(prover.URL), WithEthRPCs(node.URL),
		WithBeaconAPIs(node.URL), WithCheckpointz(node.URL))
	if _, err := c.RPC(t.Context(), "eth_getBalance", "0x"+strings.Repeat("00", 20), "latest"); err == nil {
		t.Error("no error although all requests fail")
	}
	if requests.Load() == 0 {
		t.Error("the nodes got no request")
	}
}

func TestLocalMethodNeedsNoServer(t *testing.T) {
	c := newClient(t, Mainnet, WithSkipForkSchedule(true), WithRequestHandler(RequestHandlerFunc(func(context.Context, *DataRequest) ([]byte, error) {
		t.Error("unexpected data request")
		return nil, errors.New("offline")
	})))
	result, err := c.RPC(t.Context(), "eth_chainId")
	if err != nil || string(result) != `"0x1"` {
		t.Errorf("got %s, %v", result, err)
	}
}

func TestCancelWaitsForRequests(t *testing.T) {
	ctx, cancel := context.WithCancel(t.Context())
	var running atomic.Int32
	c := newClient(t, Mainnet, WithRequestHandler(RequestHandlerFunc(func(ctx context.Context, _ *DataRequest) ([]byte, error) {
		running.Add(1)
		defer running.Add(-1)
		cancel()
		<-ctx.Done()
		time.Sleep(20 * time.Millisecond) // a handler that needs a moment to stop
		return []byte("{}"), nil
	})))
	_, err := c.RPC(ctx, "eth_getBalance", "0x"+strings.Repeat("00", 20), "latest")
	if !errors.Is(err, context.Canceled) {
		t.Errorf("got %v, want context.Canceled", err)
	}
	if n := running.Load(); n != 0 {
		t.Errorf("%d requests still use the freed context", n)
	}
	if _, err := c.RPC(ctx, "eth_chainId"); !errors.Is(err, context.Canceled) {
		t.Errorf("got %v for a canceled context", err)
	}
}

type panickingStorage struct{ MemoryStorage }

func (*panickingStorage) Get(string) ([]byte, error) { panic("disk on fire") }

// brokenStorage can not read, and must then not be asked to write.
type brokenStorage struct {
	MemoryStorage
	writes int
}

var errDisk = errors.New("disk on fire")

func (*brokenStorage) Get(string) ([]byte, error) { return nil, errDisk }
func (s *brokenStorage) Set(string, []byte) error { s.writes++; return nil }
func (s *brokenStorage) Delete(string) error      { s.writes++; return nil }

func TestUnreadableStateIsNotReplaced(t *testing.T) {
	c := newClient(t, Mainnet, WithTrustedCheckpoint("0x"+strings.Repeat("ab", 32)), WithRequestHandler(offline))
	if err := ResetCaches(); err != nil {
		t.Fatal(err)
	}
	broken := &brokenStorage{}
	if err := RegisterStorage(broken); err != nil {
		t.Fatal(err)
	}
	defer RegisterStorage(&MemoryStorage{})
	if err := SetCheckpoint(Mainnet, "0x"+strings.Repeat("ab", 32)); !errors.Is(err, errDisk) {
		t.Errorf("SetCheckpoint: got %v", err)
	}
	if _, err := c.RPC(t.Context(), "eth_getBalance", "0x"+strings.Repeat("00", 20), "latest"); !errors.Is(err, errDisk) {
		t.Errorf("RPC: got %v", err)
	}
	if broken.writes != 0 {
		t.Errorf("%d writes after a failed read", broken.writes)
	}
}

func TestStoragePanicBecomesError(t *testing.T) {
	c := newClient(t, Mainnet, WithRequestHandler(offline))
	if err := ResetCaches(); err != nil {
		t.Fatal(err)
	}
	if err := RegisterStorage(&panickingStorage{}); err != nil {
		t.Fatal(err)
	}
	defer RegisterStorage(&MemoryStorage{})
	_, err := c.RPC(t.Context(), "eth_getBalance", "0x"+strings.Repeat("00", 20), "latest")
	if err == nil || !strings.Contains(err.Error(), "disk on fire") {
		t.Fatalf("got %v, want the panic as error", err)
	}
	// The lock must be free again.
	if err := RegisterStorage(&MemoryStorage{}); err != nil {
		t.Fatal(err)
	}
	if _, err := c.RPC(t.Context(), "eth_chainId"); err != nil {
		t.Fatal(err)
	}
}

func TestConcurrentClients(t *testing.T) {
	var clients []*Client
	for _, chain := range []uint64{Mainnet, Sepolia, Gnosis} {
		clients = append(clients, newClient(t, chain, WithRequestHandler(offline)))
	}
	var wg sync.WaitGroup
	for i := range 30 {
		wg.Add(1)
		go func() {
			defer wg.Done()
			c := clients[i%len(clients)]
			if _, err := c.RPC(t.Context(), "eth_getBalance", "0x"+strings.Repeat("00", 20), "latest"); err == nil {
				t.Error("no error although all requests fail")
			}
			if _, err := c.RPC(t.Context(), "eth_chainId"); err != nil {
				t.Error(err)
			}
		}()
	}
	wg.Wait()
}

func TestRunLightClient(t *testing.T) {
	ctx, cancel := context.WithCancel(t.Context())
	c := newClient(t, Mainnet, WithRequestHandler(offline))
	failures := 0
	err := c.RunLightClient(ctx, LightClientOptions{Interval: time.Millisecond, OnError: func(error) {
		if failures++; failures == 3 {
			cancel()
		}
	}})
	if !errors.Is(err, context.Canceled) || failures != 3 {
		t.Errorf("got %v after %d failures", err, failures)
	}
}

func TestConfigureChain(t *testing.T) {
	// The core keeps a configuration for the lifetime of the process, also with -count=2.
	chainID := 0xcafe000000 + uint64(time.Now().UnixNano()&0xffffff)
	conf := map[string]any{
		"chain_type":              "ethereum",
		"chain_id":                chainID,
		"genesis_validators_root": "0x" + strings.Repeat("00", 32),
		"fork_epochs":             []uint64{0},
		"fork_versions":           []string{"0x00000000", "0x01000000"},
	}
	if err := ConfigureChain(conf); err != nil {
		t.Fatal(err)
	}
	if result, err := newClient(t, chainID, WithSkipForkSchedule(true), WithRequestHandler(offline)).RPC(t.Context(), "eth_chainId"); err != nil || string(result) != fmt.Sprintf(`"%#x"`, chainID) {
		t.Errorf("got %s, %v", result, err)
	}
	if err := ConfigureChain(map[string]any{"chain_id": 42}); err == nil || !strings.Contains(err.Error(), "chain_type") {
		t.Errorf("got %v, want an error about chain_type", err)
	}
	if err := ConfigureChain(func() {}); err == nil {
		t.Error("a function was accepted as configuration")
	}
}

func TestFileStorage(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "states")
	s, err := NewFileStorage(dir)
	if err != nil {
		t.Fatal(err)
	}
	const key = "../sync_1/../../x"
	if _, err := s.Get(key); !errors.Is(err, fs.ErrNotExist) {
		t.Errorf("empty storage: got %v", err)
	}
	for _, value := range []string{"first", ""} {
		if err := s.Set(key, []byte(value)); err != nil {
			t.Fatal(err)
		}
		if got, err := s.Get(key); err != nil || string(got) != value {
			t.Errorf("got %q, %v, want %q", got, err, value)
		}
	}
	files, _ := os.ReadDir(dir)
	parent, _ := os.ReadDir(filepath.Dir(dir))
	if len(files) != 1 || len(parent) != 1 {
		t.Errorf("unexpected files: %v, %v", files, parent)
	}
	if err := errors.Join(s.Delete(key), s.Delete(key)); err != nil {
		t.Error(err)
	}
	if _, err := s.Get(key); !errors.Is(err, fs.ErrNotExist) {
		t.Errorf("deleted value: got %v", err)
	}

	t.Setenv("C4_STATES_DIR", filepath.Join(dir, "env"))
	if s, err = NewFileStorage(""); err != nil || s.dir != filepath.Join(dir, "env") {
		t.Errorf("C4_STATES_DIR was ignored: %v, %v", s, err)
	}
	if err := RegisterStorage(nil); err == nil {
		t.Error("nil was accepted as storage")
	}
}

func TestEncodeParams(t *testing.T) {
	got, err := encodeParams([]any{"<a&b>", json.RawMessage(`{"to":"0x"}`), true, nil})
	if err != nil || got != `["<a&b>",{"to":"0x"},true,null]` {
		t.Errorf("got %s, %v", got, err)
	}
	if got, err := encodeParams(nil); err != nil || got != "[]" {
		t.Errorf("got %s, %v", got, err)
	}
}

func TestDefaultEndpoints(t *testing.T) {
	for _, chain := range []uint64{Mainnet, Sepolia, Gnosis, Chiado, RollupX, Arbitrum, Base, Optimism, Unichain, Zora, Ink} {
		newClient(t, chain) // validates the URLs
		if len(DefaultProvers(chain)) == 0 {
			t.Errorf("chain %d has no prover", chain)
		}
	}
	if len(DefaultProvers(999999)) == 0 || DefaultEthRPCs(999999) != nil {
		t.Error("wrong endpoints for an unknown chain")
	}
}

func TestDefaults(t *testing.T) {
	c := newClient(t, Mainnet)
	if c.config.maxLatestAge != 60*time.Second || c.config.requestTimeout != 30*time.Second {
		t.Errorf("got %v and %v", c.config.maxLatestAge, c.config.requestTimeout)
	}
}

func TestDelayBeforeRequest(t *testing.T) {
	calls := 0
	c := newClient(t, Mainnet, WithRequestHandler(RequestHandlerFunc(func(context.Context, *DataRequest) ([]byte, error) {
		calls++
		return []byte("{}"), nil
	})))
	start := time.Now()
	if _, _, err := c.fetch(t.Context(), newPendingRequest(statusRequest{Type: RequestEthRPC, Delay: 30}), false); err != nil || time.Since(start) < 30*time.Millisecond {
		t.Errorf("got %v after %v", err, time.Since(start))
	}
	ctx, cancel := context.WithCancel(t.Context())
	cancel()
	if _, _, err := c.fetch(ctx, newPendingRequest(statusRequest{Type: RequestEthRPC, Delay: 60_000}), false); !errors.Is(err, context.Canceled) || calls != 1 {
		t.Errorf("got %v after %d calls", err, calls)
	}
}

type roundTripper func(*http.Request) (*http.Response, error)

func (f roundTripper) RoundTrip(r *http.Request) (*http.Response, error) { return f(r) }

func TestCustomHTTPClient(t *testing.T) {
	used := errors.New("custom transport")
	c := newClient(t, Mainnet, WithEthRPCs("https://rpc.invalid"), WithHTTPClient(&http.Client{
		Transport: roundTripper(func(*http.Request) (*http.Response, error) { return nil, used })}))
	_, _, err := c.fetch(t.Context(), ethRPC(), false)
	var httpErr *HTTPError
	if !errors.As(err, &httpErr) || httpErr.Message != used.Error() {
		t.Errorf("got %v", err)
	}
}

func TestClientMethodSupportUsesOptions(t *testing.T) {
	for want, mode := range map[MethodType]PrivacyMode{MethodProofable: PrivacyNone, MethodLocal: PrivacyBasic} {
		if got, err := newClient(t, Mainnet, WithPrivacyMode(mode)).MethodSupport("eth_call"); err != nil || got != want {
			t.Errorf("privacy mode %d: got %v, %v, want %v", mode, got, err, want)
		}
	}
}

func TestStorageDeleteAndErrors(t *testing.T) {
	var m MemoryStorage
	m.Set("key", []byte("value"))
	m.Delete("key")
	m.Delete("key")
	if _, err := m.Get("key"); !errors.Is(err, fs.ErrNotExist) {
		t.Errorf("deleted value: got %v", err)
	}

	dir := t.TempDir()
	s, err := NewFileStorage(filepath.Join(dir, "states"))
	if err != nil {
		t.Fatal(err)
	}
	if info, err := os.Stat(s.dir); err != nil || info.Mode().Perm() != 0o700 {
		t.Errorf("others can access the state: %v, %v", info.Mode(), err)
	}
	// A directory in place of the file: an error, and no temporary file stays behind.
	if err := os.MkdirAll(filepath.Join(s.path("key"), "x"), 0o700); err != nil {
		t.Fatal(err)
	}
	if err := s.Set("key", []byte("value")); err == nil {
		t.Error("no error for a value that can not be written")
	}
	if files, _ := os.ReadDir(s.dir); len(files) != 1 {
		t.Errorf("temporary files were left: %v", files)
	}
	if err := os.WriteFile(filepath.Join(dir, "file"), nil, 0o600); err != nil {
		t.Fatal(err)
	}
	if _, err := NewFileStorage(filepath.Join(dir, "file", "states")); err == nil {
		t.Error("no error for a directory that can not be created")
	}
}

func TestErrorBodies(t *testing.T) {
	const key = "AbCdEf0123456789AbCdEf0123456789"
	var status int
	var body string
	server := serve(t, func(w http.ResponseWriter, _ *http.Request) {
		w.WriteHeader(status)
		io.WriteString(w, body)
	})
	c := newClient(t, Mainnet, WithEthRPCs(server.URL+"/v2/"+key))
	fetch := func(s int, b string) (string, error) {
		status, body = s, b
		response, _, err := c.fetch(t.Context(), ethRPC(), false)
		return string(response), err
	}

	// The limit of the message must not leave the first part of a key.
	for n := maxErrorMessage - len(key); n <= maxErrorMessage; n++ {
		if _, err := fetch(403, strings.Repeat("x", n)+key); err == nil || strings.Contains(err.Error(), key[:4]) {
			t.Fatalf("a part of the key is left: %v", err)
		}
	}
	if _, err := fetch(500, "oops\n\x1b[31mforged log line"); err == nil || strings.ContainsAny(err.Error(), "\n\x1b") {
		t.Errorf("control characters are left: %q", err)
	}
	if _, err := fetch(200, ""); err == nil || !strings.Contains(err.Error(), "empty") {
		t.Errorf("empty response: got %v", err)
	}
	if got, err := fetch(200, `{"error":{"message":"bad key `+key+`"}}`); err != nil || got != `{"error":{"message":"bad key ***"}}` {
		t.Errorf("JSON-RPC error: got %s, %v", got, err)
	}
	if got, err := fetch(200, "<p>"+key+"</p>"); err != nil || got != "<p>***</p>" {
		t.Errorf("no JSON: got %s, %v", got, err)
	}
	// Data must reach the verifier as it is.
	for _, data := range []string{`{"error":null,"result":"` + key + `"}`, `[{"result":"` + key + `"}]`} {
		if got, err := fetch(200, data); err != nil || got != data {
			t.Errorf("data was changed: got %s, %v, want %s", got, err, data)
		}
	}
}

func TestRedirects(t *testing.T) {
	var target string
	var foreign atomic.Int32
	other := serve(t, func(http.ResponseWriter, *http.Request) { foreign.Add(1) })
	server := serve(t, func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path == "/moved" {
			if ref := r.Header.Get("Referer"); ref != "" {
				t.Errorf("the Referer header contains %q", ref)
			}
			io.WriteString(w, "{}")
			return
		}
		http.Redirect(w, r, target, http.StatusTemporaryRedirect)
	})
	c := newClient(t, Mainnet, WithEthRPCs(server.URL+"/v2/"+secret))

	target = "/moved"
	if response, _, err := c.fetch(t.Context(), ethRPC(), false); err != nil || string(response) != "{}" {
		t.Errorf("same host: got %s, %v", response, err)
	}
	target = other.URL + "/" + secret
	if _, _, err := c.fetch(t.Context(), ethRPC(), false); err == nil || foreign.Load() != 0 || strings.Contains(err.Error(), "s3cr3t") {
		t.Errorf("other host: got %v after %d requests", err, foreign.Load())
	}
	target = "/loop"
	if _, _, err := c.fetch(t.Context(), ethRPC(), false); err == nil || !strings.Contains(err.Error(), "stopped after") {
		t.Errorf("loop: got %v", err)
	}

	c = newClient(t, Mainnet, WithEthRPCs(server.URL), WithHTTPClient(&http.Client{
		CheckRedirect: func(*http.Request, []*http.Request) error { return errors.New("no redirects") }}))
	target = "/moved"
	if _, _, err := c.fetch(t.Context(), ethRPC(), false); err == nil || !strings.Contains(err.Error(), "no redirects") {
		t.Errorf("own policy: got %v", err)
	}
}

func TestWrongAnswersEnd(t *testing.T) {
	var calls atomic.Int32
	server := serve(t, func(w http.ResponseWriter, _ *http.Request) {
		calls.Add(1)
		io.WriteString(w, `{"jsonrpc":"2.0","id":1}`)
	})
	for _, count := range []int{1, maxServers, maxServers + 1} {
		calls.Store(0)
		c := newClient(t, Mainnet, WithProvers(), WithSkipForkSchedule(true), WithEthRPCs(slices.Repeat([]string{server.URL}, count)...))
		ctx, cancel := context.WithTimeout(t.Context(), 10*time.Second)
		_, err := c.RPC(ctx, "eth_getTransactionReceipt", "0x"+strings.Repeat("11", 32))
		cancel()
		var rpcErr *RPCError
		if !errors.As(err, &rpcErr) || int(calls.Load()) != min(count, maxServers) {
			t.Errorf("%d servers: got %v after %d requests", count, err, calls.Load())
		}
	}
}

func TestMethodNames(t *testing.T) {
	c := newClient(t, Mainnet, WithRequestHandler(offline))
	for _, method := range []string{"", `eth_call","x":"`, "eth\x00call", "eth call"} {
		if _, err := c.RPC(t.Context(), method); err == nil || !strings.Contains(err.Error(), "invalid method") {
			t.Errorf("%q: got %v", method, err)
		}
	}
}
