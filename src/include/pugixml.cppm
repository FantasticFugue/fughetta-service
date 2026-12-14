module;
#include <pugixml.hpp>
export module pugixml;

export namespace pugi {
using pugi::encoding_utf8;
using pugi::xml_attribute;
using pugi::xml_document;
using pugi::xml_node;
using pugi::xml_parse_result;
using pugi::xml_writer;
}

export namespace pugixml {
inline constexpr unsigned int format_raw = pugi::format_raw;
}
