// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "qoder.h"

#include "http.h"
#include "json.h"

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <random>
#include <string_view>

namespace microcodex::qoder {
namespace {

constexpr std::string_view kExchangeUrl = "https://openapi.qoder.sh/api/v1/jobToken/exchange";
constexpr std::string_view kUserinfoUrl = "https://openapi.qoder.sh/api/v1/userinfo";
constexpr std::string_view kChatUrl =
    "https://api3.qoder.sh/algo/api/v2/service/pro/sse/agent_chat_generation?FetchKeys=llm_model_result&AgentId=agent_common&Encode=1";
constexpr std::string_view kCosyVersion = "1.1.75";
constexpr std::string_view kCosyClientType = "5";
constexpr std::string_view kUserType = "personal_professional_trial";
constexpr std::string_view kRsaPublicKeyPem = R"(-----BEGIN PUBLIC KEY-----\nMIGfMA0GCSqGSIb3DQEBAQUAA4GNADCBiQKBgQDA8iMH5c02LilrsERw9t6Pv5Nc\n4k6Pz1EaDicBMpdpxKduSZu5OANqUq8er4GM95omAGIOPOh+Nx0spthYA2BqGz+l\n6HRkPJ7S236FZz73In/KVuLnwI8JJ2CbuJap8kvheCCZpmAWpb/cPx/3Vr/J6I17\nXcW+ML9FoCI6AOvOzwIDAQAB\n-----END PUBLIC KEY-----\n)";

std::string base64Encode(std::string_view input) {
    static constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((input.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < input.size(); i += 3) {
        const std::uint32_t b0 = static_cast<unsigned char>(input[i]);
        const std::uint32_t b1 = i + 1 < input.size() ? static_cast<unsigned char>(input[i + 1]) : 0;
        const std::uint32_t b2 = i + 2 < input.size() ? static_cast<unsigned char>(input[i + 2]) : 0;
        out += alphabet[b0 >> 2];
        out += alphabet[((b0 & 3) << 4) | (b1 >> 4)];
        out += i + 1 < input.size() ? alphabet[((b1 & 15) << 2) | (b2 >> 6)] : '=';
        out += i + 2 < input.size() ? alphabet[b2 & 63] : '=';
    }
    return out;
}

std::string base64UrlEncodeNoPad(std::string_view input) {
    std::string out = base64Encode(input);
    for (char& c : out) {
        if (c == '+') c = '-';
        if (c == '/') c = '_';
    }
    while (!out.empty() && out.back() == '=') out.pop_back();
    return out;
}

std::string hexDigest(const EVP_MD* md, std::string_view input) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, md, nullptr);
    EVP_DigestUpdate(ctx, input.data(), input.size());
    EVP_DigestFinal_ex(ctx, digest, &length);
    EVP_MD_CTX_free(ctx);
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(length * 2);
    for (unsigned int i = 0; i < length; ++i) {
        out += hex[digest[i] >> 4];
        out += hex[digest[i] & 15];
    }
    return out;
}

std::string md5Hex(std::string_view input) { return hexDigest(EVP_md5(), input); }
std::string sha256Hex(std::string_view input) { return hexDigest(EVP_sha256(), input); }

std::string sha512Raw(std::string_view input) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha512(), nullptr);
    EVP_DigestUpdate(ctx, input.data(), input.size());
    EVP_DigestFinal_ex(ctx, digest, &length);
    EVP_MD_CTX_free(ctx);
    return std::string(reinterpret_cast<char*>(digest), length);
}

// AES-128-CBC with PKCS7 padding, key == iv (16 bytes), as the upstream
// protocol requires.
std::string aes128CbcEncrypt(std::string_view plain, std::string_view key16) {
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (ctx == nullptr) return {};
    std::string out(plain.size() + 32, '\0');
    int len1 = 0;
    int len2 = 0;
    EVP_EncryptInit_ex(ctx, EVP_aes_128_cbc(), nullptr,
                       reinterpret_cast<const unsigned char*>(key16.data()),
                       reinterpret_cast<const unsigned char*>(key16.data()));
    EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data()), &len1,
                      reinterpret_cast<const unsigned char*>(plain.data()), static_cast<int>(plain.size()));
    EVP_EncryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(out.data()) + len1, &len2);
    EVP_CIPHER_CTX_free(ctx);
    out.resize(static_cast<std::size_t>(len1 + len2));
    return out;
}

std::string rsaPkcs1v15Encrypt(std::string_view plain) {
    BIO* bio = BIO_new_mem_buf(kRsaPublicKeyPem.data(), static_cast<int>(kRsaPublicKeyPem.size()));
    if (bio == nullptr) return {};
    EVP_PKEY* key = PEM_read_bio_PUBKEY(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (key == nullptr) return {};
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new(key, nullptr);
    std::string out;
    if (ctx != nullptr && EVP_PKEY_encrypt_init(ctx) > 0 &&
        EVP_PKEY_CTX_set_rsa_padding(ctx, RSA_PKCS1_PADDING) > 0) {
        std::size_t outlen = 0;
        if (EVP_PKEY_encrypt(ctx, nullptr, &outlen, reinterpret_cast<const unsigned char*>(plain.data()), plain.size()) > 0) {
            out.resize(outlen);
            EVP_PKEY_encrypt(ctx, reinterpret_cast<unsigned char*>(out.data()), &outlen,
                             reinterpret_cast<const unsigned char*>(plain.data()), plain.size());
            out.resize(outlen);
        }
    }
    if (ctx != nullptr) EVP_PKEY_CTX_free(ctx);
    EVP_PKEY_free(key);
    return out;
}

std::string randomHex(std::size_t bytes) {
    static thread_local std::mt19937 rng{std::random_device{}()};
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes * 2);
    for (std::size_t i = 0; i < bytes * 2; ++i) out += hex[rng() & 15];
    return out;
}

std::string randomUuid() {
    std::string h = randomHex(16);
    h[12] = '4';
    h[16] = 'a';
    return h.substr(0, 8) + "-" + h.substr(8, 4) + "-" + h.substr(12, 4) + "-" + h.substr(16, 4) + "-" + h.substr(20, 12);
}

// Stable per-account derived identifiers, mirroring the official client's
// shapes so the account always appears to come from one device.
std::string deriveId(const std::string& uid, const std::string& salt) {
    std::string h = md5Hex(salt + ":" + (uid.empty() ? "anonymous" : uid));
    h = h.substr(0, 12) + "4" + h.substr(13, 3) + "a" + h.substr(17);
    return h.substr(0, 8) + "-" + h.substr(8, 4) + "-" + h.substr(12, 4) + "-" + h.substr(16, 4) + "-" + h.substr(20, 12);
}

std::string deriveMachineToken(const std::string& uid) {
    const std::string raw = sha512Raw("machinetoken:" + uid);
    return base64UrlEncodeNoPad(raw).substr(0, 43);
}

std::string deriveMachineType(const std::string& uid) {
    std::string id = deriveId(uid, "machinetype");
    id.erase(std::remove(id.begin(), id.end(), '-'), id.end());
    return id.substr(0, 18);
}

std::string machineHostname(const std::string& uid) {
    std::string h = md5Hex("hostname:" + (uid.empty() ? "anonymous" : uid));
    std::string out = "DESKTOP-";
    for (std::size_t i = 0; i < 7; ++i) out += static_cast<char>(std::toupper(h[i]));
    return out;
}

// Key-sorted, whitespace-free JSON object of string values, byte-identical
// to what the server's signature check reconstructs.
std::string jsonSortedCompact(const std::map<std::string, std::string>& mapping) {
    std::string out = "{";
    bool first = true;
    for (const auto& [key, value] : mapping) {
        if (!first) out += ",";
        first = false;
        json::appendJsonString(out, key);
        out += ":";
        json::appendJsonString(out, value);
    }
    out += "}";
    return out;
}

struct CosySession {
    std::string uid;
    std::string machine_id;
    std::string machine_token;
    std::string machine_type;
    std::string machine_hostname;
    std::string temp_key;
    std::string cosy_key;
    std::string info;
};

CosySession buildCosySession(const Credentials& credentials) {
    CosySession session;
    session.uid = credentials.user_id;
    session.machine_id = deriveId(session.uid, "machine");
    session.machine_token = deriveMachineToken(session.uid);
    session.machine_type = deriveMachineType(session.uid);
    session.machine_hostname = machineHostname(session.uid);
    session.temp_key = randomHex(8);  // 16 ascii chars, mirroring uuid4().hex[:16]
    session.cosy_key = base64Encode(rsaPkcs1v15Encrypt(session.temp_key));

    const std::map<std::string, std::string> identity{
        {"name", credentials.name},
        {"aid", session.uid},
        {"uid", session.uid},
        {"yx_uid", ""},
        {"organization_id", ""},
        {"organization_name", ""},
        {"user_type", std::string(kUserType)},
        {"security_oauth_token", credentials.access_token},
        {"refresh_token", credentials.refresh_token},
    };
    session.info = base64Encode(aes128CbcEncrypt(jsonSortedCompact(identity), session.temp_key));
    return session;
}

std::vector<std::string> cosyHeaders(const CosySession& session, const std::string& encoded_body,
                                     const std::string& raw_url, const std::string& model_key) {
    std::string path = raw_url;
    const std::size_t scheme = path.find("://");
    if (scheme != std::string::npos) {
        const std::size_t slash = path.find('/', scheme + 3);
        path = slash == std::string::npos ? "/" : path.substr(slash);
    }
    const std::size_t query = path.find('?');
    if (query != std::string::npos) path = path.substr(0, query);
    if (path.rfind("/algo", 0) == 0) path = path.substr(5);

    const std::map<std::string, std::string> payload{
        {"cosyVersion", std::string(kCosyVersion)},
        {"ideVersion", ""},
        {"info", session.info},
        {"requestId", randomUuid()},
        {"version", "v1"},
    };
    const std::string payload_b64 = base64Encode(jsonSortedCompact(payload));
    const std::string date = std::to_string(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    const std::string sig = md5Hex(payload_b64 + "\n" + session.cosy_key + "\n" + date + "\n" + encoded_body + "\n" + path);

    std::vector<std::string> headers{
        "cosy-data-policy: agree",
        "content-type: application/json",
        "cosy-business-product: cli",
        "cosy-business-type: agent",
        "cosy-scene: assistant",
        "cosy-clienttype: " + std::string(kCosyClientType),
        "cosy-date: " + date,
        "cosy-user: " + session.uid,
        "cosy-key: " + session.cosy_key,
        "accept: text/event-stream",
        "authorization: Bearer COSY." + payload_b64 + "." + sig,
        "accept-encoding: identity",
        "cosy-version: " + std::string(kCosyVersion),
        "cosy-machineid: " + session.machine_id,
        "cosy-machinetoken: " + session.machine_token,
        "cosy-machinetype: " + session.machine_type,
        "cosy-clientip: 169.254.198.161",
        "cosy-machineos: x86_64_windows",
        "cosy-machinehostname: " + session.machine_hostname,
        "login-version: v2",
        "cache-control: no-cache",
        "user-agent: undici",
    };
    if (!model_key.empty()) {
        headers.push_back("x-model-key: " + model_key);
        headers.push_back("x-model-source: system");
    }
    return headers;
}

void appendJsonEscaped(std::string& out, std::string_view value) {
    json::appendJsonString(out, value);
}

std::string buildChatBody(const ChatRequest& request, const Credentials& credentials) {
    const std::string record_seed = request.messages.empty() ? request.model : (request.model + "\n" + request.messages.back().content);
    const std::string record_id = sha256Hex(record_seed).substr(0, 16);
    const std::string session_id =
        request.session_id.empty() ? sha256Hex("qoder-session" + credentials.user_id + request.model).substr(0, 16) : request.session_id;
    const std::string request_id = randomUuid();

    std::string out = "{";
    auto member = [&](std::string_view key, std::string_view raw_value) {
        if (out.size() > 1) out += ",";
        json::appendJsonString(out, key);
        out += ":";
        out += raw_value;
    };
    auto string_member = [&](std::string_view key, std::string_view value) {
        if (out.size() > 1) out += ",";
        json::appendJsonString(out, key);
        out += ":";
        json::appendJsonString(out, value);
    };

    string_member("request_id", request_id);
    string_member("request_set_id", record_id);
    string_member("chat_record_id", record_id);
    string_member("session_id", session_id);
    member("stream", "true");
    string_member("chat_task", "FREE_INPUT");
    member("is_reply", "true");
    member("is_retry", "false");
    member("source", "1");
    string_member("version", "3");
    string_member("session_type", "qodercli");
    string_member("agent_id", "agent_common");
    string_member("task_id", "common");
    string_member("code_language", "");
    string_member("chat_prompt", "");
    member("image_urls", "null");
    string_member("aliyun_user_type", "");
    string_member("system", request.system);

    std::string messages_json = "[";
    bool first = true;
    for (const ChatMessage& message : request.messages) {
        if (!first) messages_json += ",";
        first = false;
        messages_json += "{\"role\":";
        json::appendJsonString(messages_json, message.role);
        if (message.tool_calls.empty()) {
            messages_json += ",\"content\":";
            json::appendJsonString(messages_json, message.content);
        } else {
            messages_json += ",\"content\":";
            if (message.content.empty()) {
                messages_json += "null";
            } else {
                json::appendJsonString(messages_json, message.content);
            }
            messages_json += ",\"tool_calls\":[";
            bool first_tc = true;
            for (const ChatMessage::ToolCall& tc : message.tool_calls) {
                if (!first_tc) messages_json += ",";
                first_tc = false;
                messages_json += "{\"id\":";
                json::appendJsonString(messages_json, tc.id);
                messages_json += ",\"type\":\"function\",\"function\":{\"name\":";
                json::appendJsonString(messages_json, tc.name);
                messages_json += ",\"arguments\":";
                json::appendJsonString(messages_json, tc.arguments_json);
                messages_json += "}}";
            }
            messages_json += "]";
        }
        if (!message.tool_call_id.empty()) {
            messages_json += ",\"tool_call_id\":";
            json::appendJsonString(messages_json, message.tool_call_id);
        }
        messages_json += "}";
    }
    messages_json += "]";
    member("messages", messages_json);

    std::string tools_json = "[";
    first = true;
    for (const ToolDefinition& tool : request.tools) {
        if (!first) tools_json += ",";
        first = false;
        tools_json += "{\"type\":\"function\",\"function\":{\"name\":";
        json::appendJsonString(tools_json, tool.name);
        tools_json += ",\"description\":";
        json::appendJsonString(tools_json, tool.description);
        tools_json += ",\"parameters\":";
        tools_json += tool.parameters_json.empty() ? "{}" : tool.parameters_json;
        tools_json += "}}";
    }
    tools_json += "]";
    member("tools", tools_json);

    std::string parameters = "{\"max_tokens\":" + std::to_string(request.max_tokens) + "}";
    member("parameters", parameters);

    std::string last_user_text;
    for (auto it = request.messages.rbegin(); it != request.messages.rend(); ++it) {
        if (it->role == "user") {
            last_user_text = it->content;
            break;
        }
    }

    std::string model_config = "{\"key\":";
    json::appendJsonString(model_config, request.model);
    model_config += ",\"is_reasoning\":";
    model_config += request.is_reasoning ? "true" : "false";
    model_config += ",\"max_output_tokens\":32768,\"source\":\"system\"}";

    std::string chat_context = "{\"chatPrompt\":\"\",\"imageUrls\":null,\"extra\":{\"context\":[],\"modelConfig\":{\"key\":";
    json::appendJsonString(chat_context, request.model);
    chat_context += ",\"is_reasoning\":";
    chat_context += request.is_reasoning ? "true" : "false";
    chat_context += "},\"originalContent\":";
    json::appendJsonString(chat_context, last_user_text);
    chat_context += "},\"features\":[],\"text\":";
    json::appendJsonString(chat_context, last_user_text);
    chat_context += "}";
    member("chat_context", chat_context);
    member("model_config", model_config);

    std::string business = "{\"product\":\"cli\",\"version\":\"1.0.0\",\"type\":\"agent\",\"stage\":\"start\",\"id\":";
    json::appendJsonString(business, randomUuid());
    business += ",\"name\":";
    json::appendJsonString(business, last_user_text.substr(0, 30));
    business += ",\"begin_at\":" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count()) + "}";
    member("business", business);

    out += "}";
    return out;
}

// Routes streamed content around inline thinking tags (<thinking>, <think>,
// <reasoning>, <thought>): text outside tags is user text, inside is reasoning.
class ThinkingFilter {
public:
    // Returns segments as (is_reasoning, text) pairs; holds back trailing
    // partial-tag bytes until more input or finalize().
    std::vector<std::pair<bool, std::string>> process(std::string_view chunk) {
        buffer_ += chunk;
        return drain(false);
    }

    std::vector<std::pair<bool, std::string>> finalize() {
        return drain(true);
    }

private:
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 4> tags{{
        {"<thinking>", "</thinking>"},
        {"<think>", "</think>"},
        {"<reasoning>", "</reasoning>"},
        {"<thought>", "</thought>"},
    }};

    std::string buffer_;
    bool in_thinking_ = false;
    bool extracted_ = false;
    std::string_view active_close_ = "</thinking>";

    static std::size_t trailingTagPrefix(const std::string& text, std::string_view tag) {
        const std::size_t max_len = std::min(text.size(), tag.size() - 1);
        for (std::size_t len = max_len; len > 0; --len) {
            if (text.compare(text.size() - len, len, tag.data(), len) == 0) return len;
        }
        return 0;
    }

    std::vector<std::pair<bool, std::string>> drain(bool flush_all) {
        std::vector<std::pair<bool, std::string>> out;
        while (!buffer_.empty()) {
            if (!in_thinking_ && !extracted_) {
                std::size_t best = std::string::npos;
                std::string_view open;
                for (const auto& [o, c] : tags) {
                    const std::size_t pos = buffer_.find(o);
                    if (pos != std::string::npos && pos < best) {
                        best = pos;
                        open = o;
                        active_close_ = c;
                    }
                }
                if (best != std::string::npos) {
                    if (best > 0) out.emplace_back(false, buffer_.substr(0, best));
                    buffer_.erase(0, best + open.size());
                    in_thinking_ = true;
                    continue;
                }
                if (flush_all) {
                    out.emplace_back(false, buffer_);
                    buffer_.clear();
                    break;
                }
                std::size_t hold = 0;
                for (const auto& [o, c] : tags) hold = std::max(hold, trailingTagPrefix(buffer_, o));
                const std::size_t safe = buffer_.size() - hold;
                if (safe > 0) {
                    out.emplace_back(false, buffer_.substr(0, safe));
                    buffer_.erase(0, safe);
                }
                break;
            }
            if (in_thinking_) {
                const std::size_t end = buffer_.find(active_close_);
                if (end != std::string::npos) {
                    if (end > 0) out.emplace_back(true, buffer_.substr(0, end));
                    buffer_.erase(0, end + active_close_.size());
                    in_thinking_ = false;
                    extracted_ = true;
                    if (buffer_.rfind("\n\n", 0) == 0) buffer_.erase(0, 2);
                    continue;
                }
                if (flush_all) {
                    out.emplace_back(true, buffer_);
                    buffer_.clear();
                    break;
                }
                const std::size_t hold = trailingTagPrefix(buffer_, active_close_);
                const std::size_t safe = buffer_.size() - hold;
                if (safe > 0) {
                    out.emplace_back(true, buffer_.substr(0, safe));
                    buffer_.erase(0, safe);
                }
                break;
            }
            // thinking already extracted: everything left is plain text
            out.emplace_back(false, buffer_);
            buffer_.clear();
            break;
        }
        return out;
    }
};

struct CredentialsCache {
    std::mutex mutex;
    std::map<std::string, Credentials> entries;
};

CredentialsCache& credentialsCache() {
    static CredentialsCache cache;
    return cache;
}

std::int64_t nowUnix() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

}  // namespace

std::string encodeBody(std::string_view plaintext) {
    static constexpr std::string_view custom_alphabet = "_doRTgHZBKcGVjlvpC,@aFSx#DPuNJme&i*MzLOEn)sUrthbf%Y^w.(kIQyXqWA!";
    static constexpr std::string_view std_alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const std::string std64 = base64Encode(plaintext);
    const std::size_t n = std64.size();
    const std::size_t a = n / 3;
    const std::string rearranged = std64.substr(n - a) + std64.substr(a, n - 2 * a) + std64.substr(0, a);
    std::string out;
    out.reserve(n);
    for (const char c : rearranged) {
        if (c == '=') {
            out += '$';
            continue;
        }
        const std::size_t idx = std_alphabet.find(c);
        out += idx != std::string_view::npos ? custom_alphabet[idx] : c;
    }
    return out;
}

std::expected<Credentials, std::string> credentialsFromPat(const std::string& pat, std::stop_token stop_token) {
    {
        std::lock_guard lock(credentialsCache().mutex);
        const auto it = credentialsCache().entries.find(pat);
        if (it != credentialsCache().entries.end() && it->second.expires_at_unix - 300 > nowUnix()) return it->second;
    }

    std::string body = "{\"personal_token\":";
    json::appendJsonString(body, pat);
    body += "}";
    const std::array<std::string, 4> exchange_headers{
        "Content-Type: application/json",
        "Accept: application/json",
        "User-Agent: microcodex",
        "Cosy-Version: 1.0.1",
    };
    const HttpRequest exchange_request{
        .method = HttpMethod::Post,
        .url = kExchangeUrl,
        .headers = exchange_headers,
        .body = body,
        .idle_timeout_seconds = 20,
        .total_timeout_seconds = 30,
        .maximum_response_bytes = 256 * 1024,
        .stop_token = stop_token,
    };
    auto exchange_response = performHttpRequest(exchange_request);
    if (!exchange_response) return std::unexpected("qoder PAT exchange: " + exchange_response.error());
    if (exchange_response->status != 200) {
        return std::unexpected("qoder PAT exchange failed: HTTP " + std::to_string(exchange_response->status) + " " +
                               exchange_response->body.substr(0, 200));
    }

    auto token = json::jsonStringMember(exchange_response->body, "token");
    if (!token || !*token) return std::unexpected("qoder PAT exchange returned no token");
    Credentials credentials;
    credentials.access_token = **token;
    if (auto refresh = json::jsonStringMember(exchange_response->body, "refresh_token"); refresh && *refresh) {
        credentials.refresh_token = **refresh;
    }
    if (auto expires_in = json::scalarMember(exchange_response->body, "expires_in"); expires_in) {
        try {
            credentials.expires_at_unix = nowUnix() + std::stoll(std::string(*expires_in)) / 1000;
        } catch (...) {
            credentials.expires_at_unix = nowUnix() + 86400;
        }
    } else {
        credentials.expires_at_unix = nowUnix() + 86400;
    }

    const std::string auth_header = "Authorization: Bearer " + credentials.access_token;
    const std::array<std::string, 4> userinfo_headers{
        auth_header,
        "Accept: application/json",
        "User-Agent: microcodex",
        "Cosy-Version: 1.0.1",
    };
    const HttpRequest userinfo_request{
        .method = HttpMethod::Get,
        .url = kUserinfoUrl,
        .headers = userinfo_headers,
        .body = {},
        .idle_timeout_seconds = 20,
        .total_timeout_seconds = 30,
        .maximum_response_bytes = 256 * 1024,
        .stop_token = stop_token,
    };
    auto userinfo_response = performHttpRequest(userinfo_request);
    if (userinfo_response && userinfo_response->status == 200) {
        if (auto id = json::jsonStringMember(userinfo_response->body, "id"); id && *id) credentials.user_id = **id;
        if (auto email = json::jsonStringMember(userinfo_response->body, "email"); email && *email) credentials.email = **email;
        if (auto name = json::jsonStringMember(userinfo_response->body, "name"); name && *name) credentials.name = **name;
        if (credentials.name.empty()) {
            if (auto username = json::jsonStringMember(userinfo_response->body, "username"); username && *username) {
                credentials.name = **username;
            }
        }
    }
    if (credentials.user_id.empty()) credentials.user_id = "qoder-user";

    std::lock_guard lock(credentialsCache().mutex);
    credentialsCache().entries[pat] = credentials;
    return credentials;
}

std::expected<void, std::string> chat(const Credentials& credentials,
                                      const ChatRequest& request,
                                      const StreamHandler& handler,
                                      std::stop_token stop_token) {
    const CosySession session = buildCosySession(credentials);
    const std::string raw_body = buildChatBody(request, credentials);
    const std::string encoded = encodeBody(raw_body);
    const std::vector<std::string> headers = cosyHeaders(session, encoded, std::string(kChatUrl), request.model);

    struct StreamState {
        std::string buffer;
        const StreamHandler* handler;
        bool aborted = false;
        std::string error;
        std::map<int, ChatMessage::ToolCall> pending_calls;
        ThinkingFilter filter;
    } state;
    state.handler = &handler;

    auto process_line = [&](const std::string& line) -> bool {
        if (line.rfind("data:", 0) != 0) return true;
        std::string_view data = std::string_view(line).substr(5);
        while (!data.empty() && (data.front() == ' ')) data.remove_prefix(1);
        if (data.empty() || data == "[DONE]") return true;

        auto envelope_body = json::scalarMember(data, "statusCodeValue");
        if (envelope_body && *envelope_body != "200" && !data.empty()) {
            // Non-200 envelopes carry an error body string.
            if (auto status = json::scalarMember(data, "statusCodeValue"); status) {
                auto body_member = json::jsonStringMember(data, "body");
                StreamEvent event{StreamEvent::Type::error, "upstream status " + std::string(*status) + ": " +
                                    (body_member && *body_member ? **body_member : "")};
                handler(event);
                return false;
            }
        }
        auto body_value = json::jsonStringMember(data, "body");
        if (!body_value || !*body_value || **body_value == "[DONE]") return true;
        const std::string& chunk = **body_value;

        StreamEvent usage_event{StreamEvent::Type::usage, ""};
        bool have_usage = false;
        if (auto usage = json::findJsonMember(chunk, "usage"); usage && *usage) {
            if (auto pt = json::scalarMember(**usage, "prompt_tokens"); pt) {
                try { usage_event.input_tokens = std::stol(std::string(*pt)); } catch (...) {}
                have_usage = true;
            }
            if (auto ct = json::scalarMember(**usage, "completion_tokens"); ct) {
                try { usage_event.output_tokens = std::stol(std::string(*ct)); } catch (...) {}
                have_usage = true;
            }
        }
        if (have_usage && !handler(usage_event)) return false;

        auto choices = json::findJsonMember(chunk, "choices");
        if (!choices || !*choices) return true;
        auto elements = json::jsonArrayElements(**choices);
        if (!elements || elements->empty()) return true;
        const std::string_view first_choice = elements->front();

        if (auto finish = json::scalarMember(first_choice, "finish_reason"); finish && *finish != "null") {
            StreamEvent event{StreamEvent::Type::done, ""};
            event.finish_reason = std::string(*finish);
            if (!handler(event)) return false;
        }

        auto delta = json::findJsonMember(first_choice, "delta");
        if (!delta || !*delta) return true;

        if (auto reasoning = json::jsonStringMember(**delta, "reasoning_content"); reasoning && *reasoning && !(**reasoning).empty()) {
            StreamEvent event{StreamEvent::Type::reasoning_delta, **reasoning};
            if (!handler(event)) return false;
        }
        if (auto content = json::jsonStringMember(**delta, "content"); content && *content && !(**content).empty()) {
            for (const auto& [is_reasoning, segment] : state.filter.process(**content)) {
                StreamEvent event{is_reasoning ? StreamEvent::Type::reasoning_delta : StreamEvent::Type::text_delta, segment};
                if (!handler(event)) return false;
            }
        }

        auto tool_calls_member = json::findJsonMember(**delta, "tool_calls");
        if (!tool_calls_member || !*tool_calls_member) return true;
        auto tool_call_elements = json::jsonArrayElements(**tool_calls_member);
        if (!tool_call_elements) return true;
        for (const std::string_view tc_json : *tool_call_elements) {
            int index = 0;
            if (auto idx = json::scalarMember(tc_json, "index"); idx) {
                try { index = std::stoi(std::string(*idx)); } catch (...) {}
            }
            auto& pending = state.pending_calls[index];
            if (auto id = json::jsonStringMember(tc_json, "id"); id && *id && !(**id).empty()) pending.id = **id;
            if (auto function = json::findJsonMember(tc_json, "function"); function && *function) {
                if (auto name = json::jsonStringMember(**function, "name"); name && *name) pending.name = **name;
                if (auto args = json::jsonStringMember(**function, "arguments"); args && *args) pending.arguments_json += **args;
            }
        }
        return true;
    };

    // performHttpRequest streams chunks through the handler. Because the
    // line processor needs stateful tool-call accumulation, do the simplest
    // correct thing: buffer everything, then process after completion.
    const HttpRequest http_request{
        .method = HttpMethod::Post,
        .url = kChatUrl,
        .headers = headers,
        .body = encoded,
        .idle_timeout_seconds = 60,
        .total_timeout_seconds = 600,
        .maximum_response_bytes = 16 * 1024 * 1024,
        .stop_token = stop_token,
    };
    auto response = performHttpRequest(http_request);
    if (!response) return std::unexpected("qoder chat: " + response.error());
    if (response->status != 200) {
        return std::unexpected("qoder chat failed: HTTP " + std::to_string(response->status) + " " + response->body.substr(0, 200));
    }

    std::string remaining = response->body;
    std::size_t pos;
    bool ok = true;
    while ((pos = remaining.find('\n')) != std::string::npos) {
        std::string line = remaining.substr(0, pos);
        remaining.erase(0, pos + 1);
        while (!line.empty() && (line.back() == '\r')) line.pop_back();
        if (line.empty()) continue;
        if (!process_line(line)) {
            ok = false;
            break;
        }
    }
    if (ok && !remaining.empty()) {
        while (!remaining.empty() && remaining.back() == '\r') remaining.pop_back();
        process_line(remaining);
    }

    for (const auto& [is_reasoning, segment] : state.filter.finalize()) {
        StreamEvent event{is_reasoning ? StreamEvent::Type::reasoning_delta : StreamEvent::Type::text_delta, segment};
        if (!handler(event)) break;
    }

    // Flush accumulated tool calls once their arguments complete.
    for (auto& [index, pending] : state.pending_calls) {
        if (pending.name.empty()) continue;
        StreamEvent event{StreamEvent::Type::tool_call, ""};
        event.tool_call = pending;
        if (!handler(event)) break;
    }

    StreamEvent done{StreamEvent::Type::done, ""};
    handler(done);
    return {};
}

}  // namespace microcodex::qoder
