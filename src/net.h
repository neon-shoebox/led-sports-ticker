// HTTPS downloads for the shared fetching code.
#pragma once
#include "../../core/espn.h"
#include "version.h"
#include <Arduino.h>
#ifdef TEST_TLS
#include TEST_TLS
#endif
#include <esp_crt_bundle.h>
#include <esp_http_client.h>

struct Web : Source {
  esp_http_client_handle_t h = nullptr; char *b; int n = 0, i = 0, status = 0; bool up = false, fail, broken = false; uint32_t reads = 0;
  static const int CHUNK = 4096;
  Web(const std::string &url, bool failOnError) : fail(failOnError) {
    b = static_cast<char *>(malloc(CHUNK)); esp_http_client_config_t c = {};
    c.url = url.c_str(); c.timeout_ms = 15000; c.buffer_size = 4096; c.buffer_size_tx = 1024; 
#ifdef TEST_TLS
    c.cert_pem = TEST_CA;
#else
    c.crt_bundle_attach = esp_crt_bundle_attach;
#endif
   
    c.user_agent = "Mozilla/5.0 (compatible; SportsTicker/" VERSION ")"; h = esp_http_client_init(&c);
    for (int hop = 0; h && hop < 6; hop++) {
      if (esp_http_client_open(h, 0) != ESP_OK || esp_http_client_fetch_headers(h) < 0) break;
      status = esp_http_client_get_status_code(h);
      if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) { int skipped; esp_http_client_flush_response(h, &skipped); if (esp_http_client_set_redirection(h) != ESP_OK) break; esp_http_client_close(h); continue; }
      up = true; break;
    }
  }
  ~Web() { if (h) { esp_http_client_close(h); esp_http_client_cleanup(h); } free(b); }
  Web(const Web &) = delete; Web &operator=(const Web &) = delete;
  int read() override {
    if (i >= n) {
      if (!up || !b) return -1;
      n = esp_http_client_read(h, b, CHUNK); i = 0; if (n <= 0) { broken |= n < 0 || !esp_http_client_is_complete_data_received(h); n = 0; up = false; return -1; }
      if (++reads % 8 == 0) vTaskDelay(1);   // let the idle task run during long downloads
    }
    return uint8_t(b[i++]);
  }
  bool close() { bool was = up || status; while (read() >= 0) {} return was && status && !broken && (!fail || status == 200); }
};
