#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DART_NATIVE_DIR="$ROOT_DIR/bindings/dart/native"
BUILD_ROOT="$ROOT_DIR/build/flutter"
FLUTTER_PLUGIN_DIR="$ROOT_DIR/bindings/dart/flutter/colibri_flutter"

mkdir -p "$BUILD_ROOT"

print_usage() {
  echo "Usage: $0 [--android] [--ios] [--macos] [--linux] [--windows] [--all]"
  echo ""
  echo "Build platform-specific binaries for Flutter/Dart FFI."
  echo "Defaults to --all when no flags are provided."
}

want_android=false
want_ios=false
want_macos=false
want_linux=false
want_windows=false

if [[ $# -eq 0 ]]; then
  want_android=true
  want_ios=true
  want_macos=true
  want_linux=true
  want_windows=true
else
  for arg in "$@"; do
    case "$arg" in
      --android) want_android=true ;;
      --ios) want_ios=true ;;
      --macos) want_macos=true ;;
      --linux) want_linux=true ;;
      --windows) want_windows=true ;;
      --all) want_android=true; want_ios=true; want_macos=true; want_linux=true; want_windows=true ;;
      -h|--help) print_usage; exit 0 ;;
      *) echo "Unknown argument: $arg"; print_usage; exit 1 ;;
    esac
  done
fi

host_os="$(uname -s)"
host_arch="$(uname -m)"

android_host_tag() {
  case "$host_os" in
    Darwin)
      if [[ "$host_arch" == "arm64" ]]; then
        echo "darwin-arm64"
      else
        echo "darwin-x86_64"
      fi
      ;;
    Linux)
      echo "linux-x86_64"
      ;;
    *)
      echo ""
      ;;
  esac
}

build_android() {
  local ndk_root="${ANDROID_NDK_HOME:-${ANDROID_NDK:-}}"
  if [[ -z "$ndk_root" ]]; then
    local sdk_root="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-}}"
    if [[ -z "$sdk_root" ]]; then
      if [[ "$host_os" == "Darwin" ]]; then
        sdk_root="$HOME/Library/Android/sdk"
      else
        sdk_root="${HOME}/Android/Sdk"
      fi
    fi
    if [[ -n "$sdk_root" ]] && [[ -d "$sdk_root" ]]; then
      if [[ -d "$sdk_root/ndk" ]]; then
        local latest_ndk
        latest_ndk="$(ls -1 "$sdk_root/ndk" 2>/dev/null | sort -V | tail -n 1 || true)"
        if [[ -n "$latest_ndk" ]]; then
          ndk_root="$sdk_root/ndk/$latest_ndk"
          echo "Using Android NDK (from SDK): $ndk_root"
        fi
      fi
      if [[ -z "$ndk_root" ]] && [[ -d "$sdk_root/ndk-bundle" ]]; then
        ndk_root="$sdk_root/ndk-bundle"
        echo "Using Android NDK (ndk-bundle): $ndk_root"
      fi
    fi
  else
    echo "Using Android NDK (ANDROID_NDK_HOME/ANDROID_NDK): $ndk_root"
  fi
  if [[ -z "$ndk_root" ]]; then
    echo "Android NDK not found. Set ANDROID_NDK_HOME or install NDK via Android Studio (default: $HOME/Library/Android/sdk/ndk/<version> or \$ANDROID_HOME/ndk/<version>). Skipping Android."
    return
  fi
  export ANDROID_NDK_HOME="$ndk_root"
  export ANDROID_NDK="$ndk_root"

  local host_tag
  host_tag="$(android_host_tag)"
  if [[ -z "$host_tag" ]]; then
    echo "Unsupported host for Android NDK build: $host_os/$host_arch"
    return
  fi

  local toolchain="$ndk_root/build/cmake/android.toolchain.cmake"
  if [[ ! -f "$toolchain" ]]; then
    echo "Android toolchain not found: $toolchain"
    return
  fi

  local abis=("armeabi-v7a" "arm64-v8a" "x86_64")
  for abi in "${abis[@]}"; do
    echo "Building Android ($abi)..."
    local build_dir="$BUILD_ROOT/android/$abi"
    cmake -S "$ROOT_DIR" -B "$build_dir" \
      -DDART=ON \
      -DETH_ZKPROOF=ON \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_TOOLCHAIN_FILE="$toolchain" \
      -DANDROID_ABI="$abi" \
      -DANDROID_PLATFORM=android-23
    cmake --build "$build_dir" --target colibri_dart --config Release

    local src_lib="$DART_NATIVE_DIR/libcolibri.so"
    if [[ ! -f "$src_lib" ]]; then
      echo "Missing Android output: $src_lib"
      exit 1
    fi
    local dest_dir="$DART_NATIVE_DIR/android/$abi"
    mkdir -p "$dest_dir"
    cp "$src_lib" "$dest_dir/libcolibri.so"
    echo "Copied: $dest_dir/libcolibri.so"

    if [[ -d "$FLUTTER_PLUGIN_DIR/android/src/main/jniLibs" ]]; then
      local plugin_dir="$FLUTTER_PLUGIN_DIR/android/src/main/jniLibs/$abi"
      mkdir -p "$plugin_dir"
      cp "$src_lib" "$plugin_dir/libcolibri.so"
      echo "Copied: $plugin_dir/libcolibri.so"
    fi
  done
}

build_ios() {
  if [[ "$host_os" != "Darwin" ]]; then
    echo "iOS build requires macOS. Skipping iOS."
    return
  fi

  echo "Building iOS XCFramework..."
  "$ROOT_DIR/bindings/swift/build_ios.sh"

  local src_xcframework="$ROOT_DIR/build/ios/ios_arm64/c4_swift.xcframework"
  if [[ ! -d "$src_xcframework" ]]; then
    echo "Missing iOS XCFramework: $src_xcframework"
    exit 1
  fi

  local dest_dir="$DART_NATIVE_DIR/ios"
  rm -rf "$dest_dir/c4_swift.xcframework"
  mkdir -p "$dest_dir"
  cp -R "$src_xcframework" "$dest_dir/"
  echo "Copied: $dest_dir/c4_swift.xcframework"

  if [[ -d "$FLUTTER_PLUGIN_DIR/ios" ]]; then
    local plugin_dir="$FLUTTER_PLUGIN_DIR/ios/colibri_flutter/Frameworks"
    mkdir -p "$plugin_dir"
    rm -rf "$plugin_dir/c4_swift.xcframework"
    cp -R "$src_xcframework" "$plugin_dir/"
    echo "Copied: $plugin_dir/c4_swift.xcframework"
  fi
}

build_macos() {
  if [[ "$host_os" != "Darwin" ]]; then
    echo "macOS build requires a Mac host. Skipping macOS."
    return
  fi

  # Match the plugin podspec so the bundled dylib runs on every macOS version
  # supported by colibri_flutter instead of inheriting the host SDK version.
  local macos_deployment_target="10.15"
  local macos_archs=("arm64" "x86_64")
  local dylibs=()
  for arch in "${macos_archs[@]}"; do
    echo "Building macOS ($arch)..."
    local build_dir="$BUILD_ROOT/macos_$arch"
    cmake -S "$ROOT_DIR" -B "$build_dir" \
      -DDART=ON \
      -DETH_ZKPROOF=ON \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_OSX_DEPLOYMENT_TARGET="$macos_deployment_target" \
      -DCMAKE_OSX_ARCHITECTURES="$arch"
    cmake --build "$build_dir" --target colibri_dart

    local src_lib="$DART_NATIVE_DIR/libcolibri.dylib"
    if [[ ! -f "$src_lib" ]]; then
      echo "Missing macOS output for $arch: $src_lib"
      exit 1
    fi
    local arch_lib="$BUILD_ROOT/macos/libcolibri_$arch.dylib"
    mkdir -p "$BUILD_ROOT/macos"
    cp "$src_lib" "$arch_lib"
    dylibs+=("$arch_lib")
  done

  local dest_dir="$DART_NATIVE_DIR/macos"
  mkdir -p "$dest_dir"
  local universal="$dest_dir/libcolibri.dylib"
  lipo -create "${dylibs[@]}" -output "$universal"
  echo "Copied: $universal (universal)"

  # CMake POST_BUILD for each arch overwrites native/libcolibri.dylib with that
  # slice only; the last arch is x86_64, which breaks arm64 Dart VM tests.
  # Restore a host-loadable universal binary for local `dart test` / FFI use.
  cp "$universal" "$DART_NATIVE_DIR/libcolibri.dylib"
  echo "Restored: $DART_NATIVE_DIR/libcolibri.dylib (universal, for Dart host)"

  local plugin_frameworks="$FLUTTER_PLUGIN_DIR/macos/Frameworks"
  if [[ -d "$FLUTTER_PLUGIN_DIR/macos" ]]; then
    mkdir -p "$plugin_frameworks"
    cp "$universal" "$plugin_frameworks/libcolibri.dylib"
    echo "Copied: $plugin_frameworks/libcolibri.dylib"
    sync_colibri_flutter_macos_spm_artifacts "$universal"
  fi
}

# Copies the universal dylib and an XCFramework into the macOS plugin tree
# used by CocoaPods (Frameworks/) and Swift Package Manager (colibri_flutter/).
sync_colibri_flutter_macos_spm_artifacts() {
  local universal="$1"
  local macos_root="$FLUTTER_PLUGIN_DIR/macos"
  local spm_frameworks="$macos_root/colibri_flutter/Frameworks"
  local xcframework="$spm_frameworks/libcolibri.xcframework"

  mkdir -p "$spm_frameworks"
  cp "$universal" "$spm_frameworks/libcolibri.dylib"
  echo "Copied: $spm_frameworks/libcolibri.dylib"

  rm -rf "$xcframework"
  # Xcode 26 rejects two -library slices that share the same install name
  # (@rpath/libcolibri.dylib). A single universal Mach-O is valid for SPM.
  xcodebuild -create-xcframework -library "$universal" -output "$xcframework"
  echo "Created: $xcframework"

  assert_macos_colibri_dylib_exports "$universal"
  assert_macos_colibri_dylib_exports "$spm_frameworks/libcolibri.dylib"
}

# True when Mach-O slice `arch` exports `symbol` for dlsym.
# dyld_info reads the export trie. nm reads the symbol table, which can omit a
# symbol the dynamic linker still exports. Either listing is sufficient.
#
# The listing must not be piped into `grep -q`. This script sets `pipefail`,
# and `grep -q` exits at the first match, so the writer gets SIGPIPE (141) and
# the pipeline fails even though the symbol is there. Early names in a long
# export list (`c4_create_rpc_ctx`) then look missing, while later ones
# (`c4_reset_caches`) still match. A here-string keeps grep's own status.
macos_slice_exports_symbol() {
  local dylib="$1"
  local arch="$2"
  local symbol="$3"
  local needle=" _${symbol}"
  local out

  if command -v dyld_info >/dev/null 2>&1; then
    out="$(dyld_info -arch "$arch" -exports "$dylib" 2>/dev/null || true)"
    if grep -q "${needle}\$" <<< "$out"; then
      return 0
    fi
  fi

  out="$(nm -arch "$arch" -gU "$dylib" 2>/dev/null || true)"
  if grep -q "${needle}\$" <<< "$out"; then
    return 0
  fi
  return 1
}

assert_macos_colibri_dylib_exports() {
  local dylib="$1"
  # lipo -archs prints only architecture names, one per slice of a fat file.
  local arches=()
  local arch_line arch
  arch_line="$(lipo -archs "$dylib" 2>/dev/null || true)"
  # shellcheck disable=SC2206
  arches=($arch_line)
  if [[ ${#arches[@]} -eq 0 ]]; then
    echo "Error: $dylib has no Mach-O architectures (lipo -archs failed)."
    exit 1
  fi

  for arch in "${arches[@]}"; do
    if ! macos_slice_exports_symbol "$dylib" "$arch" c4_reset_caches; then
      echo "Error: $dylib ($arch) is missing exported c4_reset_caches (Dart 3.0 FFI requires it)."
      echo "dyld_info -arch $arch -exports:"
      dyld_info -arch "$arch" -exports "$dylib" 2>&1 | grep -E 'reset_caches|create_rpc_ctx' || true
      echo "nm -arch $arch -gU:"
      nm -arch "$arch" -gU "$dylib" 2>&1 | grep -E 'reset_caches|create_rpc_ctx' || true
      exit 1
    fi
    if ! macos_slice_exports_symbol "$dylib" "$arch" c4_create_rpc_ctx; then
      echo "Error: $dylib ($arch) is missing exported c4_create_rpc_ctx."
      exit 1
    fi
  done
}

build_linux() {
  if [[ "$host_os" != "Linux" ]]; then
    echo "Linux build requires a Linux host. Skipping Linux."
    return
  fi

  echo "Building Linux (x86_64)..."
  local build_dir="$BUILD_ROOT/linux"
  cmake -S "$ROOT_DIR" -B "$build_dir" \
    -DDART=ON \
    -DETH_ZKPROOF=ON \
    -DCMAKE_BUILD_TYPE=Release
  cmake --build "$build_dir" --target colibri_dart

  local src_lib="$build_dir/bindings/dart/libcolibri.so"
  if [[ ! -f "$src_lib" ]]; then
    src_lib="$DART_NATIVE_DIR/libcolibri.so"
  fi
  if [[ ! -f "$src_lib" ]]; then
    echo "Missing Linux output: $src_lib"
    exit 1
  fi
  local dest_dir="$DART_NATIVE_DIR/linux"
  mkdir -p "$dest_dir"
  cp "$src_lib" "$dest_dir/libcolibri.so"
  echo "Copied: $dest_dir/libcolibri.so"

  local plugin_lib="$FLUTTER_PLUGIN_DIR/linux/lib"
  if [[ -d "$FLUTTER_PLUGIN_DIR/linux" ]]; then
    mkdir -p "$plugin_lib"
    cp "$src_lib" "$plugin_lib/libcolibri.so"
    echo "Copied: $plugin_lib/libcolibri.so"
  fi
}

build_windows() {
  if [[ "$host_os" != "MINGW"* && "$host_os" != "MSYS"* && "$host_os" != "CYGWIN"* && "$host_os" != "Windows_NT" ]]; then
    echo "Windows build requires a Windows host. Skipping Windows."
    return
  fi

  echo "Building Windows DLL..."
  local build_dir="$BUILD_ROOT/windows"
  cmake -S "$ROOT_DIR" -B "$build_dir" -DDART=ON -DETH_ZKPROOF=ON -DCMAKE_BUILD_TYPE=Release
  cmake --build "$build_dir" --config Release --target colibri_dart

  local src_lib="$DART_NATIVE_DIR/colibri.dll"
  if [[ ! -f "$src_lib" ]]; then
    echo "Missing Windows output: $src_lib"
    exit 1
  fi
  local dest_dir="$DART_NATIVE_DIR/windows"
  mkdir -p "$dest_dir"
  cp "$src_lib" "$dest_dir/colibri.dll"
  echo "Copied: $dest_dir/colibri.dll"
}

if $want_android; then
  build_android
fi
if $want_ios; then
  build_ios
fi
if $want_macos; then
  build_macos
fi
if $want_linux; then
  build_linux
fi
if $want_windows; then
  build_windows
fi

echo "Done."
