// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

package colibri

import (
	"encoding/hex"
	"errors"
	"fmt"
	"net/http"
	"net/url"
	"strings"
	"time"
)

// ProverMode selects where proofs are created.
type ProverMode int

const (
	// ProverAuto uses ProverRemote if the client has provers, otherwise ProverLocal.
	ProverAuto ProverMode = iota
	// ProverLocal creates proofs in this process from RPC and Beacon API data.
	ProverLocal
	// ProverRemote fetches proofs from a prover.
	ProverRemote
	// ProverHybrid fetches the proof of the block header from a prover and all other data from the
	// RPC nodes.
	ProverHybrid
	// ProverProxy lets the prover use the RPC and Beacon API endpoints of the client. Their URLs,
	// including API keys, are sent to the prover.
	ProverProxy
	// ProverLightClient is ProverHybrid for clients which keep the latest block header cached with
	// [Client.RunLightClient].
	ProverLightClient
)

// native returns the c4_prover_mode_t of a resolved mode.
func (m ProverMode) native() int {
	if m == ProverLightClient {
		m = ProverHybrid
	}
	return int(m) - 1
}

// PrivacyMode selects how much RPC nodes learn about a request.
type PrivacyMode int

const (
	// PrivacyNone sends requests as they are.
	PrivacyNone PrivacyMode = iota
	// PrivacyBasic enables Pragmatic Adaptive Privacy: the verifier executes calls on cached values
	// and verifies those afterwards, instead of revealing the call to a prover or RPC node.
	PrivacyBasic
)

const (
	defaultMaxLatestAge   = 60 * time.Second
	defaultRequestTimeout = 30 * time.Second
)

// config holds the options of a client. It is not modified after New.
type config struct {
	provers, ethRPCs, l1EthRPCs, beaconAPIs, checkpointz, obliviousNodes []string

	trustedCheckpoint string
	witnessKeys       string
	includeCode       bool
	accessList        bool
	zkProof           bool
	logsCompleteness  bool
	skipWSPCheck      bool
	skipForkSchedule  bool
	noLocalFallback   bool
	privacyMode       PrivacyMode
	proverMode        ProverMode
	maxLatestAge      time.Duration
	requestTimeout    time.Duration
	httpClient        *http.Client
	handler           RequestHandler
}

// Option configures a [Client].
type Option func(*config)

// WithProvers replaces the default provers. Without arguments the client has no provers and
// creates proofs locally.
func WithProvers(urls ...string) Option {
	return func(c *config) { c.provers = append([]string{}, urls...) }
}

// WithEthRPCs replaces the default execution layer RPC nodes.
func WithEthRPCs(urls ...string) Option {
	return func(c *config) { c.ethRPCs = append([]string{}, urls...) }
}

// WithL1EthRPCs sets the RPC nodes of the L1 an L2 settles on. By default, the default RPC nodes of
// the L1 are used.
func WithL1EthRPCs(urls ...string) Option {
	return func(c *config) { c.l1EthRPCs = append([]string{}, urls...) }
}

// WithBeaconAPIs replaces the default Beacon API nodes.
func WithBeaconAPIs(urls ...string) Option {
	return func(c *config) { c.beaconAPIs = append([]string{}, urls...) }
}

// WithCheckpointz replaces the default checkpoint servers.
func WithCheckpointz(urls ...string) Option {
	return func(c *config) { c.checkpointz = append([]string{}, urls...) }
}

// WithObliviousNodes sends eth_getProof to nodes which can not see what is requested. It implies
// [PrivacyBasic].
func WithObliviousNodes(urls ...string) Option {
	return func(c *config) { c.obliviousNodes = append([]string{}, urls...) }
}

// WithTrustedCheckpoint sets the beacon block root, as 0x-prefixed hex string, the client starts
// to sync from. It applies to all clients of the chain in this process.
func WithTrustedCheckpoint(blockRoot string) Option {
	return func(c *config) { c.trustedCheckpoint = blockRoot }
}

// WithCheckpointWitnessKeys sets the addresses whose signatures are accepted for checkpoints: one
// or more 20-byte addresses, concatenated to one 0x-prefixed hex string.
func WithCheckpointWitnessKeys(keys string) Option {
	return func(c *config) { c.witnessKeys = keys }
}

// WithIncludeCode adds the contract code to the proof of an eth_call.
func WithIncludeCode(enabled bool) Option { return func(c *config) { c.includeCode = enabled } }

// WithAccessList selects how a local prover finds the state an eth_call reads: with
// eth_createAccessList (true, the default) or with debug_traceCall.
func WithAccessList(enabled bool) Option { return func(c *config) { c.accessList = enabled } }

// WithZKProof uses ZK proofs to sync from an old state to the current sync committee.
func WithZKProof(enabled bool) Option { return func(c *config) { c.zkProof = enabled } }

// WithLogsCompleteness also proves that the result of eth_getLogs has no missing logs.
func WithLogsCompleteness(enabled bool) Option {
	return func(c *config) { c.logsCompleteness = enabled }
}

// WithSkipWSPCheck disables the check of the weak subjectivity period. This is only safe if the
// client has another trust anchor, such as a recent checkpoint or witness keys.
func WithSkipWSPCheck(skip bool) Option { return func(c *config) { c.skipWSPCheck = skip } }

// WithSkipForkSchedule does not fetch the fork schedule of the chain and only uses the forks known
// to this version.
func WithSkipForkSchedule(skip bool) Option {
	return func(c *config) { c.skipForkSchedule = skip }
}

// WithNoLocalFallback lets a request fail if the remote prover fails. By default the proof is then
// created locally, which sends the request to the RPC nodes.
func WithNoLocalFallback(enabled bool) Option {
	return func(c *config) { c.noLocalFallback = enabled }
}

// WithPrivacyMode sets the privacy mode.
func WithPrivacyMode(mode PrivacyMode) Option { return func(c *config) { c.privacyMode = mode } }

// WithProverMode sets where proofs are created.
func WithProverMode(mode ProverMode) Option { return func(c *config) { c.proverMode = mode } }

// WithMaxLatestAge limits the age of the block which answers a request for "latest". The default
// is 60 seconds, 0 disables the check.
func WithMaxLatestAge(age time.Duration) Option { return func(c *config) { c.maxLatestAge = age } }

// WithRequestTimeout limits every single HTTP request. The default is 30 seconds, 0 disables the
// limit.
func WithRequestTimeout(timeout time.Duration) Option {
	return func(c *config) { c.requestTimeout = timeout }
}

// WithHTTPClient replaces the HTTP client, for example to use a proxy.
func WithHTTPClient(client *http.Client) Option { return func(c *config) { c.httpClient = client } }

// WithRequestHandler answers all data requests with handler instead of HTTP.
func WithRequestHandler(handler RequestHandler) Option {
	return func(c *config) { c.handler = handler }
}

// validate reports options the core would ignore silently or misinterpret.
func (c *config) validate() error {
	for _, list := range []struct {
		name string
		urls []string
	}{
		{"prover", c.provers}, {"execution RPC", c.ethRPCs}, {"L1 execution RPC", c.l1EthRPCs},
		{"Beacon API", c.beaconAPIs}, {"checkpointz", c.checkpointz}, {"oblivious node", c.obliviousNodes},
	} {
		for i, server := range list.urls {
			// The URL may contain an API key, so the message only names its position.
			u, err := url.Parse(server)
			if err != nil || (u.Scheme != "http" && u.Scheme != "https") || u.Hostname() == "" {
				return fmt.Errorf("%s URL %d is not a valid http or https URL", list.name, i+1)
			}
		}
	}
	if c.trustedCheckpoint != "" {
		if err := checkHex(c.trustedCheckpoint, 32, false); err != nil {
			return fmt.Errorf("invalid trusted checkpoint: %w", err)
		}
	}
	if c.witnessKeys != "" {
		if err := checkHex(c.witnessKeys, 20, true); err != nil {
			return fmt.Errorf("invalid checkpoint witness keys: %w", err)
		}
	}
	if c.proverMode < ProverAuto || c.proverMode > ProverLightClient {
		return fmt.Errorf("unknown prover mode %d", c.proverMode)
	}
	if c.privacyMode != PrivacyNone && c.privacyMode != PrivacyBasic {
		return fmt.Errorf("unknown privacy mode %d", c.privacyMode)
	}
	if c.maxLatestAge < 0 {
		return errors.New("the maximum age of the latest block must not be negative")
	}
	if c.requestTimeout < 0 {
		return errors.New("the request timeout must not be negative")
	}
	if c.httpClient == nil {
		return errors.New("the HTTP client must not be nil")
	}
	return nil
}

// checkHex checks that value is 0x-prefixed hex with size bytes, or a multiple of it.
func checkHex(value string, size int, multiple bool) error {
	digits, ok := strings.CutPrefix(value, "0x")
	if !ok {
		return errors.New("missing 0x prefix")
	}
	data, err := hex.DecodeString(digits)
	if err != nil {
		return errors.New("not a hex string")
	}
	if len(data) == 0 || len(data)%size != 0 || (!multiple && len(data) != size) {
		return fmt.Errorf("expected %d bytes, got %d", size, len(data))
	}
	return nil
}

// resolvedMode replaces ProverAuto by the mode it stands for.
func (c *config) resolvedMode() ProverMode {
	switch {
	case c.proverMode != ProverAuto:
		return c.proverMode
	case len(c.provers) > 0:
		return ProverRemote
	default:
		return ProverLocal
	}
}

// maxLatestAgeSeconds rounds up, so a short age does not become 0, which disables the check.
func (c *config) maxLatestAgeSeconds() uint64 {
	return uint64((c.maxLatestAge + time.Second - 1) / time.Second)
}

// flagSet collects the bits of the enabled options.
type flagSet uint32

func (f *flagSet) set(enabled bool, bit flagSet) {
	if enabled {
		*f |= bit
	}
}

// proverFlags returns the prover_flags_t of the options, see src/prover/prover.h.
func (c *config) proverFlags() uint32 {
	var f flagSet
	f.set(c.includeCode, 1<<0)
	f.set(!c.accessList, 1<<6)
	f.set(c.zkProof, 1<<7)
	f.set(c.logsCompleteness, 1<<12)
	return uint32(f)
}

// verifyFlags returns the verify_flags_t of the options, see src/verifier/verify.h.
func (c *config) verifyFlags() uint32 {
	oblivious := len(c.obliviousNodes) > 0
	var f flagSet
	f.set(oblivious || c.privacyMode == PrivacyBasic, 1<<1)
	f.set(oblivious, 1<<6)
	f.set(c.skipWSPCheck, 1<<7)
	f.set(c.logsCompleteness, 1<<9)
	f.set(c.zkProof, 1<<12)
	f.set(c.skipForkSchedule, 1<<13)
	f.set(c.noLocalFallback, 1<<14)
	return uint32(f)
}
