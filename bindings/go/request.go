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
	maxServers      = 16        // C4_MAX_NODES: the core can only exclude these after a wrong answer
	maxRedirects    = 10        // the same limit as in net/http
	maxResponseSize = 256 << 20 // protects the process against endless responses
	maxErrorBody    = 64 << 10  // part of an error response that is read
	maxErrorMessage = 1 << 10   // part of an error response that is kept as message
)

// RequestType tells which kind of server a [DataRequest] is for.
type RequestType string

const (
	RequestBeaconAPI   RequestType = "beacon_api"  // Beacon API
	RequestEthRPC      RequestType = "eth_rpc"     // execution layer JSON-RPC
	RequestProver      RequestType = "prover"      // Colibri prover
	RequestCheckpointz RequestType = "checkpointz" // checkpoint server
)

// Encoding is the format of a response.
type Encoding string

const (
	EncodingJSON Encoding = "json"
	EncodingSSZ  Encoding = "ssz"
)

// DataRequest is data the core needs to continue.
type DataRequest struct {
	Type RequestType
	// ChainID is the chain of the data, which is the L1 for some requests of an L2.
	ChainID uint64
	// Method is the HTTP method, for example [http.MethodGet].
	Method string
	// URL is the path and query below the URL of the server. It is empty for JSON-RPC.
	URL string
	// Payload is the JSON body, if there is one.
	Payload json.RawMessage
	// Encoding is the expected format of the response.
	Encoding Encoding
	// TTL is the time a cached response may be used, 0 if unknown.
	TTL time.Duration
}

// RequestHandler answers data requests, for example from a cache or over another transport.
type RequestHandler interface {
	// HandleRequest returns the response body. It is called from several goroutines and should
	// return when ctx ends: the client can not return before. If the core rejects the response, the
	// handler is not asked again and the data request fails.
	HandleRequest(ctx context.Context, request *DataRequest) ([]byte, error)
}

// RequestHandlerFunc is a function used as [RequestHandler].
type RequestHandlerFunc func(ctx context.Context, request *DataRequest) ([]byte, error)

// HandleRequest calls f.
func (f RequestHandlerFunc) HandleRequest(ctx context.Context, request *DataRequest) ([]byte, error) {
	return f(ctx, request)
}

// fetch returns the response to a request and the index of the server that sent it.
func (c *Client) fetch(ctx context.Context, r *pendingRequest, beaconFromProver bool) ([]byte, uint16, error) {
	if r.delay > 0 {
		if err := sleep(ctx, r.delay); err != nil {
			return nil, 0, err
		}
	}
	if c.config.handler != nil {
		if r.excludeMask != 0 {
			return nil, 0, errors.New("the response of the request handler was rejected")
		}
		response, err := c.config.handler.HandleRequest(ctx, &r.DataRequest)
		return response, 0, err
	}
	servers := c.servers(&r.DataRequest, beaconFromProver)
	if len(servers) == 0 {
		if r.Type == RequestEthRPC {
			return nil, 0, fmt.Errorf("no RPC configured for chain_id %d", r.ChainID)
		}
		return nil, 0, fmt.Errorf("no server configured for %s requests", r.Type)
	}
	var failed serverErrors
	for i, server := range servers[:min(len(servers), maxServers)] {
		if r.excludeMask&(1<<i) != 0 {
			continue
		}
		response, err := c.send(ctx, &r.DataRequest, server)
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
			Message:    truncate(c.redactor.clean(message), maxErrorMessage),
			cause:      cause,
		}
	}
	req, err := http.NewRequestWithContext(ctx, r.Method, joinURL(server, r.URL), bytes.NewReader(r.Payload))
	if err != nil {
		return nil, fail(0, "invalid request", nil)
	}
	accept := "application/json"
	if r.Encoding == EncodingSSZ {
		accept = "application/octet-stream"
	}
	req.Header.Set("Accept", accept)
	if len(r.Payload) > 0 {
		req.Header.Set("Content-Type", "application/json")
	}
	if r.TTL > 0 {
		req.Header.Set("Cache-Control", fmt.Sprintf("max-age=%d", r.TTL/time.Second))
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
	if len(body) == 0 {
		return nil, fail(res.StatusCode, "the response is empty", nil)
	}
	if r.Encoding != EncodingSSZ {
		body = c.redactor.cleanErrorResponse(body)
	}
	return body, nil
}

// truncate returns the start of text without a broken character at the end.
func truncate(text string, size int) string {
	if len(text) <= size {
		return text
	}
	return strings.ToValidUTF8(text[:size], "") + "..."
}

// withoutForeignRedirects returns a copy of client which only follows redirects on the same host.
// Another host would get the API key in the Referer header, and the request itself: in proxy mode,
// it contains the URLs of all nodes.
func withoutForeignRedirects(client *http.Client) *http.Client {
	result := *client
	result.CheckRedirect = func(req *http.Request, via []*http.Request) error {
		from, to := via[0].URL, req.URL
		upgrade := from.Scheme == "http" && to.Scheme == "https" && from.Hostname() == to.Hostname()
		if !upgrade && (from.Scheme != to.Scheme || from.Host != to.Host) {
			return fmt.Errorf("refused a redirect to %s", endpoint(to.String()))
		}
		req.Header.Del("Referer")
		if client.CheckRedirect != nil {
			return client.CheckRedirect(req, via)
		}
		if len(via) >= maxRedirects {
			return fmt.Errorf("stopped after %d redirects", maxRedirects)
		}
		return nil
	}
	return &result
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
