// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "glob.h"

#ifdef _WIN32

#include <algorithm>
#include <cctype>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace {

bool hasWildcard(const std::string_view component) {
    return component.find_first_of("*?[") != std::string_view::npos;
}

char lowercase(const char character) { return static_cast<char>(std::tolower(static_cast<unsigned char>(character))); }

bool wildcardMatch(const std::string_view pattern, const std::string_view text) {
    std::size_t pattern_index = 0;
    std::size_t text_index = 0;
    std::size_t star_pattern = std::string_view::npos;
    std::size_t star_text = 0;

    while (text_index < text.size()) {
        if (pattern_index < pattern.size() &&
            (pattern[pattern_index] == '?' || lowercase(pattern[pattern_index]) == lowercase(text[text_index]))) {
            ++pattern_index;
            ++text_index;
            continue;
        }
        if (pattern_index < pattern.size() && pattern[pattern_index] == '[') {
            std::size_t end = pattern_index + 1;
            bool negate = false;
            if (end < pattern.size() && (pattern[end] == '!' || pattern[end] == '^')) {
                negate = true;
                ++end;
            }
            bool matched = false;
            bool first = true;
            while (end < pattern.size() && (first || pattern[end] != ']')) {
                first = false;
                char low = pattern[end];
                char high = low;
                if (end + 2 < pattern.size() && pattern[end + 1] == '-' && pattern[end + 2] != ']') {
                    high = pattern[end + 2];
                    end += 2;
                }
                const char character = lowercase(text[text_index]);
                if (character >= lowercase(low) && character <= lowercase(high)) matched = true;
                ++end;
            }
            if (end < pattern.size() && pattern[end] == ']' && matched != negate) {
                pattern_index = end + 1;
                ++text_index;
                continue;
            }
        }
        if (pattern_index < pattern.size() && pattern[pattern_index] == '*') {
            star_pattern = ++pattern_index;
            star_text = text_index;
            continue;
        }
        if (star_pattern != std::string_view::npos) {
            pattern_index = star_pattern;
            text_index = ++star_text;
            continue;
        }
        return false;
    }
    while (pattern_index < pattern.size() && pattern[pattern_index] == '*') ++pattern_index;
    return pattern_index == pattern.size();
}

std::vector<std::string_view> componentsOf(const std::string& pattern, const std::size_t start) {
    std::vector<std::string_view> components;
    std::size_t component_start = start;
    for (std::size_t index = start; index <= pattern.size(); ++index) {
        if (index == pattern.size() || pattern[index] == '/') {
            if (index > component_start) components.emplace_back(pattern.data() + component_start, index - component_start);
            component_start = index + 1;
        }
    }
    return components;
}

void expandComponent(const std::filesystem::path& base, const std::vector<std::string_view>& components,
                     const std::size_t index, std::vector<std::string>& matches) {
    if (index == components.size()) {
        std::error_code error;
        if (std::filesystem::exists(base, error)) matches.push_back(base.generic_string());
        return;
    }

    const std::string_view component = components[index];
    if (component == ".") {
        expandComponent(base, components, index + 1, matches);
        return;
    }
    if (!hasWildcard(component)) {
        expandComponent(base / std::filesystem::path(std::string(component)), components, index + 1, matches);
        return;
    }

    std::error_code error;
    if (!std::filesystem::is_directory(base, error)) return;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(base, error)) {
        const std::string filename = entry.path().filename().generic_string();
        if (!filename.empty() && filename.front() == '.' && !component.starts_with('.')) continue;
        if (wildcardMatch(component, filename)) expandComponent(entry.path(), components, index + 1, matches);
    }
}

}  // namespace

namespace microcodex {

std::expected<std::string, std::string> glob(const std::string& pattern) {
    if (pattern.empty()) return std::unexpected("Pattern cannot be empty");

    std::string normalized = pattern;
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    std::size_t start = 0;
    std::filesystem::path base(".");
    if (normalized.size() >= 2 && std::isalpha(static_cast<unsigned char>(normalized[0])) && normalized[1] == ':') {
        if (normalized.size() >= 3 && normalized[2] == '/') {
            base = normalized.substr(0, 3);
            start = 3;
        } else {
            base = normalized.substr(0, 2);
            start = 2;
        }
    } else if (normalized.starts_with('/')) {
        base = "/";
        start = 1;
    }

    const std::vector<std::string_view> components = componentsOf(normalized, start);
    std::vector<std::string> matches;
    expandComponent(base, components, 0, matches);
    for (std::string& match : matches) {
        if (match.starts_with("./")) match.erase(0, 2);
    }
    std::sort(matches.begin(), matches.end());
    matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
    if (matches.empty()) return std::unexpected("No files matched pattern");

    std::string result;
    for (const std::string& match : matches) {
        if (!result.empty()) result += '\n';
        result += match;
    }
    return result;
}

}  // namespace microcodex

#else

// The POSIX header, not this project's "glob.h".
#include <glob.h>  // NOLINT(readability-duplicate-include) IWYU pragma: keep

#include <expected>
#include <span>
#include <string>

namespace {

class GlobResult {
public:
    GlobResult() = default;
    GlobResult(const GlobResult&) = delete;
    GlobResult& operator=(const GlobResult&) = delete;
    GlobResult(GlobResult&&) = delete;
    GlobResult& operator=(GlobResult&&) = delete;

    ~GlobResult() { globfree(&value_); }

    glob_t* get() { return &value_; }

    [[nodiscard]] const glob_t& value() const { return value_; }

private:
    glob_t value_{};
};

std::string globErrorMessage(const int error_code) {
    switch (error_code) {
        case GLOB_NOSPACE: return "Not enough memory to expand pattern";
        case GLOB_ABORTED: return "Could not read a directory while expanding pattern";
        case GLOB_NOMATCH: return "No files matched pattern";
        default: return "Could not expand pattern";
    }
}

std::string joinMatches(const glob_t& matches) {
    std::string result;

    for (const char* path : std::span<char*>(matches.gl_pathv, matches.gl_pathc)) {
        if (!result.empty()) {
            result += '\n';
        }

        result += path;
    }

    return result;
}

}  // namespace

namespace microcodex {

std::expected<std::string, std::string> glob(const std::string& pattern) {
    if (pattern.empty()) {
        return std::unexpected("Pattern cannot be empty");
    }

    GlobResult matches;
    // POSIX has no reentrant glob, and concurrent tool calls only read the filesystem.
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    const int error_code = ::glob(pattern.c_str(), 0, nullptr, matches.get());

    if (error_code != 0) {
        return std::unexpected(globErrorMessage(error_code));
    }

    return joinMatches(matches.value());
}

}  // namespace microcodex

#endif
