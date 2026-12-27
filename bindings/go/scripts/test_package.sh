#!/usr/bin/env bash
# Copyright (c) 2025,2026 corpus.core GmbH
# SPDX-License-Identifier: MIT
#
# Uses a packaged module the way an application does: `go get` with the version tag into an empty
# module, build, run, and the same again with vendored dependencies.
#
# Usage:
#   bindings/go/scripts/test_package.sh <version> <package directory>

set -euo pipefail

VERSION="$1"
PACKAGE="$(cd "$2" && pwd)"
MODULE="$(awk '$1 == "module" { print $2 }' "$PACKAGE/go.mod")"
REPOSITORY="https://${MODULE%/v*}"

WORK="$(mktemp -d)"
cleanup() {
  chmod -R u+w "$WORK"
  rm -rf "$WORK"
}
trap cleanup EXIT

# A local repository with the tag takes the place of the one on GitHub.
cp -R "$PACKAGE" "$WORK/repository"
export GIT_CONFIG_GLOBAL="$WORK/gitconfig" GIT_CONFIG_NOSYSTEM=1
git config --global user.name test
git config --global user.email test@example.com
git config --global url."file://$WORK/repository".insteadOf "$REPOSITORY"
git -C "$WORK/repository" init -q
git -C "$WORK/repository" add -A
git -C "$WORK/repository" commit -qm "v$VERSION"
git -C "$WORK/repository" tag "v$VERSION"

# Own caches, so neither an earlier download nor an earlier build is used.
export GOPROXY=direct GOSUMDB=off GOFLAGS=-modcacherw GOWORK=off
export GOMODCACHE="$WORK/modcache" GOCACHE="$WORK/cache"

mkdir "$WORK/app"
cd "$WORK/app"
cat >main.go <<EOF
package main

import (
	"context"
	"fmt"
	"log"

	colibri "$MODULE"
)

func main() {
	if err := colibri.RegisterStorage(&colibri.MemoryStorage{}); err != nil {
		log.Fatal(err)
	}
	client, err := colibri.New(colibri.Mainnet, colibri.WithSkipForkSchedule(true))
	if err != nil {
		log.Fatal(err)
	}
	chain, err := client.RPC(context.Background(), "eth_chainId")
	if err != nil {
		log.Fatal(err)
	}
	fmt.Println(colibri.Version(), string(chain))
}
EOF
go mod init example.com/app 2>/dev/null
go get "$MODULE@v$VERSION"

check() {
  local output
  output="$(go run "$@" .)"
  echo "go run $*: $output"
  # bash 3.2 of macOS does not stop at a failed [[ ]], so every check needs an exit.
  if [[ "$output" != *' "0x1"' ]]; then
    echo "unexpected result" >&2
    exit 1
  fi
  # Only libraries built from a tag have the version of the package.
  if [[ -n "${CHECK_VERSION:-}" && "$output" != "$VERSION \"0x1\"" ]]; then
    echo "the library does not have the version $VERSION" >&2
    exit 1
  fi
}
check
go mod vendor
check -mod=vendor
echo "The package works."
