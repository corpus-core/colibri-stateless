// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

package colibri

import "fmt"

// RevertError is returned if a call was executed and verified, but the contract reverted. It
// implements the interfaces rpc.Error and rpc.DataError of go-ethereum.
type RevertError struct {
	// Data is the revert data as 0x-prefixed hex string.
	Data string
}

// Error implements error.
func (e *RevertError) Error() string { return "execution reverted (" + e.Data + ")" }

// ErrorCode returns the JSON-RPC error code of a revert.
func (e *RevertError) ErrorCode() int { return 3 }

// ErrorData returns the revert data.
func (e *RevertError) ErrorData() any { return e.Data }

// RPCError is returned by [Client.RPC] if there is no result.
type RPCError struct {
	// Message is the reason given by the core.
	Message string
	// RequestErrors holds the errors of data requests which failed on the way. The core may have
	// recovered from some of them.
	RequestErrors []error
}

// Error implements error.
func (e *RPCError) Error() string { return "colibri: rpc failed: " + e.Message }

// Unwrap gives [errors.As] and [errors.Is] access to the failed data requests.
func (e *RPCError) Unwrap() []error { return e.RequestErrors }

// ProofError is returned if a proof could not be created or decoded.
type ProofError struct {
	// Message is the reason given by the core.
	Message string
	// RequestErrors holds the errors of data requests which failed on the way. The core may have
	// recovered from some of them.
	RequestErrors []error
}

// Error implements error.
func (e *ProofError) Error() string { return "colibri: proof failed: " + e.Message }

// Unwrap gives [errors.As] and [errors.Is] access to the failed data requests.
func (e *ProofError) Unwrap() []error { return e.RequestErrors }

// VerificationError is returned by [Client.VerifyProof] if the proof could not be verified. Either it is
// not valid for the request, or data needed to check it could not be fetched, see RequestErrors.
type VerificationError struct {
	// Message is the reason given by the core.
	Message string
	// RequestErrors holds the errors of data requests which failed on the way. The core may have
	// recovered from some of them.
	RequestErrors []error
}

// Error implements error.
func (e *VerificationError) Error() string { return "colibri: verification failed: " + e.Message }

// Unwrap gives [errors.As] and [errors.Is] access to the failed data requests.
func (e *VerificationError) Unwrap() []error { return e.RequestErrors }

// HTTPError is a failed request to a server. It is part of the RequestErrors of the other
// errors.
type HTTPError struct {
	// Server is scheme and host of the server. Path and query are left out, because providers put
	// API keys there.
	Server string
	// StatusCode is the HTTP status, or 0 if there was no response.
	StatusCode int
	// Message is the start of the response body or the transport error, without API keys.
	Message string

	cause error
}

// Error implements error.
func (e *HTTPError) Error() string {
	if e.StatusCode != 0 {
		return fmt.Sprintf("HTTP %d from %s: %s", e.StatusCode, e.Server, e.Message)
	}
	return fmt.Sprintf("HTTP request to %s failed: %s", e.Server, e.Message)
}

// Unwrap returns the transport error, for example [context.DeadlineExceeded].
func (e *HTTPError) Unwrap() error { return e.cause }
