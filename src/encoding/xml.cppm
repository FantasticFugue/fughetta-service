export module xml;
import pugixml;
import std;
import number;
import meta;
import fields;

export namespace xml {
template <class element_type, meta::fixed_string declared_name> struct attribute {
    static constexpr auto name = declared_name;
    element_type value{};
};

template <class element_type, meta::fixed_string declared_name> struct element {
    static constexpr auto name = declared_name;
    element_type value{};
};

template <class element_type, meta::fixed_string declared_name> struct elements {
    static constexpr auto name = declared_name;
    std::vector<element_type> value;
};

struct text {
    std::string value{};
};
}

namespace xml::detail {
[[noreturn]] inline void nul_in_value() { throw std::runtime_error("expected an XML value without NUL"); }

template <class element_type> inline constexpr bool is_optional = false;
template <class element_type> inline constexpr bool is_optional<std::optional<element_type>> = true;

template <class element_type>
concept scalar =
    std::same_as<element_type, std::string> || std::integral<element_type> || std::same_as<element_type, float> || std::same_as<element_type, double>;

template <scalar element_type> auto convert(std::string_view text) -> element_type {
    if constexpr (std::same_as<element_type, std::string>) {
        return std::string{text};
    } else if constexpr (std::same_as<element_type, bool>) {
        if (text == "true" || text == "1")
            return true;
        if (text == "false" || text == "0")
            return false;
        throw std::runtime_error("expected an XML boolean: true, false, 1 or 0");
    } else {
        const auto value = util::parse_number<element_type>(text);
        if (!value)
            throw std::runtime_error("expected an XML number");
        return *value;
    }
}

template <class element_type> auto read_value(pugi::xml_node node) -> element_type;

template <class element_type, meta::fixed_string declared_name> void read_field(pugi::xml_node node, attribute<element_type, declared_name>& field) {
    const auto input = node.attribute(declared_name.chars);
    if constexpr (is_optional<element_type>) {
        if (input)
            field.value = convert<typename element_type::value_type>(input.value());
    } else {
        if (!input)
            throw std::runtime_error("expected XML attribute " + std::string{declared_name.view()});
        field.value = convert<element_type>(input.value());
    }
}

template <class element_type, meta::fixed_string declared_name> void read_field(pugi::xml_node node, element<element_type, declared_name>& field) {
    const auto input = node.child(declared_name.chars);
    if constexpr (is_optional<element_type>) {
        if (input)
            field.value = read_value<typename element_type::value_type>(input);
    } else {
        if (!input)
            throw std::runtime_error("expected XML element " + std::string{declared_name.view()});
        field.value = read_value<element_type>(input);
    }
}

template <class element_type, meta::fixed_string declared_name> void read_field(pugi::xml_node node, elements<element_type, declared_name>& field) {
    for (auto child : node.children(declared_name.chars))
        field.value.push_back(read_value<element_type>(child));
}

inline void read_field(pugi::xml_node node, text& field) { field.value = node.child_value(); }

template <class element_type> auto read_value(pugi::xml_node node) -> element_type {
    if constexpr (scalar<element_type>) {
        return convert<element_type>(node.child_value());
    } else {
        element_type out{};
        meta::for_each_member(out, [&]<std::size_t>(auto& member) { read_field(node, member); });
        return out;
    }
}

template <class target_type, scalar element_type> void put(target_type target, const element_type& value) {
    if constexpr (std::same_as<element_type, std::string>) {
        if (value.contains('\0'))
            nul_in_value();
        if (target.set(value.data(), value.size()))
            return;
    } else if (target.set(value)) {
        return;
    }
    throw std::runtime_error("expected pugixml to store the XML value");
}

template <scalar element_type> void put(pugi::xml_attribute target, const element_type& value) {
    if constexpr (std::same_as<element_type, std::string>) {
        if (value.contains('\0'))
            nul_in_value();
        if (target.set_value(value.data(), value.size()))
            return;
    } else if (target.set_value(value)) {
        return;
    }
    throw std::runtime_error("expected pugixml to store the XML attribute");
}

template <class element_type> void write_value(pugi::xml_node node, const element_type& value);

template <class element_type, meta::fixed_string declared_name> void write_field(pugi::xml_node node, const attribute<element_type, declared_name>& field) {
    if constexpr (is_optional<element_type>) {
        if (field.value)
            put(node.append_attribute(declared_name.chars), *field.value);
    } else {
        put(node.append_attribute(declared_name.chars), field.value);
    }
}

template <class element_type, meta::fixed_string declared_name> void write_field(pugi::xml_node node, const element<element_type, declared_name>& field) {
    if constexpr (is_optional<element_type>) {
        if (field.value)
            write_value(node.append_child(declared_name.chars), *field.value);
    } else {
        write_value(node.append_child(declared_name.chars), field.value);
    }
}

template <class element_type, meta::fixed_string declared_name> void write_field(pugi::xml_node node, const elements<element_type, declared_name>& field) {
    for (const auto& value : field.value)
        write_value(node.append_child(declared_name.chars), value);
}

inline void write_field(pugi::xml_node node, const text& field) {
    if (!field.value.empty())
        put(node.text(), field.value);
}

template <class element_type> void write_value(pugi::xml_node node, const element_type& value) {
    if (!node)
        throw std::runtime_error("expected pugixml to create the XML element");
    if constexpr (scalar<element_type>)
        put(node.text(), value);
    else
        meta::for_each_member(value, [&]<std::size_t>(const auto& member) { write_field(node, member); });
}

struct string_writer : pugi::xml_writer {
    std::string output;
    void write(const void* data, std::size_t size) override { output.append(static_cast<const char*>(data), size); }
};
}

export namespace xml {
template <class element_type, meta::fixed_string... roots_type> auto read(std::string_view text) -> element_type {
    pugi::xml_document document;
    const auto parsed = document.load_buffer(text.data(), text.size());
    if (!parsed)
        throw std::runtime_error(std::format("expected valid XML at byte {}: {}", parsed.offset, parsed.description()));

    const auto root = document.document_element();
    if (root.next_sibling())
        throw std::runtime_error("expected exactly one XML root element");
    if constexpr (sizeof...(roots_type) != 0)
        if (!((std::string_view{root.name()} == roots_type.view()) || ...))
            throw std::runtime_error("expected a known XML root element, not " + std::string{root.name()});
    return detail::read_value<element_type>(root);
}

template <meta::fixed_string root_type, class element_type> auto write(const element_type& value) -> std::string {
    pugi::xml_document document;
    detail::write_value(document.append_child(root_type.chars), value);
    detail::string_writer output;
    document.save(output, "", pugixml::format_raw, pugi::encoding_utf8);
    return std::move(output.output);
}
}
