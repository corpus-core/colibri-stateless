// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

package colibri

// SetUncheckedWitnessKeys sets keys which New would refuse.
func SetUncheckedWitnessKeys(c *Client, keys string) { c.config.witnessKeys = keys }
