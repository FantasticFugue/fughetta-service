export module outbound;
import std;
import utility;
import ada;
import async;
import coroutine;
import native;
import host;
import http;
import number;
import httpant.tls;

export namespace outbound {
struct request {
    std::string method = "GET";
    std::string url;
    std::vector<std::pair<std::string, std::string>> fields;
    web::payload body;
};

struct response {
    std::uint16_t status = 0;
    std::string body;
};

struct failure : std::runtime_error {
    using std::runtime_error::runtime_error;
};
}

namespace outbound::detail {
namespace net = http::io::net;

struct target {
    bool secure = true;
    std::string host;
    std::uint16_t port = 443;
    std::string path;
    std::string authority;
};

auto parse(const std::string& url) -> target {
    auto parsed = ada::parse(url);
    if (!parsed)
        throw failure(std::format("expected a URL, not {}", url));
    target out;
    const auto protocol = parsed->get_protocol();
    if (protocol != "https:" && protocol != "http:")
        throw failure(std::format("expected an https or http URL, not {}", url));
    out.secure = protocol == "https:";
    out.host = std::string{parsed->get_hostname()};
    if (out.host.starts_with('[') && out.host.ends_with(']'))
        out.host = out.host.substr(1, out.host.size() - 2);
    const auto port = parsed->get_port();
    out.port = port.empty() ? (out.secure ? 443 : 80) : util::parse_number<std::uint16_t>(port).value();
    out.path = std::string{parsed->get_pathname()} + std::string{parsed->get_search()};
    if (out.path.empty())
        out.path = "/";
    out.authority = std::string{parsed->get_host()};
    return out;
}

template <class endpoint_type> auto exchange(endpoint_type& endpoint, const target& to, const request& what, std::size_t limit) -> http::task<response> {
    const auto method = http::method::parse(what.method);
    if (!method)
        throw failure(std::format("expected an HTTP method, not {}", what.method));
    http::request head{.method = *method, .target = to.path, .scheme = to.secure ? "https" : "http", .authority = to.authority};
    for (const auto& [name, value] : what.fields)
        head.fields.push_back({name, value});
    const auto text = what.body.view();
    http::complete_request<endpoint_type>(head, text.size());
    http::span_body body{std::as_bytes(std::span{text})};
    auto received = co_await http::coroutine::request(endpoint, std::move(head), body);
    response result{.status = static_cast<std::uint16_t>(received.head.status.code()), .body = {}};
    if (!received.body.consumed()) {
        if (auto length = http::find_header(received.head.fields, "content-length"))
            if (auto size = util::parse_number<std::size_t>(*length); size && *size <= limit)
                result.body.reserve(*size);
    }
    auto& stop = co_await http::current_stop_token();
    while (!received.body.consumed()) {
        const auto bytes = co_await received.body.async_window(1, stop);
        if (bytes.size() > limit - result.body.size())
            throw failure(std::format("expected a response body of at most {} bytes", limit));
        if (bytes.empty())
            break;
        result.body += util::text_of(bytes);
    }
    co_return result;
}

auto connect(native::scheduler io, const std::vector<std::string>& addresses, std::uint16_t port, bool secure) -> coroutine::task<native::socket> {
    std::string last = "no address";
    for (const auto& text : addresses) {
        std::error_code error;
        const auto address = net::ip::make_address(text, error);
        if (error)
            continue;
        if (!secure && !address.is_loopback())
            throw failure("expected a loopback address for plain HTTP");
        native::socket socket{io, address.is_v6() ? net::ip::tcp::v6() : net::ip::tcp::v4()};
        try {
            co_await io::async_connect(socket, net::ip::tcp::endpoint{address, port});
            co_return socket;
        } catch (const std::exception& e) {
            last = e.what();
        }
    }
    throw failure(std::format("expected a connection to succeed: {}", last));
}

auto send(native::scheduler io, execution::thread_pool& pool, request what, std::size_t limit) -> coroutine::task<response> {
    const auto to = parse(what.url);
    auto addresses = co_await io::blocking(io, pool, [host = to.host] { return host::lookup(host); });
    auto socket = co_await connect(io, addresses, to.port, to.secure);
    http::stream transport{socket};
    if (!to.secure) {
        http::v1::client<decltype(transport)> endpoint{transport};
        co_return co_await exchange(endpoint, to, what, limit);
    }
    http::tls::context context{false};
    context.trust("");
    http::tls::stream secure{transport, context, "http/1.1"};
    secure.hostname(to.host);
    co_await secure.handshake(false, "http/1.1");
    http::v1::client<decltype(secure)> endpoint{secure};
    auto out = co_await exchange(endpoint, to, what, limit);
    try {
        co_await secure.close();
    } catch (const std::exception&) {
    }
    co_return out;
}
}

export namespace outbound {
auto fetch(native::scheduler io, execution::thread_pool& pool, request what, std::chrono::nanoseconds timeout, std::size_t limit = 1 << 20)
    -> coroutine::task<response> {
    auto answered = co_await coroutine::deadline(io, timeout, detail::send(io, pool, std::move(what), limit));
    if (!answered)
        throw failure("expected the server to answer in time");
    co_return std::move(*answered);
}
}
