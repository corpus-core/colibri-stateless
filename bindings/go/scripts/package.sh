#!/usr/bin/env bash
# Copyright (c) 2025,2026 corpus.core GmbH
# SPDX-License-Identifier: MIT
#
# Assembles the content of the release repository corpus-core/colibri-stateless-go from
# bindings/go. The static libraries must be in internal/capi already.
#
# Usage:
#   bindings/go/scripts/package.sh <version> <output directory> [platform...]
#
#   version    release version without "v", for example 3.2.5
#   platform   <os>_<arch> which must be included (default: all released platforms)

set -euo pipefail

if [ $# -lt 2 ]; then
  sed -n '5,13p' "$0" >&2
  exit 2
fi
VERSION="$1"
OUT="$2"
shift 2
PLATFORMS=("$@")
[ $# -gt 0 ] || PLATFORMS=(darwin_amd64 darwin_arm64 linux_amd64 linux_arm64)

GO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ROOT="$(cd "$GO_DIR/../.." && pwd)"

if ! [[ "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  echo "error: '$VERSION' is not a release version" >&2
  exit 1
fi
# Go only accepts a tag vN.x.y if the module path ends with /vN.
MODULE="$(awk '$1 == "module" { print $2 }' "$GO_DIR/go.mod")"
if [ "${MODULE##*/}" != "v${VERSION%%.*}" ]; then
  echo "error: version $VERSION needs a module path ending with /v${VERSION%%.*}, but it is $MODULE" >&2
  echo "Change it in go.mod, in all imports and in the documentation." >&2
  exit 1
fi

if [ -e "$OUT" ] && [ -n "$(ls -A "$OUT")" ]; then
  echo "error: $OUT is not empty" >&2
  exit 1
fi
mkdir -p "$OUT/internal/capi"

# Everything is listed on purpose, so build output or test data can not get into a release.
cp "$ROOT/LICENSE" "$GO_DIR/README.md" "$GO_DIR/go.mod" "$OUT/"
for file in "$GO_DIR"/*.go; do
  case "$file" in
    */example_test.go) cp "$file" "$OUT/" ;; # shown in the documentation
    *_test.go) ;;
    *) cp "$file" "$OUT/" ;;
  esac
done
CAPI="$GO_DIR/internal/capi"
cp "$CAPI"/*.go "$CAPI/c4go.h" "$OUT/internal/capi/"
cp "$CAPI/THIRD_PARTY_LICENSES" "$OUT/"
for platform in "${PLATFORMS[@]}"; do
  library="$CAPI/libcolibri_$platform"
  if command -v sha256sum >/dev/null; then
    sum="$(sha256sum "$library.a" | cut -d' ' -f1)"
  else
    sum="$(shasum -a 256 "$library.a" | cut -d' ' -f1)"
  fi
  if ! grep -q "\"$sum\"" "$library.h"; then
    echo "error: $library.h does not belong to $library.a" >&2
    exit 1
  fi
  cp "$library.a" "$library.h" "$OUT/internal/capi/"
done
echo "Packaged $MODULE v$VERSION for ${PLATFORMS[*]} in $OUT"
