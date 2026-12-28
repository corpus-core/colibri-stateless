const fs = require('fs')
const { parse_ssz_files, build_ssz_catalog } = require('./parse_defs')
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

// Base URL of the Ethereum Spec-Viewer entry for an SSZ container. The
// viewer serves the nightly consensus-specs build; each SSZ object has a
// dedicated hash under `ssz_objects-<SpecName>`.
const SPEC_VIEWER_BASE = 'https://ethereum.github.io/spec-viewer/#consensus/nightly/ssz_objects-'

// Map Colibri SSZ type names to their canonical Consensus-Spec object name.
// The generator treats these names as external leaves: they are **not**
// expanded in the type tree and their references (both in the GitBook
// `Referenced Types` list and in the site viewer) point at the Spec-Viewer
// entry built from the mapped name.
const extern_types = {
    BeaconBlockHeader: 'BeaconBlockHeader',
    DenepExecutionPayload: 'ExecutionPayload',
    LightClientUpdate: 'LightClientUpdate',
    DenepLightClientUpdate: 'LightClientUpdate',
    ElectraLightClientUpdate: 'LightClientUpdate',
    GloasLightClientUpdate: 'LightClientUpdate',
    DenepLightClientBootstrap: 'LightClientBootstrap',
    ElectraLightClientBootstrap: 'LightClientBootstrap',
    GloasLightClientBootstrap: 'LightClientBootstrap',
    DenepWithdrawal: 'Withdrawal',
}

const rpc_docs = {
    eth: 'https://www.alchemy.com/docs/node/ethereum/ethereum-api-endpoints',
    op: 'https://www.alchemy.com/docs/node/op-mainnet/op-mainnet-api-endpoints',
}

const summary = read_summary()
const { types: ssz_types, sections: ssz_sections } = parse_ssz_files(doc_files, rpc_docs, extern_types)
summary.set_sections(ssz_sections)
summary.set_sections(get_cmake_options())
summary.write()

// Catalog of all SSZ types used by the site renderer to build an expandable
// type tree (see colibri-stateless-doc/site). Written after `summary.write()`
// so that each section's `full_path` is populated and the per-type doc
// location can be resolved.
const ssz_catalog = build_ssz_catalog(ssz_types, ssz_sections, extern_types, SPEC_VIEWER_BASE)
fs.writeFileSync(get_doc_path('ssz-types.json'), JSON.stringify(ssz_catalog, null, 2) + '\n')

// update links
let links = {}
link_dirs.forEach(dir => find_links_in_dir(dir, links))
Object.keys(extern_types).forEach(type => links[type] = { url: SPEC_VIEWER_BASE + extern_types[type] })
link_dirs.forEach(dir => replace_links_in_dir(dir, links))

