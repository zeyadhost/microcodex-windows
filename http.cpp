// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "http.h"

#include <cstdlib>
#include <curl/curl.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>

namespace microcodex {

std::string bundledCaBundlePath() {
#ifdef _WIN32
    static const std::string path = [] {
        DWORD capacity = MAX_PATH;
        std::wstring executable;
        DWORD length = 0;
        while (true) {
            executable.assign(capacity, L'\0');
            length = GetModuleFileNameW(nullptr, executable.data(), capacity);
            if (length == 0) return std::string{};
            if (length < capacity) break;
            if (capacity >= 32768) return std::string{};
            capacity *= 2;
        }
        executable.resize(length);
        const std::filesystem::path bundle = std::filesystem::path(executable).parent_path() / L"ca-bundle.crt";
        std::error_code error;
        if (!std::filesystem::is_regular_file(bundle, error)) return std::string{};

        const std::wstring wide = bundle.wstring();
        const int utf8_length =
            WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
        if (utf8_length <= 0) return std::string{};
        std::string utf8(static_cast<std::size_t>(utf8_length), '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), utf8_length,
                            nullptr, nullptr);
        return utf8;
    }();
    return path;
#else
    return {};
#endif
}

namespace {

class CurlHeaders {
public:
    CurlHeaders() = default;
    CurlHeaders(const CurlHeaders&) = delete;
    CurlHeaders& operator=(const CurlHeaders&) = delete;
    CurlHeaders(CurlHeaders&&) = delete;
    CurlHeaders& operator=(CurlHeaders&&) = delete;
    ~CurlHeaders() { curl_slist_free_all(headers_); }

    bool append(const std::string& header) {
        curl_slist* appended = curl_slist_append(headers_, header.c_str());
        if (appended == nullptr) return false;
        headers_ = appended;
        return true;
    }

    [[nodiscard]] curl_slist* get() const { return headers_; }

private:
    curl_slist* headers_ = nullptr;
};

struct RequestState {
    const HttpRequest& request;
    HttpDataHandler body_handler;
    HttpDataHandler header_handler;
    void* user_data;
    std::string body;
    std::string error;
};

std::size_t receiveBody(char* data, const std::size_t size, const std::size_t count, void* user_data) {
    const std::size_t byte_count = size * count;
    auto& state = *static_cast<RequestState*>(user_data);
    if (state.request.stop_token.stop_requested()) return 0;

    try {
        if (state.body_handler != nullptr) {
            auto handled = state.body_handler(std::string_view(data, byte_count), state.user_data);
            if (!handled) {
                state.error = handled.error();
                return 0;
            }
        }

        const std::size_t remaining =
            state.request.maximum_response_bytes - std::min(state.body.size(), state.request.maximum_response_bytes);
        state.body.append(data, std::min(byte_count, remaining));
        if (state.body_handler == nullptr && byte_count > remaining) {
            state.error = "HTTP response exceeds its size limit";
            return 0;
        }
    } catch (const std::exception& error) {
        state.error = std::string("HTTP body callback failed: ") + error.what();
        return 0;
    } catch (...) {
        state.error = "HTTP body callback failed";
        return 0;
    }
    return byte_count;
}

std::size_t receiveHeader(char* data, const std::size_t size, const std::size_t count, void* user_data) {
    const std::size_t byte_count = size * count;
    auto& state = *static_cast<RequestState*>(user_data);
    if (state.request.stop_token.stop_requested()) return 0;
    if (state.header_handler == nullptr) return byte_count;

    try {
        auto handled = state.header_handler(std::string_view(data, byte_count), state.user_data);
        if (!handled) {
            state.error = handled.error();
            return 0;
        }
    } catch (const std::exception& error) {
        state.error = std::string("HTTP header callback failed: ") + error.what();
        return 0;
    } catch (...) {
        state.error = "HTTP header callback failed";
        return 0;
    }
    return byte_count;
}

int transferProgress(void* user_data, curl_off_t /*unused*/, curl_off_t /*unused*/, curl_off_t /*unused*/,
                     curl_off_t /*unused*/) {
    const auto& state = *static_cast<const RequestState*>(user_data);
    return state.request.stop_token.stop_requested() ? 1 : 0;
}

}  // namespace

std::expected<HttpResponse, std::string> performHttpRequest(const HttpRequest& request,
                                                            const HttpDataHandler body_handler,
                                                            const HttpDataHandler header_handler, void* user_data) {
    static const CURLcode curl_initialization = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (curl_initialization != CURLE_OK) {
        return std::unexpected(std::string("Could not initialize HTTP client: ") +
                               curl_easy_strerror(curl_initialization));
    }

    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), &curl_easy_cleanup);
    if (!curl) return std::unexpected("Could not create HTTP request");

    CurlHeaders headers;
    for (const std::string& header : request.headers) {
        if (!headers.append(header)) return std::unexpected("Could not allocate HTTP headers");
    }

    RequestState state{
        .request = request,
        .body_handler = body_handler,
        .header_handler = header_handler,
        .user_data = user_data,
        .body = {},
        .error = {},
    };
    const std::string url(request.url);
    const std::string user_agent(request.user_agent.empty() ? "microcodex" : request.user_agent);
    std::array<char, CURL_ERROR_SIZE> curl_error{};
    const auto set_option = [&curl](const CURLoption option, const auto value) {
        return curl_easy_setopt(curl.get(), option, value) == CURLE_OK;
    };

#ifdef _WIN32
    if (!set_option(CURLOPT_SSL_OPTIONS, CURLSSLOPT_NATIVE_CA)) {
        return std::unexpected("Could not configure HTTP certificate authorities");
    }
#endif
    const std::string ca_bundle = bundledCaBundlePath();
    if (!ca_bundle.empty() && !set_option(CURLOPT_CAINFO, ca_bundle.c_str())) {
        return std::unexpected("Could not configure HTTP certificate authorities");
    }
    // libcurl does not read CURL_CA_BUNDLE itself (only the curl tool does);
    // honor it here so minimal userlands without a system CA store can point
    // at a bundle.
    if (ca_bundle.empty()) {
        if (const char* env_ca = std::getenv("CURL_CA_BUNDLE"); env_ca != nullptr && env_ca[0] != '\0') {
            set_option(CURLOPT_CAINFO, env_ca);
        }
    }
    if (!set_option(CURLOPT_URL, url.c_str()) || !set_option(CURLOPT_HTTPHEADER, headers.get()) ||
        !set_option(CURLOPT_WRITEFUNCTION, &receiveBody) || !set_option(CURLOPT_WRITEDATA, &state) ||
        !set_option(CURLOPT_HEADERFUNCTION, &receiveHeader) || !set_option(CURLOPT_HEADERDATA, &state) ||
        !set_option(CURLOPT_XFERINFOFUNCTION, &transferProgress) || !set_option(CURLOPT_XFERINFODATA, &state) ||
        !set_option(CURLOPT_NOPROGRESS, 0L) || !set_option(CURLOPT_ERRORBUFFER, curl_error.data()) ||
        !set_option(CURLOPT_USERAGENT, user_agent.c_str()) || !set_option(CURLOPT_ACCEPT_ENCODING, "") ||
        !set_option(CURLOPT_NOSIGNAL, 1L)) {
        return std::unexpected("Could not configure HTTP request");
    }
    // HTTP/2 over TLS is best-effort: a curl built without nghttp2 rejects the
    // option, and the endpoints work fine on HTTP/1.1.
    set_option(CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);

    if (request.method == HttpMethod::Post &&
        (!set_option(CURLOPT_POST, 1L) || !set_option(CURLOPT_POSTFIELDS, request.body.data()) ||
         !set_option(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request.body.size())))) {
        return std::unexpected("Could not configure HTTP request body");
    }
    if (request.method == HttpMethod::Get && !set_option(CURLOPT_HTTPGET, 1L)) {
        return std::unexpected("Could not configure HTTP GET request");
    }
    if (request.idle_timeout_seconds > 0 && (!set_option(CURLOPT_LOW_SPEED_LIMIT, 1L) ||
                                             !set_option(CURLOPT_LOW_SPEED_TIME, request.idle_timeout_seconds))) {
        return std::unexpected("Could not configure HTTP idle timeout");
    }
    if (request.total_timeout_seconds > 0 && !set_option(CURLOPT_TIMEOUT, request.total_timeout_seconds)) {
        return std::unexpected("Could not configure HTTP timeout");
    }
    if (request.redirect_limit > 0 &&
        (!set_option(CURLOPT_FOLLOWLOCATION, 1L) || !set_option(CURLOPT_MAXREDIRS, request.redirect_limit) ||
         !set_option(CURLOPT_PROTOCOLS_STR, "http,https") ||
         !set_option(CURLOPT_REDIR_PROTOCOLS_STR, "http,https"))) {
        return std::unexpected("Could not configure HTTP redirects");
    }

    const CURLcode result = curl_easy_perform(curl.get());
    long status = 0;
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
    char* effective_url = nullptr;
    curl_easy_getinfo(curl.get(), CURLINFO_EFFECTIVE_URL, &effective_url);
    char* content_type = nullptr;
    curl_easy_getinfo(curl.get(), CURLINFO_CONTENT_TYPE, &content_type);

    if (request.stop_token.stop_requested()) return std::unexpected("HTTP request interrupted");
    if (!state.error.empty()) return std::unexpected(std::move(state.error));
    if (result != CURLE_OK) {
        const std::string detail =
            curl_error[0] != '\0' ? std::string(curl_error.data()) : std::string(curl_easy_strerror(result));
        return std::unexpected("HTTP request failed: " + detail);
    }
    return HttpResponse{.status = status,
                        .body = std::move(state.body),
                        .effective_url = effective_url == nullptr ? std::string{} : std::string(effective_url),
                        .content_type = content_type == nullptr ? std::string{} : std::string(content_type)};
}

}  // namespace microcodex
