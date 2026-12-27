// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

package colibri

import (
	"cmp"
	"encoding/json"
	"errors"
	"net/url"
	"regexp"
	"slices"
	"strings"
	"unicode"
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

// redactor removes the API keys of the configured servers from texts, which can be response bodies,
// errors of the HTTP client or of the core. A text of one server can contain the key of another
// one: in proxy mode, the prover gets the URLs of the RPC nodes.
type redactor struct {
	servers []string       // the URLs of the servers, the longest first
	secrets *regexp.Regexp // matches all API keys, or nil if there are none
}

func newRedactor(servers []string) *redactor {
	r := &redactor{}
	var hosts, secrets []string
	add := func(value string, minLength int) {
		// The text may contain the value as it is in the URL, decoded or encoded again.
		for _, unescape := range []func(string) (string, error){url.PathUnescape, url.QueryUnescape} {
			decoded, err := unescape(value)
			if err != nil {
				decoded = value
			}
			for _, form := range []string{value, decoded, url.QueryEscape(decoded), url.PathEscape(decoded)} {
				if len(form) >= minLength {
					secrets = append(secrets, form)
				}
			}
		}
	}
	for _, server := range servers {
		u, err := url.Parse(server)
		if err != nil {
			continue // New rejects such a URL
		}
		r.servers = append(r.servers, strings.TrimRight(server, "/"))
		hosts = append(hosts, strings.ToLower(u.Host))
		if u.User != nil {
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
	}
	// The hosts stay readable, so a value that is part of one is no secret.
	secrets = slices.DeleteFunc(secrets, func(secret string) bool {
		return slices.ContainsFunc(hosts, func(host string) bool {
			return strings.Contains(host, strings.ToLower(secret))
		})
	})
	// Longer values first, because one can contain another.
	longestFirst := func(a, b string) int { return cmp.Or(len(b)-len(a), strings.Compare(a, b)) }
	slices.SortFunc(r.servers, longestFirst)
	slices.SortFunc(secrets, longestFirst)
	if secrets = slices.Compact(secrets); len(secrets) > 0 {
		for i, secret := range secrets {
			secrets[i] = regexp.QuoteMeta(secret)
		}
		// Ignoring the case also covers percent escapes in the other spelling, %2F and %2f.
		r.secrets = regexp.MustCompile("(?i)" + strings.Join(secrets, "|"))
	}
	return r
}

// clean returns text without API keys and control characters. The core writes such texts to its
// log, where a server could otherwise fake log lines.
func (r *redactor) clean(text string) string {
	for _, server := range r.servers {
		text = strings.ReplaceAll(text, server, endpoint(server))
	}
	if r.secrets != nil {
		text = r.secrets.ReplaceAllLiteralString(text, "***")
	}
	return strings.Map(func(c rune) rune {
		if unicode.IsControl(c) {
			return ' '
		}
		return c
	}, text)
}

// cleanErrorResponse cleans a JSON response which is an error or no JSON at all, because the core
// copies parts of it to its error message and its log. Data is returned as it is.
func (r *redactor) cleanErrorResponse(body []byte) []byte {
	var response struct {
		Error json.RawMessage `json:"error"`
	}
	err := json.Unmarshal(body, &response)
	var syntaxErr *json.SyntaxError
	isError := len(response.Error) > 0 && string(response.Error) != "null"
	if !isError && !errors.As(err, &syntaxErr) {
		return body
	}
	return []byte(r.clean(string(body)))
}
