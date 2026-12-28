// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

package colibri

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net/http"
	"regexp"
	"slices"
	"strings"
	"sync"
	"time"

	"github.com/corpus-core/colibri-stateless-go/v3/internal/capi"
)

// Client sends RPC requests for one chain and verifies the results. Create it with [New].
type Client struct {
	chainID   uint64
	l1ChainID uint64
	config    config
	redactor  *redactor
}

// New creates a client for a chain. Without options it uses the public endpoints of the chain,
// see [DefaultProvers], [DefaultEthRPCs], [DefaultBeaconAPIs] and [DefaultCheckpointz].
func New(chainID uint64, options ...Option) (*Client, error) {
	c := &Client{
		chainID: chainID,
		config: config{
			provers:        DefaultProvers(chainID),
			ethRPCs:        DefaultEthRPCs(chainID),
			beaconAPIs:     DefaultBeaconAPIs(chainID),
			checkpointz:    DefaultCheckpointz(chainID),
			accessList:     true,
			localFallback:  true,
			maxLatestAge:   defaultMaxLatestAge,
			requestTimeout: defaultRequestTimeout,
			httpClient:     &http.Client{},
		},
	}
	for _, option := range options {
		option(&c.config)
	}
	if err := c.config.validate(); err != nil {
		return nil, fmt.Errorf("colibri: %w", err)
	}
	if err := useDefaultStorage(); err != nil {
		return nil, err
	}
	c.config.httpClient = withoutForeignRedirects(c.config.httpClient)
	c.l1ChainID = capi.L1ChainID(chainID)
	c.redactor = newRedactor(slices.Concat(c.config.provers, c.config.ethRPCs, c.config.l1EthRPCs,
		c.config.beaconAPIs, c.config.checkpointz, c.config.obliviousNodes))
	return c, nil
}

// ChainID returns the chain of the client.
func (c *Client) ChainID() uint64 { return c.chainID }

// MethodSupport returns how the client handles a method, see [MethodSupport].
func (c *Client) MethodSupport(method string, params ...any) (MethodType, error) {
	return methodSupport(c.chainID, c.config.verifyFlags(), method, params)
}

// RPC executes a request and returns its result as JSON. The params are encoded as JSON; use
// [json.RawMessage] for values which are encoded already.
//
// The result is verified if [Client.MethodSupport] returns [MethodProofable]. For a method with
// [MethodUnproofable], such as eth_gasPrice, it is the answer of the RPC node WITHOUT verification.
// This includes eth_estimateGas without [PrivacyBasic], and the block tags pending and earliest.
//
// A reverted call returns a [*RevertError], every other failure reported by the core an
// [*RPCError]. If ctx ends, its error is returned.
func (c *Client) RPC(ctx context.Context, method string, params ...any) (json.RawMessage, error) {
	encoded, err := encodeRequest(method, params)
	if err != nil {
		return nil, err
	}
	if c.config.trustedCheckpoint != "" {
		if err := SetCheckpoint(c.chainID, c.config.trustedCheckpoint); err != nil {
			return nil, err
		}
	}
	mode := c.config.resolvedMode()
	call, err := capi.NewRPC(method, encoded, c.chainID, c.config.proverFlags(), c.config.verifyFlags(),
		mode.native(), c.config.maxLatestAgeSeconds())
	if err != nil {
		return nil, fmt.Errorf("colibri: %s: %w", method, err)
	}
	defer call.Free()

	if mode == ProverProxy {
		err = call.SetProxyURLs(strings.Join(c.config.ethRPCs, ","), strings.Join(c.config.beaconAPIs, ","))
		if err != nil {
			return nil, fmt.Errorf("colibri: %s: %w", method, err)
		}
	}
	if c.config.witnessKeys != "" {
		if err := call.SetWitnessKeys(c.config.witnessKeys); err != nil {
			return nil, fmt.Errorf("colibri: %s: %w", method, err)
		}
	}
	// In local mode no prover may be involved, not even for Beacon API data.
	return c.run(ctx, call, mode != ProverLocal, func(message string, failed []error) error {
		return &RPCError{Message: message, RequestErrors: failed}
	})
}

// CreateProof creates a proof for a request in this process, whatever the prover mode is. A
// failure reported by the core is a [*ProofError].
func (c *Client) CreateProof(ctx context.Context, method string, params ...any) ([]byte, error) {
	encoded, err := encodeRequest(method, params)
	if err != nil {
		return nil, err
	}
	call, err := capi.NewProver(method, encoded, c.chainID, c.config.proverFlags())
	if err != nil {
		return nil, fmt.Errorf("colibri: %s: %w", method, err)
	}
	defer call.Free()

	_, err = c.run(ctx, call, false, func(message string, failed []error) error {
		return &ProofError{Message: message, RequestErrors: failed}
	})
	if err != nil {
		return nil, err
	}
	proof, err := call.Proof()
	if err != nil {
		return nil, fmt.Errorf("colibri: %s: %w", method, err)
	}
	return proof, nil
}

// VerifyProof verifies that proof answers the request and returns the result as JSON. It may
// fetch sync committee updates. A reverted call returns a [*RevertError]. If the proof is invalid or
// could not be checked, the error is a [*VerificationError].
func (c *Client) VerifyProof(ctx context.Context, proof []byte, method string, params ...any) (json.RawMessage, error) {
	encoded, err := encodeRequest(method, params)
	if err != nil {
		return nil, err
	}
	call, err := capi.NewVerifier(proof, method, encoded, c.chainID, c.config.trustedCheckpoint,
		c.config.verifyFlags(), c.config.maxLatestAgeSeconds())
	if errors.Is(err, capi.ErrCreate) {
		// The core refuses bytes which are no proof without a reason. The decoder knows it.
		message := "invalid proof"
		var proofErr *ProofError
		if _, err := DecodeProof(proof); errors.As(err, &proofErr) {
			message = proofErr.Message
		}
		return nil, &VerificationError{Message: message}
	}
	if err != nil {
		return nil, fmt.Errorf("colibri: %s: %w", method, err)
	}
	defer call.Free()

	if c.config.witnessKeys != "" {
		if err := call.SetWitnessKeys(c.config.witnessKeys); err != nil {
			return nil, fmt.Errorf("colibri: %s: %w", method, err)
		}
	}
	return c.run(ctx, call, c.config.resolvedMode() != ProverLocal, func(message string, failed []error) error {
		return &VerificationError{Message: message, RequestErrors: failed}
	})
}

// LightClientOptions configures [Client.RunLightClient].
type LightClientOptions struct {
	// Interval is the time between two requests, by default 12 seconds, one Ethereum slot.
	Interval time.Duration
	// FullBlock fetches whole blocks instead of headers. This helps if many transactions or
	// receipts of recent blocks are requested.
	FullBlock bool
	// OnError is called if a request failed. The next one is sent after the interval as usual.
	OnError func(error)
}

// RunLightClient keeps the latest verified block header cached until ctx ends, and then returns
// the error of ctx. The cache is shared by all clients of the process. Run it in a goroutine and use
// [ProverLightClient] for the client:
//
//	go client.RunLightClient(ctx, colibri.LightClientOptions{})
func (c *Client) RunLightClient(ctx context.Context, options LightClientOptions) error {
	interval := options.Interval
	if interval <= 0 {
		interval = 12 * time.Second
	}
	method, params := "eth_getBlockHeader", []any{"latest"}
	if options.FullBlock {
		method, params = "eth_getBlockByNumber", []any{"latest", false}
	}
	for {
		_, err := c.RPC(ctx, method, params...)
		if ctx.Err() == nil && err != nil && options.OnError != nil {
			options.OnError(err)
		}
		if err := sleep(ctx, interval); err != nil {
			return err
		}
	}
}

// status is the JSON status of a context, see c4_rpc_execute_json_status in src/api/colibri.h.
type status struct {
	Status   string          `json:"status"`
	Result   json.RawMessage `json:"result"`
	Data     string          `json:"data"`
	Error    string          `json:"error"`
	Requests []statusRequest `json:"requests"`
}

// statusRequest is a data request in the JSON status, see c4i_add_data_request.
type statusRequest struct {
	ReqPtr      uint64          `json:"req_ptr,string"`
	Type        RequestType     `json:"type"`
	ChainID     uint64          `json:"chain_id"`
	Method      string          `json:"method"`
	URL         string          `json:"url"`
	Payload     json.RawMessage `json:"payload"`
	Encoding    Encoding        `json:"encoding"`
	ExcludeMask uint32          `json:"exclude_mask,string"`
	TTL         uint32          `json:"ttl"`
	Delay       uint32          `json:"delay"`
}

// pendingRequest is a data request with its handle in the core and its response.
type pendingRequest struct {
	DataRequest
	handle      uint64
	excludeMask uint32        // bit 1<<i is set if the core rejected a response of server i
	delay       time.Duration // time to wait before the request

	response  []byte
	nodeIndex uint16
	err       error
}

func newPendingRequest(r statusRequest) *pendingRequest {
	return &pendingRequest{
		DataRequest: DataRequest{
			Type:     r.Type,
			ChainID:  r.ChainID,
			Method:   strings.ToUpper(r.Method),
			URL:      r.URL,
			Payload:  r.Payload,
			Encoding: r.Encoding,
			TTL:      time.Duration(r.TTL) * time.Second,
		},
		handle:      r.ReqPtr,
		excludeMask: r.ExcludeMask,
		delay:       time.Duration(r.Delay) * time.Millisecond,
	}
}

// run executes call and answers its data requests until it is done. beaconFromProver sends Beacon
// API requests to the provers, if there are any.
func (c *Client) run(ctx context.Context, call *capi.Context, beaconFromProver bool, fail func(string, []error) error) (json.RawMessage, error) {
	var failed []error
	for {
		if err := ctx.Err(); err != nil {
			return nil, err
		}
		text, err := call.Execute()
		if err != nil {
			return nil, fmt.Errorf("colibri: %w", err)
		}
		var s status
		if err := json.Unmarshal([]byte(text), &s); err != nil {
			return nil, fmt.Errorf("colibri: unexpected status of the core: %w", err)
		}
		switch s.Status {
		case "success":
			return s.Result, nil
		case "revert":
			return nil, &RevertError{Data: s.Data}
		case "error":
			return nil, fail(c.redactor.clean(s.Error), failed)
		case "pending":
			if len(s.Requests) == 0 {
				return nil, errors.New("colibri: the core waits without a data request")
			}
		default:
			return nil, fmt.Errorf("colibri: unknown status %q of the core", s.Status)
		}
		errs, err := c.answer(ctx, s.Requests, beaconFromProver)
		if err != nil {
			return nil, err
		}
		failed = append(failed, errs...)
	}
}

// answer fetches all requests in parallel and hands the results to the core. It only returns after
// all fetches ended, also if ctx is canceled: the caller frees the requests afterwards.
func (c *Client) answer(ctx context.Context, pending []statusRequest, beaconFromProver bool) (failed []error, err error) {
	var wg sync.WaitGroup
	requests := make([]*pendingRequest, len(pending))
	for i := range pending {
		r := newPendingRequest(pending[i])
		requests[i] = r
		wg.Add(1)
		go func() {
			defer wg.Done()
			r.response, r.nodeIndex, r.err = c.fetch(ctx, r, beaconFromProver)
		}()
	}
	wg.Wait()
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	for _, r := range requests {
		if r.err == nil {
			err = capi.SetResponse(r.handle, r.response, r.nodeIndex)
		} else {
			failed = append(failed, r.err)
			err = capi.SetError(r.handle, c.redactor.clean(r.err.Error()), r.nodeIndex)
		}
		if err != nil {
			return nil, fmt.Errorf("colibri: %w", err)
		}
	}
	return failed, nil
}

// sleep waits for d or until ctx ends.
func sleep(ctx context.Context, d time.Duration) error {
	timer := time.NewTimer(d)
	defer timer.Stop()
	select {
	case <-ctx.Done():
		return ctx.Err()
	case <-timer.C:
		return nil
	}
}

// methodName matches the names of RPC methods. The core copies the name into JSON as it is.
var methodName = regexp.MustCompile(`^[A-Za-z0-9_]+$`)

// encodeRequest checks the method and returns the JSON array of the params.
func encodeRequest(method string, params []any) (string, error) {
	if !methodName.MatchString(method) {
		return "", fmt.Errorf("colibri: invalid method name %q", method)
	}
	return encodeParams(params)
}

// encodeParams returns the JSON array of the params.
func encodeParams(params []any) (string, error) {
	if len(params) == 0 {
		return "[]", nil
	}
	encoded, err := encodeJSON(params)
	if err != nil {
		return "", fmt.Errorf("colibri: encode params: %w", err)
	}
	return encoded, nil
}

// encodeJSON does not escape HTML characters, unlike json.Marshal: the core compares and hashes
// strings without decoding such escapes.
func encodeJSON(value any) (string, error) {
	var buf bytes.Buffer
	encoder := json.NewEncoder(&buf)
	encoder.SetEscapeHTML(false)
	if err := encoder.Encode(value); err != nil {
		return "", err
	}
	return strings.TrimSuffix(buf.String(), "\n"), nil
}
