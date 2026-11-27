// M5e: put mbedTLS (TLS) allocations in PSRAM instead of internal RAM.
// The prebuilt framework pins them to internal RAM
// (CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC), which made each HTTPS request to the
// chat relay cost ~55 KB of the ~320 KB internal heap. The framework is built
// with MBEDTLS_PLATFORM_MEMORY, so the allocator can be swapped at runtime;
// this matches IDF's CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC. Call before Wi-Fi.
#pragma once

namespace board {
void useExternalTlsMemory();
}
