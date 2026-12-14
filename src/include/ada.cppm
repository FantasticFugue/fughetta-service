module;
#include <ada.h>
export module ada;

export namespace ada {
using ada::parse;
using ada::url_aggregator;
using ada::url_search_params;
namespace unicode {
using ada::unicode::percent_decode;
using ada::unicode::percent_encode;
}
}
