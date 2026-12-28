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
	// ProverLightClient is ProverHybrid for a program which keeps the latest block header cached
	// with [Client.RunLightClient]. A cached header is used twice as long.
	ProverLightClient
)

// String returns the name of the mode.
func (m ProverMode) String() string {
	names := []string{"auto", "local", "remote", "hybrid", "proxy", "light client"}
	if m < 0 || int(m) >= len(names) {
		return "unknown"
	}
	return names[m]
}

// native returns the c4_prover_mode_t of a resolved mode. It has the same order without ProverAuto.
func (m ProverMode) native() int { return int(m) - 1 }

// PrivacyMode selects how much RPC nodes learn about a request.
type PrivacyMode int

const (
	// PrivacyNone sends requests as they are.
	PrivacyNone PrivacyMode = iota
	// PrivacyBasic enables Pragmatic Adaptive Privacy: the verifier executes calls on cached values
	// and verifies those afterwards, instead of revealing the call to a prover or RPC node.
	PrivacyBasic
)

// String returns the name of the mode.
func (m PrivacyMode) String() string {
	switch m {
	case PrivacyNone:
		return "none"
	case PrivacyBasic:
		return "basic"
	default:
		return "unknown"
	}
}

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
	localFallback     bool
	privacyMode       PrivacyMode
	proverMode        ProverMode
	maxLatestAge      time.Duration
	requestTimeout    time.Duration
	httpClient        *http.Client
	handler           RequestHandler
}

// Option configures a [Client].
type Option func(*config)

// WithProvers replaces the default provers. Without arguments the client has no provers, so
// [ProverAuto] selects [ProverLocal].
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
//
// The checkpoint has no effect if the [Storage] already contains a sync state of the chain, for
// example from an earlier run: that state stays trusted. Use an empty storage to be sure that the
// checkpoint is the trust anchor.
func WithTrustedCheckpoint(blockRoot string) Option {
	return func(c *config) { c.trustedCheckpoint = blockRoot }
}

// WithCheckpointWitnessKeys sets the addresses whose signatures are required for checkpoints: one
// or more 20-byte addresses, concatenated to one 0x-prefixed hex string. ZK proofs can not be used
// to sync with witness keys.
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

// WithLocalFallback selects what happens if the remote prover fails: create the proof locally, which
// sends the request to the RPC and Beacon API nodes (true, the default), or return an error.
func WithLocalFallback(enabled bool) Option {
	return func(c *config) { c.localFallback = enabled }
}

// WithPrivacyMode sets the privacy mode.
func WithPrivacyMode(mode PrivacyMode) Option { return func(c *config) { c.privacyMode = mode } }

// WithProverMode sets where proofs are created.
func WithProverMode(mode ProverMode) Option { return func(c *config) { c.proverMode = mode } }

// WithMaxLatestAge limits the age of the block which answers a request for "latest". The default
// is 60 seconds, 0 disables the check. It is not checked for EEZ chains such as RollupX, whose latest
// provable block can be hours old.
func WithMaxLatestAge(age time.Duration) Option { return func(c *config) { c.maxLatestAge = age } }

// WithRequestTimeout limits every single HTTP request. The default is 30 seconds, 0 disables the
// limit.
func WithRequestTimeout(timeout time.Duration) Option {
	return func(c *config) { c.requestTimeout = timeout }
}

// WithHTTPClient replaces the HTTP client, for example to use a proxy. Redirects to another host are
// refused with every client, because they would pass on API keys and requests.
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
			// The core puts the URLs into a comma-separated list and a JSON string.
			if c.proverMode == ProverProxy && strings.ContainsAny(server, "\"\\,") {
				return fmt.Errorf("%s URL %d contains a character which can not be used in proxy mode", list.name, i+1)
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
	if mode := c.resolvedMode(); mode != ProverLocal && len(c.provers) == 0 {
		return fmt.Errorf("prover mode %q needs a prover", mode)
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
	seconds := uint64(c.maxLatestAge / time.Second)
	if c.maxLatestAge%time.Second > 0 {
		seconds++
	}
	return seconds
}

// Bits of prover_flags_t, see src/prover/prover_flags.h.
const (
	proverIncludeCode      = 1 << 0
	proverNoAccessList     = 1 << 6
	proverZKProof          = 1 << 7
	proverLogsCompleteness = 1 << 12
)

// Bits of verify_flags_t, see src/verifier/verify.h.
const (
	verifyPAP              = 1 << 1
	verifyOblivious        = 1 << 6
	verifySkipWSPCheck     = 1 << 7
	verifyLogsCompleteness = 1 << 9
	verifyAcceptZKProof    = 1 << 12
	verifySkipForkSchedule = 1 << 13
	verifyNoLocalFallback  = 1 << 14
)

// flags combines the bits whose condition is true.
func flags(bits map[uint32]bool) uint32 {
	var result uint32
	for bit, enabled := range bits {
		if enabled {
			result |= bit
		}
	}
	return result
}

func (c *config) proverFlags() uint32 {
	return flags(map[uint32]bool{
		proverIncludeCode:      c.includeCode,
		proverNoAccessList:     !c.accessList,
		proverZKProof:          c.zkProof,
		proverLogsCompleteness: c.logsCompleteness,
	})
}

func (c *config) verifyFlags() uint32 {
	oblivious := len(c.obliviousNodes) > 0
	return flags(map[uint32]bool{
		verifyPAP:              oblivious || c.privacyMode == PrivacyBasic,
		verifyOblivious:        oblivious,
		verifySkipWSPCheck:     c.skipWSPCheck,
		verifyLogsCompleteness: c.logsCompleteness,
		verifyAcceptZKProof:    c.zkProof,
		verifySkipForkSchedule: c.skipForkSchedule,
		verifyNoLocalFallback:  !c.localFallback,
	})
}
