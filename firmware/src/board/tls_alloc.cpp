#include "tls_alloc.h"

#include <esp_heap_caps.h>
#include <mbedtls/platform.h>

namespace board {

static void* tlsCalloc(size_t n, size_t size) {
  void* p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) p = heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);  // PSRAM full: fall back
  return p;
}

static void tlsFree(void* p) { heap_caps_free(p); }

void useExternalTlsMemory() { mbedtls_platform_set_calloc_free(tlsCalloc, tlsFree); }

}  // namespace board
