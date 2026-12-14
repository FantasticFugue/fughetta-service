module;
#include <zip.h>
export module libzip;

export using ::zip_error_t;
export using ::zip_file_t;
export using ::zip_int64_t;
export using ::zip_source_t;
export using ::zip_stat_t;
export using ::zip_t;
export using ::zip_discard;
export using ::zip_error_fini;
export using ::zip_error_init;
export using ::zip_error_strerror;
export using ::zip_fclose;
export using ::zip_fopen_index;
export using ::zip_fread;
export using ::zip_get_num_entries;
export using ::zip_open_from_source;
export using ::zip_source_buffer_create;
export using ::zip_source_free;
export using ::zip_stat_index;
export using ::zip_stat_init;

export namespace libzip {
inline constexpr int rdonly = ZIP_RDONLY;
inline constexpr zip_flags_t fl_enc_raw = ZIP_FL_ENC_RAW;
inline constexpr zip_uint64_t stat_name = ZIP_STAT_NAME;
inline constexpr zip_uint64_t stat_size = ZIP_STAT_SIZE;
inline constexpr zip_uint64_t stat_comp_method = ZIP_STAT_COMP_METHOD;
inline constexpr zip_uint64_t stat_encryption_method = ZIP_STAT_ENCRYPTION_METHOD;
inline constexpr zip_uint16_t em_none = ZIP_EM_NONE;
inline constexpr zip_int32_t cm_store = ZIP_CM_STORE;
inline constexpr zip_int32_t cm_deflate = ZIP_CM_DEFLATE;
}
