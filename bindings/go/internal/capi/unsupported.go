// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

//go:build !cgo || !((darwin || linux) && (amd64 || arm64))

package capi

// This identifier does not exist, so the build stops with a readable message.
var _ = colibri_needs_CGO_ENABLED_1_and_linux_or_darwin_on_amd64_or_arm64
