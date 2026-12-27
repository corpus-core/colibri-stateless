// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

package colibri

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"strconv"
	"strings"
	"time"

	"github.com/corpus-core/colibri-stateless-go/v3/internal/capi"
)

const (
	maxServers      = 32        // DataRequest.ExcludeMask has 32 bits
	maxResponseSize = 512 << 20 // protects the process against endless responses
	maxErrorBody    = 1024      // part of an error response that is kept as message
)

// RequestType tells which kind of server a [DataRequest] is for.
type RequestType string

const (
	RequestBeaconAPI   RequestType = "beacon_api"  // Beacon API
	RequestEthRPC      RequestType = "eth_rpc"     // execution layer JSON-RPC
	RequestProver      RequestType = "prover"      // Colibri prover
	RequestCheckpointz RequestType = "checkpointz" // checkpoint server
)

// DataRequest is data the core needs to continue.
type DataRequest struct {
	Type RequestType `json:"type"`
	// ChainID is the chain of the data, which is the L1 for some requests of an L2.
	ChainID uint64 `json:"chain_id"`
	// Method is the HTTP method in lower case.
	Method string `json:"method"`
	// URL is the path and query below the URL of the server. It is empty for JSON-RPC.
	URL string `json:"url"`
	// Payload is the JSON body, if there is one.
	Payload json.RawMessage `json:"payload"`
	// Encoding of the response, "json" or "ssz".
	Encoding string `json:"encoding"`
	// ExcludeMask has bit 1<<i set if the server with index i gave a wrong answer before.
	ExcludeMask uint32 `json:"exclude_mask,string"`
	// TTL is the number of seconds a cached response may be used, 0 if unknown.
	TTL uint32 `json:"ttl"`
	// Delay is the time to wait before the request, in milliseconds. The client waits before it
	// calls a [RequestHandler].
	Delay uint32 `json:"delay"`
}

// RequestHandler answers data requests, for example from a cache or over another transport.
type RequestHandler interface {
	// HandleRequest returns the response body. It is called from several goroutines and should
	// return when ctx ends: the client can not return before.
	HandleRequest(ctx context.Context, request *DataRequest) ([]byte, error)
}

// RequestHandlerFunc is a function used as [RequestHandler].
type RequestHandlerFunc func(ctx context.Context, request *DataRequest) ([]byte, error)

// HandleRequest calls f.
func (f RequestHandlerFunc) HandleRequest(ctx context.Context, request *DataRequest) ([]byte, error) {
	return f(ctx, request)
}

// fetch returns the response to a request and the index of the server that sent it.
func (c *Client) fetch(ctx context.Context, r *DataRequest, beaconFromProver bool) ([]byte, uint16, error) {
	if r.Delay > 0 {
		if err := sleep(ctx, time.Duration(r.Delay)*time.Millisecond); err != nil {
			return nil, 0, err
		}
	}
	if c.config.handler != nil {
		response, err := c.config.handler.HandleRequest(ctx, r)
		return response, 0, err
	}
	servers := c.servers(r, beaconFromProver)
	if len(servers) == 0 {
		if r.Type == RequestEthRPC {
			return nil, 0, fmt.Errorf("no RPC configured for chain_id %d", r.ChainID)
		}
		return nil, 0, fmt.Errorf("no server configured for %s requests", r.Type)
	}
	var failed serverErrors
	for i, server := range servers[:min(len(servers), maxServers)] {
		if r.ExcludeMask&(1<<i) != 0 {
			continue
		}
		response, err := c.send(ctx, r, server)
		if err == nil {
			return response, uint16(i), nil
		}
		failed = append(failed, err)
		if ctx.Err() != nil {
			break
		}
	}
	if len(failed) == 0 {
		return nil, 0, errors.New("all servers are excluded after wrong answers")
	}
	return nil, 0, failed
}

// serverErrors holds one error per server that was tried.
type serverErrors []error

// Error implements error. The core logs the message, so it is a single line.
func (e serverErrors) Error() string {
	messages := make([]string, len(e))
	for i, err := range e {
		messages[i] = err.Error()
	}
	return strings.Join(messages, "; ")
}

// Unwrap gives [errors.As] and [errors.Is] access to the single errors.
func (e serverErrors) Unwrap() []error { return e }

// servers returns the servers for a request. The order matters: the core remembers their index.
func (c *Client) servers(r *DataRequest, beaconFromProver bool) []string {
	switch r.Type {
	case RequestCheckpointz:
		// Never a prover: the checkpoint is what makes its proofs verifiable.
		return append(append([]string{}, c.config.checkpointz...), c.config.beaconAPIs...)
	case RequestProver:
		return c.config.provers
	case RequestBeaconAPI:
		if beaconFromProver && len(c.config.provers) > 0 {
			return c.config.provers
		}
		return c.config.beaconAPIs
	case RequestEthRPC:
		return c.ethRPCServers(r)
	default:
		return nil
	}
}

// ethRPCServers returns the RPC nodes for the chain of the request. Requests for a chain without
// configured nodes must not end up at the nodes of another chain.
func (c *Client) ethRPCServers(r *DataRequest) []string {
	switch {
	case r.ChainID == 0:
		return nil
	case r.ChainID == c.chainID:
		if len(c.config.obliviousNodes) > 0 && r.rpcMethod() == "eth_getProof" {
			return c.config.obliviousNodes
		}
		return c.config.ethRPCs
	case r.ChainID == c.l1ChainID:
		if len(c.config.l1EthRPCs) > 0 {
			return c.config.l1EthRPCs
		}
		return DefaultEthRPCs(c.l1ChainID)
	default:
		return nil
	}
}

// rpcMethod returns the method of a JSON-RPC request.
func (r *DataRequest) rpcMethod() string {
	var payload struct {
		Method string `json:"method"`
	}
	if json.Unmarshal(r.Payload, &payload) != nil {
		return ""
	}
	return payload.Method
}

// send sends a request to one server. All errors are free of API keys.
func (c *Client) send(ctx context.Context, r *DataRequest, server string) ([]byte, error) {
	if c.config.requestTimeout > 0 {
		var cancel context.CancelFunc
		ctx, cancel = context.WithTimeout(ctx, c.config.requestTimeout)
		defer cancel()
	}
	fail := func(statusCode int, message string, cause error) error {
		return &HTTPError{
			Server:     endpoint(server),
			StatusCode: statusCode,
			Message:    redact(message, server),
			cause:      cause,
		}
	}
	req, err := http.NewRequestWithContext(ctx, strings.ToUpper(r.Method), joinURL(server, r.URL), bytes.NewReader(r.Payload))
	if err != nil {
		return nil, fail(0, "invalid request", nil)
	}
	accept := "application/json"
	if r.Encoding == "ssz" {
		accept = "application/octet-stream"
	}
	req.Header.Set("Accept", accept)
	if len(r.Payload) > 0 {
		req.Header.Set("Content-Type", "application/json")
	}
	if r.TTL > 0 {
		req.Header.Set("Cache-Control", fmt.Sprintf("max-age=%d", r.TTL))
	}
	if r.Type == RequestProver {
		req.Header.Set("Colibri-Version", strconv.FormatUint(uint64(capi.VersionNumber()), 10))
	}

	res, err := c.config.httpClient.Do(req)
	if err != nil {
		// url.Error contains the whole URL, its cause does not.
		var urlErr *url.Error
		if errors.As(err, &urlErr) {
			err = urlErr.Err
		}
		return nil, fail(0, err.Error(), contextCause(err))
	}
	defer res.Body.Close()
	if res.StatusCode < 200 || res.StatusCode > 299 {
		body, _ := io.ReadAll(io.LimitReader(res.Body, maxErrorBody))
		return nil, fail(res.StatusCode, strings.TrimSpace(string(body)), nil)
	}
	body, err := io.ReadAll(io.LimitReader(res.Body, maxResponseSize+1))
	if err != nil {
		return nil, fail(res.StatusCode, "read response: "+err.Error(), contextCause(err))
	}
	if len(body) > maxResponseSize {
		return nil, fail(res.StatusCode, "the response is too large", nil)
	}
	return body, nil
}

// contextCause returns the context error behind err. Other causes are only reported as text,
// because their own message could contain an API key.
func contextCause(err error) error {
	for _, target := range []error{context.DeadlineExceeded, context.Canceled} {
		if errors.Is(err, target) {
			return target
		}
	}
	return nil
}

// joinURL appends the path of a request to the URL of a server.
func joinURL(server, path string) string {
	server = strings.TrimRight(server, "/")
	if path == "" {
		return server
	}
	return server + "/" + strings.TrimLeft(path, "/")
}
