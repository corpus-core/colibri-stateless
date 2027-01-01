/*
 * Copyright 2025 corpus.core
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#ifndef SERVER_CACHE_H
#define SERVER_CACHE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mc_s mc_t;

/**
 * Completion callback for asynchronous memcached GET.
 *
 * @param data user context passed to `memcache_get`
 * @param value retrieved value (NULL if missing or error)
 * @param value_len length of `value` in bytes
 */
typedef void (*memcache_cb)(void* data, char* value, size_t value_len);

/**
 * Creates a libmemcached-backed client with a connection pool.
 *
 * The connections are opened in the background. One that fails or is lost later is reopened
 * once per second. The retry timer does not keep the loop alive by itself, so something else
 * (in the server: the HTTP listener) has to.
 *
 * @param pool_size number of connections in the pool
 * @param host memcached host name
 * @param port memcached port
 * @return client handle, or NULL on allocation/configuration failure
 */
mc_t* memcache_new(unsigned int pool_size, const char* host, int port);

/**
 * Frees a memcached client and clears `*client_p`.
 *
 * The memory is released when libuv has closed all connections, so the loop must run once more afterwards.
 *
 * @param client_p pointer to client pointer (set to NULL on success)
 */
void memcache_free(mc_t** client_p);

/**
 * Stops opening connections and cancels pending attempts, for good.
 *
 * Call it before running the loop until it is idle, so that an unreachable memcached does not
 * keep the loop busy. Established connections finish their current operation.
 *
 * @param client memcached client, may be NULL
 */
void memcache_stop_reconnect(mc_t* client);

/**
 * Asynchronously reads a key from memcached (invokes `cb` on the libuv loop thread).
 *
 * The return value decides who completes the operation:
 *
 * - `0`: the operation was accepted and `cb` reports its result exactly once. A miss and
 *   every later failure arrive as a NULL value. If no connection is free, the operation
 *   waits in a queue, which fails as a whole once no connection is left. `memcache_free` completes operations still in that queue, but drops
 *   those already waiting for a reply.
 * - non-zero: the operation was not accepted (invalid argument, full queue, memcached
 *   unreachable, or a failed allocation or write) and `cb` is never called. The caller must handle the failure itself.
 *
 * @param client memcached client
 * @param key key bytes
 * @param keylen length of `key`
 * @param data user context for `cb`
 * @param cb completion callback
 * @return `0` if the request was accepted and `cb` will run, non-zero if it was not and `cb` never runs
 */
int memcache_get(mc_t* client, char* key, size_t keylen, void* data, memcache_cb cb);

/**
 * Stores a value in memcached with a TTL.
 *
 * @param client memcached client
 * @param key key bytes
 * @param keylen length of `key`
 * @param value value bytes
 * @param value_len length of `value`
 * @param ttl expiration in seconds
 * @return `0` on success, non-zero error code otherwise
 */
int memcache_set(mc_t* client, char* key, size_t keylen, char* value, size_t value_len,
                 uint32_t ttl);

#ifdef __cplusplus
}
#endif

#endif /* SERVER_CACHE_H */
