const { parse_ssz_files } = require('./parse_defs')
const { read_summary, get_doc_path, get_full_src_path } = require('./utils')
const { get_cmake_options } = require('./cmake')
const { find_links_in_dir, replace_links_in_dir } = require('./links')

const doc_files = [
    // typedefs
    "chains/eth/verifier/eth_verify.c",
    "chains/eth/ssz/beacon_denep.c",
    "chains/eth/ssz/verify_types.c",
    "chains/eth/ssz/verify_proof_types.h",
    "chains/eth/ssz/verify_data_types.h",
    "chains/eth/verifier/verify_simulate.c",
    "chains/eth/verifier/verify_local.c",

    "chains/op/verifier/op_verify.c",
    "chains/op/kona_bridge/README.md",

    "chains/eez/verifier/eez_verify.c",

    "chains/eth/threat_model.md",
    "chains/eth/pap.md",
    "chains/eth/tsa.md",
    "chains/eth/benchmark.md",
    "limits.md",
    "input_validation.md",
    "chains/eth/server/PERIOD_STORE.md",

    // adding a new chain (CMake helpers, runtime hooks, EXTRA_CHAIN)
    "chains/adding_a_chain.md",
    "chains/arb/doc.md",

    "util/chains.c",

    // cli
    "cli/prover.c",
    "cli/ssz.c",
    "cli/verifier.c",

    // bindings
    "../bindings/dart/doc.md",
    "../bindings/emscripten/doc.md",
    "../bindings/emscripten/packages/explainer/doc.md",
    "../bindings/kotlin/doc.md",
    "../bindings/swift/doc.md",
    "../bindings/python/doc.md",
    "../bindings/rust/doc.md",
    "../bindings/go/doc.md",

    // installer
    "../installer/README.md",
    "../installer/macos/README.md",
    "../installer/linux/README.md",
    "../installer/windows/README.md",
    "../installer/homebrew/README.md",


    // api
    "verifier/verify.h",
    "prover/prover.h",
    "prover/prover_flags.h", // the prover flags, documented on the prover.h page
    "util/bytes.h",
    "util/ssz.h",
    "util/crypto.h",
    "util/state.h",
    "util/plugin.h",
    "api/colibri.h",
    "server/API.md",
    "server/benchmarks.md",
]

// the folders where to replace the links
const link_dirs = [
    'developer-guide',
    'introduction',
    'specifications',
]

// a list of types to replace with external types.
const extern_types = {
    BeaconBlockHeader: 'https://ethereum.github.io/consensus-specs/specs/phase0/beacon-chain/#beaconblockheader',
    DenepExecutionPayload: 'https://ethereum.github.io/consensus-specs/specs/deneb/beacon-chain/#executionpayload',
    LightClientUpdate: 'https://ethereum.github.io/consensus-specs/specs/altair/light-client/sync-protocol/#lightclientupdate',
    DenepLightClientUpdate: 'https://ethereum.github.io/consensus-specs/specs/altair/light-client/sync-protocol/#lightclientupdate',
    ElectraLightClientUpdate: 'https://ethereum.github.io/consensus-specs/specs/altair/light-client/sync-protocol/#lightclientupdate',
    ElectraLightClientBootstrap: 'https://ethereum.github.io/consensus-specs/specs/altair/light-client/sync-protocol/#lightclientbootstrap',
    DenepLightClientBootstrap: 'https://ethereum.github.io/consensus-specs/specs/altair/light-client/sync-protocol/#lightclientbootstrap',
}

const rpc_docs = {
    eth: 'https://www.alchemy.com/docs/node/ethereum/ethereum-api-endpoints',
    op: 'https://www.alchemy.com/docs/node/op-mainnet/op-mainnet-api-endpoints',
}

const summary = read_summary()
summary.set_sections(parse_ssz_files(doc_files, rpc_docs))
summary.set_sections(get_cmake_options())
summary.write()

// update links
let links = {}
link_dirs.forEach(dir => find_links_in_dir(dir, links))
Object.keys(extern_types).forEach(type => links[type] = { url: extern_types[type] })
link_dirs.forEach(dir => replace_links_in_dir(dir, links))

