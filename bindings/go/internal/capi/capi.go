// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

// Package capi is the cgo layer between the Go client and the Colibri core.
//
// The core keeps process-wide caches without a mutex, so every call into C runs under one
// process-wide lock. HTTP requests happen outside of this package and are not serialized.
package capi

// #include <stdlib.h>
// #include "c4go.h"
import "C"

import (
	"errors"
	"math"
	"strings"
	"sync"
	"unsafe"
)

// mu serializes all calls into the core.
var mu sync.Mutex

// errNUL is returned for strings C would cut off silently.
var errNUL = errors.New("string contains a NUL byte")

// ErrCreate is returned if the core could not create a context.
var ErrCreate = errors.New("the core could not create the context")

// locked runs fn, which calls into the core, under the process-wide lock. It returns an error if a
// callback of the registered [Storage] failed meanwhile, because C has no way to report it.
func locked(fn func()) error {
	mu.Lock()
	defer mu.Unlock()
	storageErr = nil
	fn()
	return storageErr
}

// cString copies s to C memory. The caller frees it with freeString.
func cString(s string) (*C.char, error) {
	if strings.IndexByte(s, 0) >= 0 {
		return nil, errNUL
	}
	return C.CString(s), nil
}

func freeString(s *C.char) {
	C.free(unsafe.Pointer(s))
}

// withStrings passes C copies of a and b to fn.
func withStrings(a, b string, fn func(a, b *C.char)) error {
	ca, err := cString(a)
	if err != nil {
		return err
	}
	defer freeString(ca)
	cb, err := cString(b)
	if err != nil {
		return err
	}
	defer freeString(cb)
	return locked(func() { fn(ca, cb) })
}

// takeString copies a string returned by the core and frees it.
func takeString(s *C.char) string {
	if s == nil {
		return ""
	}
	defer C.c4go_free(s)
	return C.GoString(s)
}

// bytesView returns pointer and length of data for a C call which copies the bytes.
func bytesView(data []byte) (*C.uint8_t, C.uint32_t, error) {
	if uint64(len(data)) > math.MaxUint32 {
		return nil, 0, errors.New("data is larger than 4 GiB")
	}
	return (*C.uint8_t)(unsafe.SliceData(data)), C.uint32_t(len(data)), nil
}

// Context is a prover, verifier or RPC context of the core. It is not safe for concurrent use.
type Context struct {
	ptr     unsafe.Pointer
	execute func(unsafe.Pointer) *C.char
	free    func(unsafe.Pointer)

	setWitnessKeys func(unsafe.Pointer, *C.char) // nil for provers
}

// created finishes a constructor: it frees the context again if the storage failed.
func (c *Context) created(err error) (*Context, error) {
	if err != nil {
		c.Free()
		return nil, err
	}
	if c.ptr == nil {
		return nil, ErrCreate
	}
	return c, nil
}

// NewProver creates a context which builds a proof. params is a JSON array.
func NewProver(method, params string, chainID uint64, flags uint32) (*Context, error) {
	c := &Context{
		execute: func(p unsafe.Pointer) *C.char { return C.c4go_prover_execute(p) },
		free:    func(p unsafe.Pointer) { C.c4go_prover_free(p) },
	}
	return c.created(withStrings(method, params, func(m, p *C.char) {
		c.ptr = C.c4go_prover_create(m, p, C.uint64_t(chainID), C.uint32_t(flags))
	}))
}

// NewVerifier creates a context which verifies proof. An empty checkpoint sets none.
func NewVerifier(proof []byte, method, params string, chainID uint64, checkpoint string, flags uint32, maxLatestAge uint64) (*Context, error) {
	data, size, err := bytesView(proof)
	if err != nil {
		return nil, err
	}
	var cp *C.char
	if checkpoint != "" {
		if cp, err = cString(checkpoint); err != nil {
			return nil, err
		}
		defer freeString(cp)
	}
	c := &Context{
		execute: func(p unsafe.Pointer) *C.char { return C.c4go_verify_execute(p) },
		free:    func(p unsafe.Pointer) { C.c4go_verify_free(p) },

		setWitnessKeys: func(p unsafe.Pointer, keys *C.char) { C.c4go_verify_set_witness_keys(p, keys) },
	}
	return c.created(withStrings(method, params, func(m, p *C.char) {
		c.ptr = C.c4go_verify_create(data, size, m, p, C.uint64_t(chainID), cp, C.uint32_t(flags))
		if c.ptr != nil {
			C.c4go_verify_set_max_latest_age(c.ptr, C.uint64_t(maxLatestAge))
		}
	}))
}

// NewRPC creates a context which proves and verifies a request. mode is a c4_prover_mode_t.
func NewRPC(method, params string, chainID uint64, proverFlags, verifyFlags uint32, mode int, maxLatestAge uint64) (*Context, error) {
	c := &Context{
		execute: func(p unsafe.Pointer) *C.char { return C.c4go_rpc_execute(p) },
		free:    func(p unsafe.Pointer) { C.c4go_rpc_free(p) },

		setWitnessKeys: func(p unsafe.Pointer, keys *C.char) { C.c4go_rpc_set_witness_keys(p, keys) },
	}
	return c.created(withStrings(method, params, func(m, p *C.char) {
		c.ptr = C.c4go_rpc_create(m, p, C.uint64_t(chainID), C.uint32_t(proverFlags), C.uint32_t(verifyFlags), C.int(mode))
		if c.ptr != nil {
			C.c4go_rpc_set_max_latest_age(c.ptr, C.uint64_t(maxLatestAge))
		}
	}))
}

// SetWitnessKeys sets the witness signer keys of a verifier or RPC context.
func (c *Context) SetWitnessKeys(keys string) error {
	return withStrings(keys, "", func(k, _ *C.char) { c.setWitnessKeys(c.ptr, k) })
}

// SetProxyURLs sets the comma-separated endpoints an RPC context sends to a prover in proxy mode.
func (c *Context) SetProxyURLs(rpcURLs, beaconURLs string) error {
	return withStrings(rpcURLs, beaconURLs, func(r, b *C.char) { C.c4go_rpc_set_proxy_urls(c.ptr, r, b) })
}

// Execute runs the context until it is done or needs data, and returns its JSON status.
func (c *Context) Execute() (string, error) {
	var status string
	err := locked(func() { status = takeString(c.execute(c.ptr)) })
	return status, err
}

// Proof returns a copy of the proof of a prover context which reported success.
func (c *Context) Proof() ([]byte, error) {
	var proof []byte
	err := locked(func() {
		var size C.uint32_t
		data := C.c4go_prover_proof(c.ptr, &size)
		if data != nil {
			proof = append([]byte{}, unsafe.Slice((*byte)(unsafe.Pointer(data)), int(size))...)
		}
	})
	return proof, err
}

// Free releases the context and its data requests. Calling it twice is safe.
func (c *Context) Free() {
	if c.ptr == nil {
		return
	}
	mu.Lock()
	defer mu.Unlock()
	c.free(c.ptr)
	c.ptr = nil
}

// SetResponse answers the data request req, whose context must not be freed yet.
func SetResponse(req uint64, response []byte, nodeIndex uint16) error {
	data, size, err := bytesView(response)
	if err != nil {
		return err
	}
	return locked(func() { C.c4go_req_set_response(C.uint64_t(req), data, size, C.uint16_t(nodeIndex)) })
}

// SetError answers the data request req with an error. Its context must not be freed yet.
func SetError(req uint64, message string, nodeIndex uint16) error {
	message = strings.ReplaceAll(message, "\x00", "")
	return withStrings(message, "", func(m, _ *C.char) {
		C.c4go_req_set_error(C.uint64_t(req), m, C.uint16_t(nodeIndex))
	})
}

// DecodeProof returns {"result": ...} or {"error": "..."}.
func DecodeProof(proof []byte) (string, error) {
	data, size, err := bytesView(proof)
	if err != nil {
		return "", err
	}
	var decoded string
	err = locked(func() { decoded = takeString(C.c4go_decode_proof(data, size)) })
	return decoded, err
}

// MethodSupport returns the c4_method_type_t of a method.
func MethodSupport(chainID uint64, method, params string, flags uint32) (int, error) {
	var support int
	err := withStrings(method, params, func(m, p *C.char) {
		support = int(C.c4go_method_support(C.uint64_t(chainID), m, p, C.uint32_t(flags)))
	})
	return support, err
}

// L1ChainID returns the L1 a chain settles on, or chainID itself.
func L1ChainID(chainID uint64) uint64 {
	mu.Lock()
	defer mu.Unlock()
	return uint64(C.c4go_l1_chain_id(C.uint64_t(chainID)))
}

// VersionNumber returns major<<16 | minor<<8 | patch.
func VersionNumber() uint32 {
	mu.Lock()
	defer mu.Unlock()
	return uint32(C.c4go_version_number())
}

// SetCheckpoint sets the trusted checkpoint of a chain.
func SetCheckpoint(chainID uint64, checkpoint string) error {
	return withStrings(checkpoint, "", func(c, _ *C.char) { C.c4go_set_checkpoint(C.uint64_t(chainID), c) })
}

// SetFixedTime fixes the clock of the verifier; 0 restores the system clock.
func SetFixedTime(unixSeconds uint64) {
	mu.Lock()
	defer mu.Unlock()
	C.c4go_set_fixed_time(C.uint64_t(unixSeconds))
}

// ResetCaches clears the in-process caches.
func ResetCaches() error {
	return locked(func() { C.c4go_reset_caches() })
}

// ConfigureChain registers a chain from its JSON configuration.
func ConfigureChain(conf string) error {
	var message string
	err := withStrings(conf, "", func(c, _ *C.char) { message = takeString(C.c4go_configure_chain(c)) })
	if err == nil && message != "" {
		err = errors.New(message)
	}
	return err
}
