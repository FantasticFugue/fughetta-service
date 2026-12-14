module;
#include <zstd.h>
export module zstd;

export using ::ZSTD_CCtx;
export using ::ZSTD_DCtx;
export using ::ZSTD_compressBound;
export using ::ZSTD_compressCCtx;
export using ::ZSTD_createCCtx;
export using ::ZSTD_createDCtx;
export using ::ZSTD_decompressDCtx;
export using ::ZSTD_freeCCtx;
export using ::ZSTD_freeDCtx;
export using ::ZSTD_getErrorName;
export using ::ZSTD_isError;
