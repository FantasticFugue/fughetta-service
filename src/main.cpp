import argparse;
import std;
import server;
import signals;
import spdlog;

namespace {

auto application(int argc, char** argv) -> int {
    if (argc == 2 && std::string_view{argv[1]} == "--help") {
        console::print(std::format(
            "Usage: fughetta-service [--service] [--instance NAME] [--log-dir PATH] [config.json]\n{}Starts the minimal local remote agent runtime.",
            usage_command));
        return 0;
    }
    if (argc > 1)
        if (auto rc = dispatch_cli(argc - 1, argv + 1))
            return *rc;
    return run_server(argc, argv);
}

}

auto main(int argc, char** argv) -> int {
    argparse::ArgumentParser options{"fughetta-service", "", argparse::default_arguments::none};
    options.add_argument("--service").flag();
    options.add_argument("--instance");
    options.add_argument("--log-dir");
    std::string identity = "fughetta-service";
    std::vector<std::string> arguments{argv[0]};
    try {
        auto remainder = options.parse_known_args(argc, argv);
        arguments.append_range(remainder | std::views::as_rvalue);
        if (auto instance = options.present<std::string>("--instance")) {
            if (instance->empty() || instance->find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != instance->npos)
                throw std::invalid_argument("instance must contain only letters, digits, underscore or hyphen");
            identity += "-" + *instance;
        }
        configure_logging(options.present<std::string>("--log-dir"));
    } catch (const std::exception& e) {
        console::complain(e.what());
        return 1;
    }
    std::vector<char*> forwarded;
    forwarded.reserve(arguments.size() + 1);
    for (auto& argument : arguments)
        forwarded.push_back(argument.data());
    forwarded.push_back(nullptr);
    try {
        return lifecycle::run(static_cast<int>(arguments.size()), forwarded.data(), application, options.get<bool>("--service"), identity);
    } catch (const std::exception& e) {
        spdlog::error("{}", e.what());
    }
    return 1;
}
