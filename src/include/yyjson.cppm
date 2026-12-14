module;
#include <yyjson.h>
export module yyjson;

export using ::yyjson_alc;
export using ::yyjson_arr_iter;
export using ::yyjson_doc;
export using ::yyjson_obj_iter;
export using ::yyjson_read_err;
export using ::yyjson_type;
export using ::yyjson_val;
export using ::yyjson_arr_iter_init;
export using ::yyjson_arr_iter_next;
export using ::yyjson_arr_size;
export using ::yyjson_doc_free;
export using ::yyjson_doc_get_root;
export using ::yyjson_get_bool;
export using ::yyjson_get_len;
export using ::yyjson_get_num;
export using ::yyjson_get_real;
export using ::yyjson_get_sint;
export using ::yyjson_get_str;
export using ::yyjson_get_type;
export using ::yyjson_get_uint;
export using ::yyjson_is_arr;
export using ::yyjson_is_bool;
export using ::yyjson_is_null;
export using ::yyjson_is_num;
export using ::yyjson_is_obj;
export using ::yyjson_is_real;
export using ::yyjson_is_sint;
export using ::yyjson_is_str;
export using ::yyjson_is_uint;
export using ::yyjson_obj_getn;
export using ::yyjson_read_file;
export using ::yyjson_obj_get;
export using ::yyjson_obj_iter_get_val;
export using ::yyjson_obj_iter_init;
export using ::yyjson_obj_iter_next;
export using ::yyjson_read_opts;
export using ::yyjson_set_real;
export using ::yyjson_write_number;

namespace yyjson::detail {
consteval auto insitu_flag() -> yyjson_read_flag { return YYJSON_READ_INSITU; }
consteval auto bignum_flag() -> yyjson_read_flag { return YYJSON_READ_BIGNUM_AS_RAW; }
}

export namespace yyjson {
inline constexpr yyjson_read_flag read_bignum_as_raw = detail::bignum_flag();
inline constexpr yyjson_read_flag read_insitu = detail::insitu_flag();
inline constexpr auto padding = YYJSON_PADDING_SIZE;
inline constexpr yyjson_type type_null = YYJSON_TYPE_NULL;
inline constexpr yyjson_type type_bool = YYJSON_TYPE_BOOL;
inline constexpr yyjson_type type_num = YYJSON_TYPE_NUM;
inline constexpr yyjson_type type_str = YYJSON_TYPE_STR;
inline constexpr yyjson_type type_raw = YYJSON_TYPE_RAW;
inline constexpr yyjson_type type_arr = YYJSON_TYPE_ARR;
inline constexpr yyjson_type type_obj = YYJSON_TYPE_OBJ;
}
