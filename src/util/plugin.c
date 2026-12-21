/*
 * Copyright (c) 2025,2026 corpus.core GmbH
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of
 * this software and associated documentation files (the "Software"), to deal in
 * the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
 * the Software, and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
 * FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * SPDX-License-Identifier: MIT
 */

#include "plugin.h"
#include "bytes.h"
#include "common.h"
#include "logger.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_SYNC_STATES_DEFAULT 3

storage_plugin_t storage_conf = {0};

static c4_parallel_for_fn g_parallel_for = NULL;

#ifdef MEMORY_STORAGE
typedef struct mem_entry {
  char*             key;
  bytes_t           value;
  struct mem_entry* next;
} mem_entry_t;

static mem_entry_t* mem_head = NULL;

static mem_entry_t* memory_find(const char* key) {
  for (mem_entry_t* e = mem_head; e; e = e->next)
    if (strcmp(e->key, key) == 0)
      return e;
  return NULL;
}

static bool memory_get(char* key, buffer_t* data) {
  mem_entry_t* e = memory_find(key);
  if (!e) return false;
  buffer_append(data, e->value);
  return true;
}

static void memory_set(char* key, bytes_t value) {
  mem_entry_t* e = memory_find(key);
  if (e) {
    safe_free(e->value.data);
    e->value = bytes_dup(value);
    return;
  }
  e        = safe_malloc(sizeof(mem_entry_t));
  e->key   = strdup(key);
  e->value = bytes_dup(value);
  e->next  = mem_head;
  mem_head = e;
}

static void memory_delete(char* key) {
  mem_entry_t** p = &mem_head;
  while (*p) {
    if (strcmp((*p)->key, key) == 0) {
      mem_entry_t* e = *p;
      *p             = e->next;
      safe_free(e->key);
      safe_free(e->value.data);
      safe_free(e);
      return;
    }
    p = &(*p)->next;
  }
}
#endif

bool c4_storage_name_is_safe(const char* name) {
  if (!name || !*name) return false;
  for (const char* p = name; *p; p++) {
    if (*p == '/' || *p == '\\') return false;
  }
  // "." / ".." are directory references even without a separator
  if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')))
    return false;
  return true;
}

#ifdef FILE_STORAGE
char* state_data_dir = NULL;

static char* combine_filename(char* name) {
  if (!c4_storage_name_is_safe(name)) return NULL;
  if (state_data_dir == NULL)
    state_data_dir = getenv("C4_STATES_DIR");
  if (state_data_dir == NULL)
    state_data_dir = ".";
  if (strcmp(state_data_dir, "."))
    return bprintf(NULL, "%s/%s", state_data_dir, name);
  else
    return strdup(name);
}

static bool file_get(char* filename, buffer_t* data) {
  unsigned char buffer[1024];
  size_t        bytesRead;
  char*         full_path = combine_filename(filename);
  if (full_path == NULL) return false;

  FILE* file = strcmp(filename, "-") ? fopen(full_path, "rb") : stdin;
  safe_free(full_path);
  if (file == NULL) return false;

  while ((bytesRead = fread(buffer, 1, 1024, file)) == sizeof(buffer))
    buffer_append(data, bytes(buffer, bytesRead));

  if (bytesRead > 0) buffer_append(data, bytes(buffer, bytesRead));

#ifndef __clang_analyzer__
  if (file != stdin)
#endif
    fclose(file);

  return true;
}

static void file_set(char* key, bytes_t value) {
  char* full_path = combine_filename(key);
  if (!full_path) return;
  char* tmp_path = bprintf(NULL, "%s.tmp", full_path);
  FILE* file     = fopen(tmp_path, "wb");
  if (!file) {
    safe_free(full_path);
    safe_free(tmp_path);
    return;
  }
  fwrite(value.data, 1, value.len, file);
  fclose(file);
  rename(tmp_path, full_path);
  safe_free(tmp_path);
  safe_free(full_path);
}
static void file_delete(char* filename) {
  char* full_path = combine_filename(filename);
  if (full_path == NULL) return;
  remove(full_path);
  safe_free(full_path);
}

void c4_get_file_storage_plugin(storage_plugin_t* plugin) {
  plugin->get             = file_get;
  plugin->set             = file_set;
  plugin->del             = file_delete;
  plugin->max_sync_states = MAX_SYNC_STATES_DEFAULT;
}

#endif

void c4_get_storage_config(storage_plugin_t* plugin) {
  if (!storage_conf.max_sync_states) storage_conf.max_sync_states = MAX_SYNC_STATES_DEFAULT;
  if (!storage_conf.get) {
#ifdef MEMORY_STORAGE
    storage_conf.get = memory_get;
    storage_conf.set = memory_set;
    storage_conf.del = memory_delete;
#elif defined(FILE_STORAGE)
    storage_conf.get = file_get;
    storage_conf.set = file_set;
    storage_conf.del = file_delete;
#endif
  }
  *plugin = storage_conf;
}

void c4_set_storage_config(storage_plugin_t* plugin) {
  storage_conf = *plugin;
  if (!storage_conf.max_sync_states) storage_conf.max_sync_states = MAX_SYNC_STATES_DEFAULT;
}

void c4_set_parallel_for(c4_parallel_for_fn fn) {
  g_parallel_for = fn;
}

c4_parallel_for_fn c4_get_parallel_for(void) {
  return g_parallel_for;
}

// The host may set the fixed time while contexts run on other threads, so it is
// accessed atomically: with MSVC's interlocked intrinsics, or with the compiler's
// atomics where 64-bit ones are lock-free (every target the bindings build for).
// The project doesn't depend on stdatomic.h (older MSVC). Targets without
// lock-free 64-bit atomics (bare-metal Cortex-M) run single-threaded.
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
static volatile __int64 g_fixed_time = 0;
#define FIXED_TIME_STORE(v) _InterlockedExchange64(&g_fixed_time, (__int64) (v))
#define FIXED_TIME_LOAD()   ((uint64_t) _InterlockedCompareExchange64(&g_fixed_time, 0, 0))
#elif defined(__GCC_ATOMIC_LLONG_LOCK_FREE) && __GCC_ATOMIC_LLONG_LOCK_FREE == 2
static uint64_t g_fixed_time = 0;
#define FIXED_TIME_STORE(v) __atomic_store_n(&g_fixed_time, (uint64_t) (v), __ATOMIC_RELAXED)
#define FIXED_TIME_LOAD()   __atomic_load_n(&g_fixed_time, __ATOMIC_RELAXED)
#else
static volatile uint64_t g_fixed_time = 0;
#define FIXED_TIME_STORE(v) (g_fixed_time = (uint64_t) (v))
#define FIXED_TIME_LOAD()   ((uint64_t) g_fixed_time)
#endif

void c4_set_fixed_time(uint64_t unix_seconds) {
  // Meant for tests and replays: in production a fixed time disables the freshness checks.
  if (unix_seconds) log_warn("the verifier's clock is fixed at %l (c4_set_fixed_time): use it for tests and replays only", unix_seconds);
  FIXED_TIME_STORE(unix_seconds);
}

// The host's clock (`c4_set_clock`). Set once before contexts run, so it is not atomic.
static c4_clock_fn g_clock           = NULL;
static void*       g_clock_user_data = NULL;

void c4_set_clock(c4_clock_fn clock, void* user_data) {
  g_clock           = clock;
  g_clock_user_data = user_data;
}

uint64_t c4_now_ms(void) {
  uint64_t fixed = FIXED_TIME_LOAD();
  if (fixed) return fixed * 1000ull;
  if (g_clock) return g_clock(g_clock_user_data);
  return current_unix_ms();
}

uint64_t c4_now_unix_s(void) {
  return c4_now_ms() / 1000ull;
}

static void batch_poster_key(chain_id_t chain_id, char out[100]) {
  // `sbprintf` takes the array size with `sizeof`. A parameter declared as
  // `char[100]` is a pointer, so the formatting has to land in a local array.
  char tmp[100] = {0};
  sbprintf(tmp, "batch_poster_%l", (uint64_t) chain_id);
  memcpy(out, tmp, sizeof(tmp));
}

bool c4_get_cached_batch_poster(chain_id_t chain_id, uint8_t address[20], uint64_t* timestamp, uint64_t* block_number) {
  if (!address || !timestamp || !block_number) return false;
  storage_plugin_t storage = {0};
  c4_get_storage_config(&storage);
  char     name[100] = {0};
  buffer_t buf       = {0};
  batch_poster_key(chain_id, name);
  if (!storage.get || !storage.get(name, &buf) || buf.data.len != 36) {
    if (buf.data.data) safe_free(buf.data.data);
    return false;
  }
  memcpy(address, buf.data.data, 20);
  *timestamp    = bytes_as_be(bytes(buf.data.data + 20, 8));
  *block_number = bytes_as_be(bytes(buf.data.data + 28, 8));
  safe_free(buf.data.data);
  return true;
}

void c4_set_cached_batch_poster(chain_id_t chain_id, const uint8_t address[20], uint64_t timestamp, uint64_t block_number) {
  if (!address) return;
  storage_plugin_t storage = {0};
  c4_get_storage_config(&storage);
  if (!storage.set) return;
  uint8_t record[36] = {0};
  char    name[100]  = {0};
  memcpy(record, address, 20);
  uint64_to_be(record + 20, timestamp);
  uint64_to_be(record + 28, block_number);
  batch_poster_key(chain_id, name);
  storage.set(name, bytes(record, 36));
}

bytes_t c4_get_client_state(chain_id_t chain_id) {
  storage_plugin_t storage = {0};
  c4_get_storage_config(&storage);
  char name[100] = {0};
  sbprintf(name, "states_%l", (uint64_t) chain_id);
  buffer_t state_buf = {0};
  if (storage.get && storage.get(name, &state_buf) && state_buf.data.data && state_buf.data.len)
    return state_buf.data;
  return NULL_BYTES;
}
