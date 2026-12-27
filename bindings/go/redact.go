// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

package colibri

import (
	"net/url"
	"regexp"
	"slices"
	"strings"
)

// Shorter parts of a URL, such as "v2" or "mainnet", are not treated as API keys.
const (
	minPathSecret = 10
	minSecret     = 8
)

// endpoint returns scheme and host of a server. Providers put API keys into the other parts.
func endpoint(server string) string {
	u, err := url.Parse(server)
	if err != nil || u.Host == "" {
		return "<invalid URL>"
	}
	return u.Scheme + "://" + u.Host
}

// redact removes the URL of the server and the API keys it contains from text, which may be a
// response body or an error of the HTTP client.
func redact(text, server string) string {
	u, err := url.Parse(server)
	if err != nil {
		return "<redacted>"
	}
	var secrets []string
	add := func(value string, minLength int) {
		// The text may contain the value as it is in the URL, decoded or encoded again.
		for _, unescape := range []func(string) (string, error){url.PathUnescape, url.QueryUnescape} {
			decoded, err := unescape(value)
			if err != nil {
				decoded = value
			}
			for _, form := range []string{value, decoded, url.QueryEscape(decoded), url.PathEscape(decoded)} {
				// The host stays readable, so a value that is part of it is no secret.
				if len(form) >= minLength && !strings.Contains(strings.ToLower(u.Host), strings.ToLower(form)) {
					secrets = append(secrets, form)
				}
			}
		}
	}
	if u.User != nil {
		// The raw user info is the part of the URL between scheme and the last @ of the host.
		password, _ := u.User.Password()
		add(u.User.Username(), minSecret)
		add(password, minSecret)
		add(u.User.String(), minSecret)
	}
	for _, segment := range strings.Split(u.EscapedPath(), "/") {
		add(segment, minPathSecret)
	}
	for _, pair := range strings.Split(u.RawQuery, "&") {
		_, value, found := strings.Cut(pair, "=")
		if !found {
			value = pair
		}
		add(value, minSecret)
	}
	add(u.EscapedFragment(), minPathSecret)

	// Longer values first, because one can contain another.
	slices.SortFunc(secrets, func(a, b string) int { return len(b) - len(a) })
	text = strings.ReplaceAll(text, strings.TrimRight(server, "/"), endpoint(server))
	for _, secret := range slices.Compact(secrets) {
		// Ignoring the case also covers percent escapes in the other spelling, %2F and %2f.
		text = regexp.MustCompile("(?i)"+regexp.QuoteMeta(secret)).ReplaceAllLiteralString(text, "***")
	}
	return text
}
