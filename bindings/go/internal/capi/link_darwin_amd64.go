// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

package capi

// The header is written together with the library. If it is missing, run
// scripts/build_native.sh; released modules contain both files.

// #cgo LDFLAGS: ${SRCDIR}/libcolibri_darwin_amd64.a -lc++
// #include "libcolibri_darwin_amd64.h"
import "C"
