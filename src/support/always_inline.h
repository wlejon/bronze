#pragma once

#if defined(_MSC_VER)
#define BRONZE_ALWAYS_INLINE __forceinline
#else
#define BRONZE_ALWAYS_INLINE inline __attribute__((always_inline))
#endif
