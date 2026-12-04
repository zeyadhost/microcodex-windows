// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

// The extraction pipeline is intentionally shared with MicroCodex while this
// executable stays independently usable by benchmark harnesses and scripts.
#include "../web_fetch.cpp"

#include <iostream>

namespace {

void usage(const char* executable) {
    std::cerr << "Usage: " << executable << " [--query TEXT] [--max-chars N] [--offset N] [--raw] URL\n";
}

std::string jsonArguments(int argc, char* argv[]) {
    std::string json = "{";
    bool first = true;
    const auto member = [&json, &first](const std::string_view name, const std::string_view value, const bool quote = true) {
        if (!first) json.push_back(',');
        first = false;
        microcodex::json::appendString(json, name);
        json.push_back(':');
        if (quote) {
            microcodex::json::appendString(json, value);
        } else {
            json.append(value);
        }
    };

    std::string url;
    std::string query;
    std::size_t max_chars = 20000;
    std::size_t offset = 0;
    bool raw = false;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument = argv[index];
        const auto value_after = [&index, argc, argv](const std::string_view name) -> std::string_view {
            if (index + 1 >= argc) throw std::runtime_error(std::string(name) + " requires a value");
            return argv[++index];
        };
        try {
            if (argument == "--query") {
                query = value_after(argument);
            } else if (argument == "--max-chars") {
                max_chars = std::stoull(std::string(value_after(argument)));
            } else if (argument == "--offset") {
                offset = std::stoull(std::string(value_after(argument)));
            } else if (argument == "--raw") {
                raw = true;
            } else if (argument.starts_with('-')) {
                throw std::runtime_error("unknown option: " + std::string(argument));
            } else if (url.empty()) {
                url = argument;
            } else {
                throw std::runtime_error("multiple URLs supplied");
            }
        } catch (const std::exception& error) {
            throw std::runtime_error(error.what());
        }
    }
    if (url.empty()) throw std::runtime_error("missing URL");
    member("url", url);
    if (!query.empty()) member("query", query);
    member("max_chars", std::to_string(max_chars), false);
    member("offset", std::to_string(offset), false);
    if (raw) member("raw", "true", false);
    json.push_back('}');
    return json;
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) {
        usage(argv[0]);
        return 2;
    }
    try {
        const std::string arguments = jsonArguments(argc, argv);
        if (std::getenv("WEBFETCH_CLI_DEBUG") != nullptr) std::cerr << arguments << '\n';
        auto result = microcodex::executeWebFetch(microcodex::ToolArguments{arguments}, {});
        if (!result) {
            std::cerr << result.error() << '\n';
            return 1;
        }
        std::cout << result->output;
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        usage(argv[0]);
        return 2;
    }
}
