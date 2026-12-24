#ifndef MBEDTLS_3DS_CONFIG_H
#define MBEDTLS_3DS_CONFIG_H

/* Nintendo 3DS (devkitARM / libctru / socInit) safe overrides:
 * - We provide our own poll()-based TCP BIO in gemini_client.cpp, so disable POSIX NET_C & TIMING_C.
 * - Use 3DS hardware RNG (PS_GenerateRandomBytes + svcGetSystemTick fallback) via ENTROPY_HARDWARE_ALT.
 * - Disable HAVE_TIME_DATE so an unset 3DS RTC clock never breaks TLS CA chain verification. */
#undef  MBEDTLS_NET_C
#undef  MBEDTLS_TIMING_C
#undef  MBEDTLS_HAVE_TIME_DATE
#undef  MBEDTLS_ENTROPY_NV_SEED
#undef  MBEDTLS_SELF_TEST

#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT

#endif /* MBEDTLS_3DS_CONFIG_H */
