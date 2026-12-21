/*
 * Prometheus exposition of proof requests grouped by client version.
 */

#include "unity.h"

#ifdef HTTP_SERVER

#include "../../src/server/server.h"
#include "version.h"
#include <stdio.h>
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

static int count_packed_series(const char* text) {
  int         n = 0;
  const char* p = text;
  while ((p = strstr(p, "colibri_client_version_requests_total{version=\"v")) != NULL) {
    n++;
    p++;
  }
  return n;
}

void test_client_version_metrics_exposition(void) {
  buffer_t empty = {0};
  c4_metrics_write_client_version_metrics(&empty);
  TEST_ASSERT_NOT_NULL(empty.data.data);
  TEST_ASSERT_NOT_NULL(strstr((char*) empty.data.data, "# TYPE colibri_client_version_requests_total counter\n"));
  TEST_ASSERT_NULL(strstr((char*) empty.data.data, "colibri_client_version_requests_total{"));
  buffer_free(&empty);

  c4_metrics_add_client_version(c4_version_number(3, 1, 2));
  c4_metrics_add_client_version(c4_version_number(3, 1, 2));
  c4_metrics_add_client_version(c4_version_number(3, 0, 0));
  c4_metrics_add_client_version(0);
  // High byte set: must not be reported as v3.1.2.
  c4_metrics_add_client_version(0x01030102u);

  buffer_t data = {0};
  c4_metrics_write_client_version_metrics(&data);
  char* text = (char*) data.data.data;
  TEST_ASSERT_NOT_NULL(strstr(text, "colibri_client_version_requests_total{version=\"v0.0.0\"} 1\n"));
  TEST_ASSERT_NOT_NULL(strstr(text, "colibri_client_version_requests_total{version=\"v3.0.0\"} 1\n"));
  TEST_ASSERT_NOT_NULL(strstr(text, "colibri_client_version_requests_total{version=\"v3.1.2\"} 2\n"));
  TEST_ASSERT_NOT_NULL(strstr(text, "colibri_client_version_requests_total{version=\"invalid\"} 1\n"));
  TEST_ASSERT_NULL(strstr(text, "version=\"overflow\""));
  // Numeric series come out in packed-version order.
  char* v0 = strstr(text, "version=\"v0.0.0\"");
  char* v3 = strstr(text, "version=\"v3.0.0\"");
  char* v31 = strstr(text, "version=\"v3.1.2\"");
  TEST_ASSERT_TRUE(v0 && v3 && v31 && v0 < v3 && v3 < v31);
  buffer_free(&data);

  uint32_t extra = C4_METRICS_MAX_CLIENT_VERSIONS + 5;
  for (uint32_t i = 0; i < extra; i++)
    c4_metrics_add_client_version(c4_version_number(5, (uint8_t) (i & 0xffu), (uint8_t) (i >> 8)));

  buffer_t full = {0};
  c4_metrics_write_client_version_metrics(&full);
  text = (char*) full.data.data;
  TEST_ASSERT_NOT_NULL(strstr(text, "colibri_client_version_requests_total{version=\"v3.1.2\"} 2\n"));
  TEST_ASSERT_EQUAL_INT(C4_METRICS_MAX_CLIENT_VERSIONS, count_packed_series(text));
  // 3 slots were already taken (v0.0.0, v3.0.0, v3.1.2), so only the remainder of `extra` fits.
  uint64_t overflow = extra - (C4_METRICS_MAX_CLIENT_VERSIONS - 3);
  char     overflow_line[96];
  snprintf(overflow_line, sizeof(overflow_line), "colibri_client_version_requests_total{version=\"overflow\"} %llu\n",
           (unsigned long long) overflow);
  TEST_ASSERT_NOT_NULL(strstr(text, overflow_line));
  buffer_free(&full);

  // A version that already has a slot keeps counting after the table is full.
  c4_metrics_add_client_version(c4_version_number(3, 1, 2));
  buffer_t again = {0};
  c4_metrics_write_client_version_metrics(&again);
  TEST_ASSERT_NOT_NULL(strstr((char*) again.data.data, "colibri_client_version_requests_total{version=\"v3.1.2\"} 3\n"));
  buffer_free(&again);
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_client_version_metrics_exposition);
  return UNITY_END();
}

#else
#include <stdio.h>

int main(void) {
  fprintf(stderr, "test_client_version_metrics: Skipped (HTTP_SERVER not enabled)\n");
  return 0;
}
#endif
