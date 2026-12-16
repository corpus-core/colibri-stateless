# Guest-program rotation checklist

Use this when `program/src/main.rs` (or anything that changes the guest ELF) is modified.
A guest change rotates `VK_PROGRAM_HASH`. Existing Groth16 proofs become unverifiable.
The recursive chain must restart from a new trust anchor and a non-recursive baseline proof.

Period-store files use unsuffixed names (`zk_proof_g16.bin`, `zk_proof.ssz`, …), matching
`scripts/run_zk_proof.sh`. The packed SSZ type is `ZKSyncDataV6` (union index 2). Do not
add a new union variant unless the on-wire proof size changes.

## 1. Rebuild and freeze the guest ELF

```bash
cd src/chains/eth/zk_proof/program
cargo prove build
cp ../target/elf-compilation/riscv64im-succinct-zkvm-elf/release/eth-sync-program \
   elf/eth_sync_program
```

Commit `elf/eth_sync_program`. `scripts/run_zk_proof.sh` uses this frozen ELF and will not
rebuild the guest if the file exists. A rebuild on another toolchain pin changes the digest.

Pin the SP1 toolchain with `sp1up -v v6.3.0` (directory name `aqFpu2ZKYP` at the time of writing).

**Since the SP1 v6.10.0 rotation, the committed ELF must come from the reproducible
Docker build.** A local `cargo prove build` embeds absolute paths of the build host
(`~/.cargo/registry/...`, `~/.cargo/git/...`) into the ELF, so two machines with the
same toolchain still produce different ELFs and different `VK_PROGRAM_HASH` values.
Nobody could then check that the pinned hash belongs to the published source. Build
inside the SP1 image instead, where all paths are fixed:

```bash
cd src/chains/eth/zk_proof/program
cargo prove build --docker --tag v6.10.0 --output-directory /tmp/elf-docker
cp /tmp/elf-docker/eth-sync-program elf/eth_sync_program
shasum -a 256 elf/eth_sync_program   # anyone repeating these steps gets the same hash
```

SP1 v6.10.0 rotation: `sha256(elf/eth_sync_program)` =
`9aad98db921cfc94b61cbf374faf2e70b0dd694b3d26c26fb950d6b984547e6d`,
`VK_PROGRAM_HASH` = `0x0096983dc64c339c77d58cc74b22baecee9b17935f816538c1ec02daa9adc140`.
Baselines of that rotation (non-recursive, `zk_sync_keys_root` = `current_keys_root`):
mainnet 1938 (`0x2db9a54d…f477`, fixture `test/data/zk_data/1938`), sepolia 1441
(`0x309211ef…fd15`), gnosis 3868 (`0x0bb7d44c…80de`).

The Docker tag must match `sp1-zkvm` / `sp1-sdk` in `Cargo.toml`. For local development
builds the pinned toolchain is `sp1up -v v6.10.0` (rustc `1.96.0-dev`);
`scripts/run_zk_proof.sh` selects it by that rustc version, because the toolchain
directory name differs per install.

## 2. Rotate `VK_PROGRAM_HASH` only

The C verifier binds the Groth16 proof to `VK_PROGRAM_HASH` (guest digest) plus the
circuit points (`VK_ROOT`, ALPHA, BETA, IC, …).

- Guest-only change: update **`VK_PROGRAM_HASH`** in
  `src/chains/eth/zk_verifier/zk_verifier_constants.h`.
- Leave ALPHA / BETA / GAMMA / DELTA / IC / `VK_ROOT` unchanged unless the SP1 Groth16
  circuit version itself changes.
- Do **not** import points from `~/.sp1/circuits/groth16/v5.0.0/` (that is the leftover
  v5 wrapper). The live circuit is SP1 v6.

`export_vk` can print the new digest. If it panics on `ALPHA_X` because it still points at
the v5 Solidity wrapper, take the printed `FFBn254Fr(0x…)` hash and patch `VK_PROGRAM_HASH`
by hand. Do not let it overwrite the v6 Groth16 points.

Rebuild `zk_verifier` and confirm old fixtures skip rather than fail
(`test/unittests/test_zk_proof.c`).

The current guest commits a 32-byte `program_hash` at public-value offset 136
(168 bytes total). The host supplies `program_vkey_hash` from the current ELF's
verification key; the guest preserves that identity across every child proof.
The C sync verifier reconstructs the appended hash from the registered outer key,
so both the pinned program hash and this public commitment must rotate together.
Do not reuse a compressed proof or public-value file from a guest without this
commitment, even when its committee roots and period would otherwise match.

Rebuild the host with `cargo build --release --locked -p eth-sync-script` and deploy
the host, frozen ELF, and native verifier together. The previous host input format
does not include `program_vkey_hash` and cannot be used with this guest.
The host rejects a previous key that differs from the current ELF's key before
execution or proving. `--execute` remains simulation; use compressed/Groth16 proof
generation and verification to establish the cryptographic recursion linkage.

Set `C4_ZK_SYNC_MIN_CLIENT_VERSION` in `src/chains/eth/prover/beacon.h` to the release
that ships the new `VK_PROGRAM_HASH`, and update
`test_version_gate_zk_sync_requires_rotated_guest` in
`test/unittests/test_finalized_header_proof.c`. The server clears the ZK flag for every
older client, so those clients sync with light client updates instead of receiving a
proof they would reject. Deploy the servers and build at least one proof of the new
guest before publishing the client release: a new client at an old server would get an
old-guest proof and fail.

## 3. Pick the first proof period

`eth_proof_sync` for period `P` fetches LCU(`P-2`) and LCU(`P-1`):

| Field in `sync.ssz` | Source | Committee |
|---|---|---|
| `oldKeys` | LCU(`P-2`).`nextSyncCommittee.pubkeys` | period `P-1` |
| `newKeys` | LCU(`P-1`).`nextSyncCommittee.pubkeys` | period `P` |

The latest period that already has `sync.ssz` is the first proof you can build today.
The next period needs tomorrow's LCU.

Do **not** recurse from a proof produced by the previous guest. `run_zk_proof.sh` auto-detects
`../<P-1>/zk_proof.bin`. If that file exists from an old run, remove it or the host will
feed a VK-mismatched previous proof into the guest.

## 4. Compute the trust anchor (pubkeys only)

The guest hashes **512 BLS pubkeys** (`create_root_hash`). That is *not* the Light Client
`SyncCommittee` container root (container = `hash(pubkeys_root, aggregatePubkey_root)`).

```bash
# Correct: pubkeys-only HTR of the first proof's current committee
./build/default/bin/ssz build/<chain>/<P>/sync.ssz proof oldKeys -h

# Equivalent: newKeys of the previous period
./build/default/bin/ssz build/<chain>/<P-1>/sync.ssz proof newKeys -h
```

**Wrong** (this was the 2026-08 rotation bug):

```bash
# Container HTR — includes aggregatePubkey. Must not be zk_sync_keys_root.
./build/default/bin/ssz build/<chain>/<P-2>/lcu.ssz -t lcu nextSyncCommittee -h
```

Cross-check against an *old* recursive `zk_pub.bin` if one is still around:

- Bytes `32..63` (`next_keys_root`) must equal that period's `sync.ssz` `newKeys` HTR.
- Bytes `0..31` (`current_keys_root`) on a **recursive** proof are the *old chain* anchor,
  not this period's `oldKeys`. Only a non-recursive baseline has
  `current_keys_root == oldKeys` HTR.
- For a newly generated 168-byte output, bytes `136..167` must be the SP1
  `hash_bn254()` encoding of the selected program VK. The sync verifier rebuilds
  these bytes from its registered key instead of accepting a separate identity.


Write the pubkeys-only root into `chain_spec_t.zk_sync_keys_root` in
`src/chains/eth/ssz/chain_spec.c` and pin it in
`test/unittests/test_eth_chain_spec.c` (`test_zk_sync_trust_anchors`).

## 5. Remove leftover artifacts on the first-proof period

Keep `sync.ssz` and witness `sig_*`. Delete previous-guest ZK files so the period store
cannot serve or recurse on them:

```bash
rm -f build/<chain>/<P>/zk_*.bin build/<chain>/<P>/zk_*.ssz
```

Leftover `*_v6.*` names from the old dual-serve window are ignored. After deploy:

```bash
# optional cleanup of the retired suffix (safe once the new guest is live)
find build/<chain> -name 'zk_*_v6.*' -delete
```

The automatic prover verifies before accepting a baseline; a leftover old-guest
`zk_proof_g16.bin` fails the new `VK_PROGRAM_HASH` and is skipped. The newest
valid `zk_proof_g16.bin` + `zk_pub.bin` wins.

## 6. Execute, then prove (no recursion)

```bash
# Fast guest simulation — must print "Valid transition to period <P>"
./scripts/run_zk_proof.sh --period <P> --execute --output build/<chain>

# Baseline Groth16 via the SP1 network (do not pass --prev-period)
export SP1_PRIVATE_KEY_FILE=/path/to/.proverkey   # gitignored
./scripts/run_zk_proof.sh --period <P> --prove --groth16 --network --output build/<chain>
```

`--execute` / `--prove` write the same filenames the period-store prover consumes:

```
zk_pub.bin          168 bytes: current = oldKeys HTR, next = newKeys HTR, period = P, program hash
zk_proof_g16.bin    356-byte Groth16
zk_proof.bin        compressed (recursion input for P+1)
zk_vk_raw.bin       compressed VK (recursion input for P+1)
```

The server packs `zk_proof_g16.bin` into `zk_proof.ssz` (`ZKSyncDataV6`).

## 7. Verify with the C verifier

```bash
./build/default/bin/verify_zk_proof_cli \
  build/<chain>/<P>/zk_proof_g16.bin \
  build/<chain>/<P>/zk_pub.bin
```

`current_keys_root` in `zk_pub` must equal `zk_sync_keys_root` in `chain_spec.c`.
The automatic prover (`c4_period_prover_on_checkpoint`) will then recurse `P+1`
once `sync.ssz` for that period exists (needs the next LCU).

## 8. Guest gindex reminder

`c4_next_sync_committee_gindex` returns the **container** leaf in `BeaconState`
(Deneb 55 / Electra-Fulu 87 / Gloas 2946). The guest and `proof_sync.c` both do

```text
expected_gidx = ssz_add_gindex(19, next_sync_committee_gindex) * 2
```

The `* 2` steps into `SyncCommittee.pubkeys` (left child). Gloas only moves the
committee inside the ProgressiveContainer; `SyncCommittee` itself stays
`{pubkeys, aggregatePubkey}`. Proof node count is `1 + branch + 4`
(1 aggregate helper, 5/6/11 LCU branch nodes, 4 header nodes) → depth 10 / 11 / 16.

Pin this in `test_zk_sync_proof_expected_gidx_depths` (expected 1262 / 2478 / 79620).

## Clients below 3.0.0

This prover does not dual-serve the previous guest. HTTP forwards clients `< 3.0.0`
to the parallel v2 prover (`c4_try_forward_legacy_proof`).
