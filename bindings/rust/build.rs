// Build script for the `colibri-stateless` crate.
//
// The crate needs a set of native static libraries produced from the C
// code in `src/api/` (`api` + `api_ffi`) and the core Colibri libraries
// (verifier, prover, chain modules, third-party crypto). This script
// covers three scenarios:
//
// 1. `COLIBRI_LIB_DIR` env var: skip building and link statically
//    against the archives already present in that directory. Used by
//    CI when the native library is produced by a separate job.
// 2. Dev mode: when the crate is inside the upstream repository (i.e.
//    the parent directory contains `CMakeLists.txt`), invoke CMake to
//    build a curated set of targets, then either merge them into a
//    single archive or emit multiple `-l static=<name>` directives.
// 3. Published mode: when installed from crates.io the C sources are
//    missing; with the `prebuilt` feature (default) the script downloads
//    a prebuilt archive from GitHub Releases matching the crate version.
//    Without it, the build never downloads anything itself. A downloaded
//    archive is linked only if its SHA-256 matches `native-checksums.txt`,
//    which the release workflow adds to the published crate.
//
// `DOCS_RS=1` and `COLIBRI_SKIP_NATIVE=1` skip everything (used by
// rustdoc and CI systems that build the native library separately).
// `COLIBRI_CMAKE_BUILD_DIR` relocates the CMake tree of scenario 2, which
// otherwise lives under `OUT_DIR`. `C4_VERSION` overrides the version
// the C core is built with (default: the crate version). CMake's
// FetchContent settings are passed through: `FETCHCONTENT_FULLY_DISCONNECTED`,
// `FETCHCONTENT_UPDATES_DISCONNECTED`, `FETCHCONTENT_BASE_DIR`, and
// `FETCHCONTENT_SOURCE_DIR_<NAME>` (build a dependency from local sources)
// for every dependency listed in `fetchcontent-deps.txt`.

use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

fn main() {
    println!("cargo:rerun-if-env-changed=COLIBRI_LIB_DIR");
    println!("cargo:rerun-if-env-changed=COLIBRI_CMAKE_BUILD_DIR");
    println!("cargo:rerun-if-env-changed=COLIBRI_SKIP_NATIVE");
    println!("cargo:rerun-if-env-changed=C4_VERSION");
    println!("cargo:rerun-if-env-changed=DOCS_RS");
    println!("cargo:rerun-if-env-changed=CARGO_FEATURE_OP");
    println!("cargo:rerun-if-env-changed=CARGO_FEATURE_PROVER");
    println!("cargo:rerun-if-changed=build.rs");

    let target = env::var("TARGET").expect("TARGET env var must be set by cargo");
    let manifest_dir = PathBuf::from(
        env::var("CARGO_MANIFEST_DIR").expect("CARGO_MANIFEST_DIR must be set by cargo"),
    );

    if env::var("DOCS_RS").is_ok() {
        return;
    }

    if env::var("COLIBRI_SKIP_NATIVE").ok().as_deref() == Some("1") {
        println!(
            "cargo:warning=COLIBRI_SKIP_NATIVE=1 -- skipping native lib build/link. \
             Provide -lc4 (or the individual archives) yourself."
        );
        return;
    }

    let link = resolve_link_setup(&manifest_dir, &target);

    for search in &link.search_paths {
        println!("cargo:rustc-link-search=native={}", search.display());
    }
    for lib in &link.static_libs {
        println!("cargo:rustc-link-lib=static={lib}");
    }

    link_system_libs(&target);
}

/// Re-run the build script when the C sources change.
///
/// Deliberately does **not** watch the CMake output directory: it can
/// live inside the repository (on Windows, or via
/// `COLIBRI_CMAKE_BUILD_DIR`), and watching it would make every build
/// dirty the inputs of the next one and Cargo would rebuild forever.
fn emit_source_rerun_hints(repo_root: &Path) {
    for rel in [
        "CMakeLists.txt",
        "src/api/colibri.c",
        "src/api/colibri_common.c",
        "src/api/colibri.h",
        "src",
        "libs/crypto",
    ] {
        let path = repo_root.join(rel);
        if path.exists() {
            println!("cargo:rerun-if-changed={}", path.display());
        }
    }
}

struct LinkSetup {
    search_paths: Vec<PathBuf>,
    static_libs: Vec<String>,
}

/// Build a `LinkSetup` that links every static archive found (recursively)
/// under `dir`.
fn link_setup_from_dir(dir: &Path, target: &str) -> LinkSetup {
    let mut static_libs = Vec::new();
    for archive in find_static_archives(dir, target) {
        let name = archive_lib_name(&archive, target);
        if !static_libs.contains(&name) {
            static_libs.push(name);
        }
    }
    LinkSetup {
        search_paths: vec![dir.to_path_buf()],
        static_libs,
    }
}

fn resolve_link_setup(manifest_dir: &Path, target: &str) -> LinkSetup {
    if let Ok(dir) = env::var("COLIBRI_LIB_DIR") {
        let dir = PathBuf::from(dir);
        assert!(
            dir.exists(),
            "COLIBRI_LIB_DIR ({}) does not exist",
            dir.display(),
        );
        // Link every archive found in the directory -- works both for
        // a single combined `libc4.a` and for the multi-archive layout
        // shipped in the release assets.
        let setup = link_setup_from_dir(&dir, target);
        assert!(
            !setup.static_libs.is_empty(),
            "COLIBRI_LIB_DIR ({}) contains no static libraries",
            dir.display(),
        );
        return setup;
    }

    // WebAssembly targets are not supported by the native distribution:
    // no prebuilt release assets exist and the C core cannot be linked
    // against rustc's wasm targets (different ABI / no libc). Fail early
    // with a pointer to the supported alternative.
    if target.starts_with("wasm32") || target.starts_with("wasm64") {
        panic!(
            "colibri-stateless: WebAssembly targets ({target}) are not supported.\n\
             \n\
             For browser / wasm environments use the JS/TS binding instead:\n\
             https://www.npmjs.com/package/@corpus-core/colibri-stateless\n\
             \n\
             If you have static archives built for your wasm target (e.g.\n\
             via wasi-sdk), point COLIBRI_LIB_DIR at them to override this."
        );
    }

    let repo_root = manifest_dir
        .parent()
        .and_then(Path::parent)
        .map(Path::to_path_buf);
    if let Some(root) = repo_root.as_ref() {
        if root.join("CMakeLists.txt").exists() && root.join("src/api/colibri.c").exists() {
            return build_with_cmake(root, target);
        }
    }

    // Downloading is opt-in through the `prebuilt` feature (on by
    // default), so `default-features = false` builds stay offline.
    let prebuilt = env::var_os("CARGO_FEATURE_PREBUILT").is_some();
    if prebuilt {
        if let Some(setup) = fetch_prebuilt(target) {
            return setup;
        }
    }

    panic!(
        "colibri-stateless: cannot locate the native library.\n\
         \n\
         Set COLIBRI_LIB_DIR=<dir with the static archives> to point at\n\
         pre-built static libraries, or build from a git checkout so `build.rs` can\n\
         invoke CMake automatically{}. See bindings/rust/README.md for\n\
         details.",
        if prebuilt {
            ""
        } else {
            ", or enable the `prebuilt` feature to download a release archive"
        }
    );
}

/// Directory the CMake tree is configured and built in.
///
/// `COLIBRI_CMAKE_BUILD_DIR` when set. Otherwise `OUT_DIR`, so the build
/// never writes into the source tree, which may be a shared Cargo git
/// checkout or a read-only vendored copy.
///
/// Windows hosts keep the tree in `build-rust/<target>` at the repo root
/// by default: `OUT_DIR` contains the profile plus a Cargo build hash
/// (`.../release/build/colibri-stateless-<hash>/out`) and pushes the
/// deep `_deps/evmone_external-src/.git/modules/...` paths of the
/// vendored dependencies past Windows' 260-character `MAX_PATH` limit,
/// which makes the FetchContent submodule clone fail with "Filename too
/// long". Override with `COLIBRI_CMAKE_BUILD_DIR` when that default still
/// ends up too long (e.g. a deeply nested checkout).
///
/// The sub-directories encode whether `CHAIN_OP` and `PROVER` are off so
/// that a previous build with the opposite feature setting cannot pollute
/// the current archive set (CMake caches both in `CMakeCache.txt`, and
/// the generated dispatchers differ between the configurations).
fn cmake_build_root(
    repo_root: &Path,
    target: &str,
    op_enabled: bool,
    prover_enabled: bool,
) -> PathBuf {
    let mut dir = match env::var_os("COLIBRI_CMAKE_BUILD_DIR") {
        Some(dir) => PathBuf::from(dir),
        // `/build-*` is git-ignored at the repo root.
        None if cfg!(windows) => repo_root.join("build-rust").join(target),
        None => PathBuf::from(env::var_os("OUT_DIR").expect("OUT_DIR must be set by cargo"))
            .join("cmake"),
    };
    if !op_enabled {
        dir = dir.join("no-op");
    }
    if !prover_enabled {
        dir = dir.join("no-prover");
    }
    dir
}

/// Invoke CMake in the repo checkout to produce the archives, then
/// link against every archive we need.
fn build_with_cmake(repo_root: &Path, target: &str) -> LinkSetup {
    // We deliberately do NOT use `COMBINED_STATIC_LIB` from the repo's
    // CMakeLists.txt: its dependency walk misses transitive static
    // libraries and produces an archive with only `verify.o` +
    // `prover.o`. Instead we build the top-level targets we need and
    // link every resulting `.a` file individually -- reliable and
    // avoids touching shared CMake logic.
    emit_source_rerun_hints(repo_root);
    // `CARGO_FEATURE_OP` is set by Cargo to "1" when the `op` feature is
    // enabled (default). When disabled the OP-Stack chain module is left
    // out of both the CMake build and the subsequent extra-target walk.
    let op_enabled = env::var_os("CARGO_FEATURE_OP").is_some();
    // Without the `prover` feature the C core is built verifier-only:
    // no prover code is compiled, and the RPC context never proves
    // locally.
    let prover_enabled = env::var_os("CARGO_FEATURE_PROVER").is_some();
    let out_dir = cmake_build_root(repo_root, target, op_enabled, prover_enabled);
    let mut cfg = cmake::Config::new(repo_root);
    cfg.out_dir(&out_dir)
        .define("CURL", "OFF")
        .define("CLI", "OFF")
        .define("HTTP_SERVER", "OFF")
        .define("CHAIN_OP", if op_enabled { "ON" } else { "OFF" })
        .define("PROVER", if prover_enabled { "ON" } else { "OFF" })
        .define("CMAKE_BUILD_TYPE", "Release")
        .define("CMAKE_POSITION_INDEPENDENT_CODE", "ON")
        // Not `git describe`: a Cargo git checkout need not carry the
        // tags, and a vendored copy has no `.git` at all.
        .define("C4_VERSION", c4_version())
        // `build` builds ALL_BUILD implicitly, which contains every
        // registered chain module plus the deps.
        .build_target("verifier");
    forward_fetchcontent_settings(&mut cfg);
    let dst = cfg.build();
    let build_dir = dst.join("build");

    // We also need the prover / chain module archives that aren't
    // pulled in by "verifier" alone. A second build call reuses the
    // same build directory and just adds targets. The OP targets are
    // only pulled in when the `op` feature is active, matching
    // `CHAIN_OP` above, and the prover targets only with `prover`,
    // matching `PROVER`.
    let mut extra_targets: Vec<&str> = vec!["eth_verifier", "api_ffi"];
    if prover_enabled {
        extra_targets.extend(["prover", "eth_prover"]);
    }
    if op_enabled {
        extra_targets.push("op_verifier");
        if prover_enabled {
            extra_targets.push("op_prover");
        }
    }
    for tgt in extra_targets {
        // Use raw `cmake --build <dir> --target <t>` so we don't reset
        // build-system state. `--config` is required for multi-config
        // generators (Visual Studio, Xcode), which otherwise default to
        // Debug and would produce archives the rest of the build cannot
        // find.
        let ok = Command::new("cmake")
            .arg("--build")
            .arg(&build_dir)
            .arg("--config")
            .arg("Release")
            .arg("--target")
            .arg(tgt)
            .status()
            .map(|s| s.success())
            .unwrap_or(false);
        if !ok {
            println!("cargo:warning=Failed to build extra target {tgt}");
        }
    }

    // Discover every static archive under the build dir, including
    // `libapi.a` / `libapi_ffi.a` from `src/api`. We link them all --
    // macOS/BSD `ld` and GNU `ld --start-group` both handle the
    // resulting order-independence for us.
    let mut search_paths = Vec::new();
    let mut static_libs: Vec<String> = Vec::new();
    let archives = find_static_archives(&build_dir, target);
    for archive in archives {
        let name = archive_lib_name(&archive, target);
        let dir = archive
            .parent()
            .expect("archive path should have parent")
            .to_path_buf();
        if !search_paths.contains(&dir) {
            search_paths.push(dir);
        }
        if !static_libs.contains(&name) {
            static_libs.push(name);
        }
    }

    LinkSetup {
        search_paths,
        static_libs,
    }
}

/// Version the C core is built with: `C4_VERSION` when set, otherwise
/// the crate version. The core reports it to remote provers
/// (`c4_current_version_number`), which pick the proof format by it.
fn c4_version() -> String {
    env::var("C4_VERSION")
        .ok()
        .filter(|v| !v.is_empty())
        .unwrap_or_else(|| env::var("CARGO_PKG_VERSION").expect("CARGO_PKG_VERSION must be set"))
}

/// Pass CMake's FetchContent settings through from the environment:
/// `FETCHCONTENT_FULLY_DISCONNECTED=ON` forbids any download, and
/// `FETCHCONTENT_SOURCE_DIR_<NAME>` builds a third-party dependency from
/// a local copy instead of fetching it.
///
/// One fixed list serves both the forwarding and the rerun directives,
/// so Cargo reruns this script when any of them is set, changed or
/// removed. The dependency names come from `fetchcontent-deps.txt`.
fn forward_fetchcontent_settings(cfg: &mut cmake::Config) {
    let deps = include_str!("fetchcontent-deps.txt")
        .lines()
        .map(str::trim)
        .filter(|line| !line.is_empty() && !line.starts_with('#'))
        .map(|dep| format!("FETCHCONTENT_SOURCE_DIR_{dep}"));
    let settings = [
        "FETCHCONTENT_FULLY_DISCONNECTED",
        "FETCHCONTENT_UPDATES_DISCONNECTED",
        "FETCHCONTENT_BASE_DIR",
    ]
    .into_iter()
    .map(String::from);
    for name in settings.chain(deps) {
        println!("cargo:rerun-if-env-changed={name}");
        if let Some(value) = env::var_os(&name) {
            cfg.define(&name, value);
        }
    }
}

fn find_static_archives(root: &Path, target: &str) -> Vec<PathBuf> {
    let mut out = Vec::new();
    if !root.exists() {
        return out;
    }
    walk_archives(root, target, &mut out);
    out
}

fn walk_archives(dir: &Path, target: &str, out: &mut Vec<PathBuf>) {
    let Ok(entries) = fs::read_dir(dir) else {
        return;
    };
    for entry in entries.flatten() {
        let path = entry.path();
        if path.is_dir() {
            walk_archives(&path, target, out);
        } else if is_static_archive(&path, target) {
            out.push(path);
        }
    }
}

/// Note the check is against `TARGET`, not a `cfg!` on the build
/// script itself -- the build script is compiled for the host, so
/// `cfg!(target_env = "msvc")` would report the wrong answer when
/// cross-compiling to or from Windows.
fn is_static_archive(p: &Path, target: &str) -> bool {
    match p.extension().and_then(|e| e.to_str()) {
        Some("a") => true,
        Some("lib") => target.contains("msvc"),
        _ => false,
    }
}

fn archive_lib_name(p: &Path, target: &str) -> String {
    let stem = p
        .file_stem()
        .and_then(|s| s.to_str())
        .unwrap_or("")
        .to_string();
    // Unix archives are `lib<name>.a` and the linker wants `<name>`.
    // MSVC takes the file stem verbatim, so stripping a `lib` prefix
    // there would turn a genuine `libfoo.lib` into an unresolvable
    // `foo.lib`.
    if target.contains("msvc") {
        stem
    } else {
        stem.strip_prefix("lib").unwrap_or(&stem).to_string()
    }
}

/// File in the published crate that pins the SHA-256 of every prebuilt
/// archive of this version (`<hex digest>  <asset name>` per line, the
/// `sha256sum` format). The release workflow writes it from the archives it
/// uploads, right before `cargo publish`; crates.io content is immutable, so
/// a replaced release asset no longer matches.
const NATIVE_CHECKSUMS: &str = "native-checksums.txt";

/// Looks up the pinned SHA-256 of the release archive `asset` in
/// `NATIVE_CHECKSUMS` next to this crate's `Cargo.toml` (`manifest_dir`).
/// Returns the lowercase hex digest, or `None` if the file or the entry is missing.
fn pinned_checksum(manifest_dir: &Path, asset: &str) -> Option<String> {
    let list = fs::read_to_string(manifest_dir.join(NATIVE_CHECKSUMS)).ok()?;
    list.lines().find_map(|line| {
        let mut parts = line.split_whitespace();
        let digest = parts.next()?;
        let name = parts.next()?.trim_start_matches('*');
        (name == asset && digest.len() == 64 && digest.bytes().all(|b| b.is_ascii_hexdigit()))
            .then(|| digest.to_ascii_lowercase())
    })
}

/// Computes the SHA-256 of the file at `path` as lowercase hex, or `None`
/// if the file cannot be read.
fn sha256_file(path: &Path) -> Option<String> {
    use sha2::{Digest, Sha256};
    use std::io::Read;
    let mut file = fs::File::open(path).ok()?;
    let mut hasher = Sha256::new();
    let mut buf = [0u8; 64 * 1024];
    loop {
        let n = file.read(&mut buf).ok()?;
        if n == 0 {
            break;
        }
        hasher.update(&buf[..n]);
    }
    Some(
        hasher
            .finalize()
            .iter()
            .map(|b| format!("{b:02x}"))
            .collect(),
    )
}

/// Try to download a prebuilt static-library archive matching the
/// current crate version and target triple. Uses `curl` and `tar`
/// which are available on all Tier-1 platforms.
///
/// The archive is linked only if its SHA-256 equals the digest pinned in
/// `native-checksums.txt` of this crate. Without a pinned digest (for
/// example a crate packaged outside the release workflow) nothing is
/// downloaded.
fn fetch_prebuilt(target: &str) -> Option<LinkSetup> {
    let version = env::var("CARGO_PKG_VERSION").ok()?;
    let out_dir = PathBuf::from(env::var("OUT_DIR").ok()?);
    let manifest_dir = PathBuf::from(env::var("CARGO_MANIFEST_DIR").ok()?);
    let extract_dir = out_dir.join("prebuilt");
    let asset = format!("colibri-native-{target}.tar.gz");

    println!("cargo:rerun-if-changed={NATIVE_CHECKSUMS}");
    let Some(expected) = pinned_checksum(&manifest_dir, &asset) else {
        eprintln!(
            "cargo:warning=No SHA-256 for {asset} pinned in {NATIVE_CHECKSUMS}; refusing to download an unverified native archive"
        );
        return None;
    };

    // The sentinel records the digest it was extracted from, so a changed pin
    // (or an extraction from before this check existed) triggers a fresh download.
    let sentinel = extract_dir.join(".ok");
    let sentinel_value = format!("{version} {expected}\n");
    if fs::read_to_string(&sentinel).ok().as_deref() != Some(sentinel_value.as_str()) {
        let url = format!(
            "https://github.com/corpus-core/colibri-stateless/releases/download/v{version}/{asset}"
        );
        let archive_path = out_dir.join(&asset);
        let _ = fs::remove_dir_all(&extract_dir);

        if !download(&url, &archive_path) {
            eprintln!("cargo:warning=Could not download {url}");
            return None;
        }
        match sha256_file(&archive_path) {
            Some(actual) if actual == expected => {}
            actual => {
                let _ = fs::remove_file(&archive_path);
                panic!(
                    "colibri-stateless: SHA-256 mismatch for {asset}: expected {expected}, got {}. \
                     The release archive does not match the digest published with this crate.",
                    actual.as_deref().unwrap_or("<unreadable>")
                );
            }
        }
        fs::create_dir_all(&extract_dir).ok()?;
        let ok = Command::new("tar")
            .arg("-xzf")
            .arg(&archive_path)
            .arg("-C")
            .arg(&extract_dir)
            .status()
            .map(|s| s.success())
            .unwrap_or(false);
        if !ok {
            eprintln!("cargo:warning=Extraction of {asset} failed");
            return None;
        }
        fs::write(&sentinel, sentinel_value).ok()?;
    }

    // Prebuilt archives ship every `.a` / `.lib` under `lib/`. Link
    // them all so the CI archive layout doesn't have to know which
    // symbols downstream crates end up pulling in.
    let lib_dir = extract_dir.join("lib");
    let setup = link_setup_from_dir(&lib_dir, target);
    if setup.static_libs.is_empty() {
        eprintln!(
            "cargo:warning=Prebuilt archive contained no static libraries under {}",
            lib_dir.display()
        );
        return None;
    }
    Some(setup)
}

fn download(url: &str, dest: &Path) -> bool {
    // HTTPS only (also across redirects) and bounded, so a stalled or downgraded
    // connection fails instead of hanging the build.
    let status = Command::new("curl")
        .args([
            "-fsSL",
            "--proto",
            "=https",
            "--proto-redir",
            "=https",
            "--connect-timeout",
            "30",
            "--max-time",
            "900",
            "-o",
        ])
        .arg(dest)
        .arg(url)
        .status();
    matches!(status, Ok(s) if s.success()) && dest.exists()
}

/// Platform system libraries required by the C core (C++ runtime for
/// `evmone`, TLS is handled by rustls in reqwest).
fn link_system_libs(target: &str) {
    if target.contains("apple") {
        println!("cargo:rustc-link-lib=c++");
        println!("cargo:rustc-link-lib=framework=CoreFoundation");
        println!("cargo:rustc-link-lib=framework=Security");
    } else if target.contains("msvc") {
        // The MSVC C++ runtime is pulled in automatically via the
        // `/DEFAULTLIB` directives that `cl` embeds into the object
        // files, so there is nothing to declare here. Both CMake (via
        // the `cmake` crate) and rustc default to the dynamic `/MD`
        // runtime, so the two halves agree.
    } else if target.contains("android") {
        println!("cargo:rustc-link-lib=c++_shared");
    } else if target.contains("linux") || target.contains("unknown-linux") {
        println!("cargo:rustc-link-lib=stdc++");
        println!("cargo:rustc-link-lib=m");
    }
}
