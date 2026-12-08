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

#ifndef C4_LOGGER_H
#define C4_LOGGER_H

#include <stddef.h>

#include "state.h"

#define RED(txt)            "\x1b[31m" txt "\x1b[0m"
#define GREEN(txt)          "\x1b[32m" txt "\x1b[0m"
#define YELLOW(txt)         "\x1b[33m" txt "\x1b[0m"
#define BLUE(txt)           "\x1b[34m" txt "\x1b[0m"
#define MAGENTA(txt)        "\x1b[35m" txt "\x1b[0m"
#define CYAN(txt)           "\x1b[36m" txt "\x1b[0m"
#define GRAY(txt)           "\x1b[90m" txt "\x1b[0m"
#define BOLD(txt)           "\x1b[1m" txt "\x1b[0m"
#define UNDERLINE(txt)      "\x1b[4m" txt "\x1b[0m"
#define BRIGHT_RED(txt)     "\x1b[91m" txt "\x1b[0m"
#define BRIGHT_GREEN(txt)   "\x1b[92m" txt "\x1b[0m"
#define BRIGHT_YELLOW(txt)  "\x1b[93m" txt "\x1b[0m"
#define BRIGHT_BLUE(txt)    "\x1b[94m" txt "\x1b[0m"
#define BRIGHT_MAGENTA(txt) "\x1b[95m" txt "\x1b[0m"
#define BRIGHT_CYAN(txt)    "\x1b[96m" txt "\x1b[0m"

#ifdef __cplusplus
extern "C" {
#endif

#include "bytes.h"
typedef enum {
  LOG_SILENT     = 0,
  LOG_ERROR      = 1,
  LOG_INFO       = 2,
  LOG_WARN       = 3,
  LOG_DEBUG      = 4,
  LOG_DEBUG_FULL = 5
} log_level_t;

void        c4_set_log_level(log_level_t level);
log_level_t c4_get_log_level();

/**
 * Function pointer type used to provide a stack size at runtime.
 *
 * The function must return the current stack size in bytes.
 */
typedef size_t (*c4_stacksize_fn_t)(void);

/**
 * Sets the function used by the logger to query the current stack size.
 *
 * When set (non-NULL), `log_debug()` will include the stack size in its output.
 *
 * @param fn Function returning stack size in bytes, or NULL to disable stack size logging.
 */
void c4_set_stacksize_fn(c4_stacksize_fn_t fn);

/**
 * Returns the currently configured stack size function (or NULL if not set).
 *
 * @return The currently configured function pointer or NULL.
 */
c4_stacksize_fn_t c4_get_stacksize_fn(void);

#define _log_with_line(prefix, fmt, ...)                    \
  {                                                         \
    buffer_t log_buf = {0};                                 \
    bprintf(&log_buf, "%s\033[0m" GRAY(" %s:%d "),          \
            prefix, __func__, __LINE__);                    \
    bprintf(&log_buf, fmt, ##__VA_ARGS__);                  \
    buffer_add_chars(&log_buf, "\n");                       \
    fwrite(log_buf.data.data, 1, log_buf.data.len, stderr); \
    buffer_free(&log_buf);                                  \
  }

#define _log_with_line_stack(prefix, stack_size, fmt, ...)         \
  {                                                                \
    buffer_t log_buf = {0};                                        \
    bprintf(&log_buf, "%s\033[0m" GRAY(" %s:%d "),                 \
            prefix, __func__, __LINE__);                           \
    bprintf(&log_buf, GRAY("stack=%l "), (uint64_t) (stack_size)); \
    bprintf(&log_buf, fmt, ##__VA_ARGS__);                         \
    buffer_add_chars(&log_buf, "\n");                              \
    fwrite(log_buf.data.data, 1, log_buf.data.len, stderr);        \
    buffer_free(&log_buf);                                         \
  }
#define _log(prefix, fmt, ...)                              \
  {                                                         \
    buffer_t log_buf = {0};                                 \
    bprintf(&log_buf, "%s\033[0m ", prefix);                \
    bprintf(&log_buf, fmt, ##__VA_ARGS__);                  \
    buffer_add_chars(&log_buf, "\n");                       \
    fwrite(log_buf.data.data, 1, log_buf.data.len, stderr); \
    buffer_free(&log_buf);                                  \
  }
#define log_error(fmt, ...)                                                          \
  do {                                                                               \
    if (c4_get_log_level() >= 1) _log_with_line("\033[31mERROR", fmt, ##__VA_ARGS__) \
  } while (0)
#define log_info(fmt, ...)                                                 \
  do {                                                                     \
    if (c4_get_log_level() >= 2) _log("\033[90mINFO ", fmt, ##__VA_ARGS__) \
  } while (0)
#define log_warn(fmt, ...)                                                 \
  do {                                                                     \
    if (c4_get_log_level() >= 3) _log("\033[33mWARN ", fmt, ##__VA_ARGS__) \
  } while (0)
#define log_debug(fmt, ...)                                                                                                                \
  do {                                                                                                                                     \
    if (c4_get_log_level() >= 4) {                                                                                                         \
      c4_stacksize_fn_t _c4_stack_fn = c4_get_stacksize_fn();                                                                              \
      if (_c4_stack_fn)                                                                                                                    \
        _log_with_line_stack("\033[33mDEBUG", _c4_stack_fn(), fmt, ##__VA_ARGS__) else _log_with_line("\033[33mDEBUG", fmt, ##__VA_ARGS__) \
    }                                                                                                                                      \
  } while (0)
#define log_debug_full(fmt, ...)                                                     \
  do {                                                                               \
    if (c4_get_log_level() >= 5) _log_with_line("\033[33mDEBUG", fmt, ##__VA_ARGS__) \
  } while (0)
/**
 * Formats a one-line, colorized description of a request for log output.
 *
 * **Not thread-safe.** The returned pointer references a function-local
 * `static` scratch buffer that is overwritten on every call and shared
 * across threads. The result is only valid until the next call from any
 * thread.
 *
 * Only call this from the libuv default event loop (main thread). If the
 * server ever starts logging request info from worker threads, this must
 * be switched to a caller-provided or thread-local buffer first.
 *
 * @param type    request type (used to label `(beacon)` / `(rpc)` or omit for `C4_DATA_TYPE_INTERN`)
 * @param path    optional URL/path to include
 * @param payload optional JSON-RPC payload; `method`, `params` and `c4` are extracted when present
 * @return pointer to the shared static buffer with the formatted description
 */
char* c4_req_info(data_request_type_t type, char* path, bytes_t payload);

/**
 * Shorter, non-colorized variant of `c4_req_info()` for compact log lines.
 *
 * Same thread-safety constraints as `c4_req_info()`: returns a pointer
 * into a function-local `static` scratch buffer, overwritten on the next
 * call. Main thread / libuv default event loop only.
 *
 * @param type    request type (used to label `(beacon)` / `(rpc)` or omit for `C4_DATA_TYPE_INTERN`)
 * @param path    optional URL/path to include
 * @param payload optional JSON-RPC payload; `method` is extracted when present
 * @return pointer to the shared static buffer with the formatted description
 */
char* c4_req_info_short(data_request_type_t type, char* path, bytes_t payload);

#ifdef __cplusplus
}
#endif

#endif