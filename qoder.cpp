// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "qoder.h"

#include "http.h"
#include "json.h"

#include <bearssl_block.h>
#include <bearssl_hash.h>
#include <bearssl_rsa.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <random>
#include <string_view>
#include <vector>

namespace microcodex::qoder {
namespace {

constexpr std::string_view kExchangeUrl = "https://openapi.qoder.sh/api/v1/jobToken/exchange";
constexpr std::string_view kUserinfoUrl = "https://openapi.qoder.sh/api/v1/userinfo";
constexpr std::string_view kChatUrl =
    "https://api3.qoder.sh/algo/api/v2/service/pro/sse/agent_chat_generation?FetchKeys=llm_model_result&AgentId=agent_common&Encode=1";
constexpr std::string_view kCosyVersion = "1.1.75";
constexpr std::string_view kCosyClientType = "5";
constexpr std::string_view kUserType = "personal_professional_trial";
constexpr std::string_view kRsaPublicKeyPem = R"(-----BEGIN PUBLIC KEY-----
MIGfMA0GCSqGSIb3DQEBAQUAA4GNADCBiQKBgQDA8iMH5c02LilrsERw9t6Pv5Nc
4k6Pz1EaDicBMpdpxKduSZu5OANqUq8er4GM95omAGIOPOh+Nx0spthYA2BqGz+l
6HRkPJ7S236FZz73In/KVuLnwI8JJ2CbuJap8kvheCCZpmAWpb/cPx/3Vr/J6I17
XcW+ML9FoCI6AOvOzwIDAQAB
-----END PUBLIC KEY-----
)";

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

template <typename Context, void (*Init)(Context*), void (*Update)(Context*, const void*, std::size_t), void (*Out)(const Context*, void*), std::size_t Size>
std::string hexDigestImpl(std::string_view input) {
    Context ctx{};
    Init(&ctx);
    Update(&ctx, input.data(), input.size());
    unsigned char digest[Size];
    Out(&ctx, digest);
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(Size * 2);
    for (std::size_t i = 0; i < Size; ++i) {
        out += hex[digest[i] >> 4];
        out += hex[digest[i] & 15];
    }
    return out;
}

void md5UpdateC(br_md5_context* c, const void* d, std::size_t n) { br_md5_update(c, d, n); }
void sha256UpdateC(br_sha256_context* c, const void* d, std::size_t n) { br_sha256_update(c, d, n); }
void md5OutC(const br_md5_context* c, void* out) { br_md5_out(c, out); }
void sha256OutC(const br_sha256_context* c, void* out) { br_sha256_out(c, out); }

std::string md5Hex(std::string_view input) {
    return hexDigestImpl<br_md5_context, br_md5_init, md5UpdateC, md5OutC, br_md5_SIZE>(input);
}
std::string sha256Hex(std::string_view input) {
    return hexDigestImpl<br_sha256_context, br_sha256_init, sha256UpdateC, sha256OutC, br_sha256_SIZE>(input);
}

std::string sha512Raw(std::string_view input) {
    br_sha512_context ctx{};
    br_sha512_init(&ctx);
    br_sha512_update(&ctx, input.data(), input.size());
    unsigned char digest[br_sha512_SIZE];
    br_sha512_out(&ctx, digest);
    return std::string(reinterpret_cast<char*>(digest), br_sha512_SIZE);
}

// AES-128-CBC with PKCS7 padding, key == iv (16 bytes), as the upstream
// protocol requires. BearSSL encrypts in place without padding, so the
// padding is applied manually.
std::string aes128CbcEncrypt(std::string_view plain, std::string_view key16) {
    const std::size_t padded = (plain.size() / 16 + 1) * 16;
    std::string buf(plain);
    const unsigned char pad = static_cast<unsigned char>(padded - plain.size());
    buf.append(pad, static_cast<char>(pad));
    br_aes_ct_cbcenc_keys ctx{};
    br_aes_ct_cbcenc_init(&ctx, key16.data(), 16);
    unsigned char iv[16];
    std::copy_n(key16.data(), 16, iv);
    br_aes_ct_cbcenc_run(&ctx, iv, buf.data(), buf.size());
    return buf;
}

std::vector<unsigned char> base64Decode(std::string_view input) {
    static const signed char table[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-2,-1,-1,
        -1,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1};
    std::vector<unsigned char> out;
    unsigned int acc = 0;
    int bits = 0;
    for (char c : input) {
        const signed char v = table[static_cast<unsigned char>(c)];
        if (v == -2) break;
        if (v < 0) continue;
        acc = (acc << 6) | static_cast<unsigned int>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<unsigned char>((acc >> bits) & 0xFF));
        }
    }
    return out;
}

// Minimal DER walkers sufficient for the fixed SubjectPublicKeyInfo.
struct DerTlv {
    unsigned char tag;
    const unsigned char* value;
    std::size_t length;
    const unsigned char* next;
};

DerTlv derRead(const unsigned char* p, const unsigned char* end) {
    DerTlv tlv{};
    if (p + 2 > end) return tlv;
    tlv.tag = p[0];
    std::size_t length = p[1];
    std::size_t header = 2;
    if (length & 0x80) {
        const std::size_t count = length & 0x7F;
        length = 0;
        for (std::size_t i = 0; i < count; ++i) length = (length << 8) | p[2 + i];
        header += count;
    }
    tlv.value = p + header;
    tlv.length = length;
    tlv.next = tlv.value + length;
    if (tlv.next > end) tlv.length = 0;
    return tlv;
}

struct ParsedKey {
    std::vector<unsigned char> storage;
    br_rsa_public_key key{};
    bool ok = false;
};

ParsedKey parseServerPublicKey() {
    ParsedKey out;
    std::string_view pem = kRsaPublicKeyPem;
    const std::size_t begin = pem.find('\n');
    const std::size_t end = pem.rfind("-----END");
    if (begin == std::string_view::npos || end == std::string_view::npos) return out;
    out.storage = base64Decode(pem.substr(begin + 1, end - begin - 1));
    const unsigned char* der = out.storage.data();
    const unsigned char* const derEnd = der + out.storage.size();
    DerTlv spki = derRead(der, derEnd);                      // SEQUENCE
    DerTlv algo = derRead(spki.value, derEnd);               // algorithm SEQUENCE
    DerTlv bits = derRead(algo.next, derEnd);                // BIT STRING
    if (spki.tag != 0x30 || bits.tag != 0x03 || bits.length < 9) return out;
    DerTlv inner = derRead(bits.value + 1, derEnd);          // RSAPublicKey SEQUENCE
    if (inner.tag != 0x30) return out;
    DerTlv modulus = derRead(inner.value, derEnd);
    DerTlv exponent = derRead(modulus.next, derEnd);
    if (modulus.tag != 0x02 || exponent.tag != 0x02) return out;
    // Integers are signed-positive: strip one leading zero byte if present.
    const unsigned char* n = modulus.value;
    std::size_t nlen = modulus.length;
    if (nlen > 1 && n[0] == 0) { ++n; --nlen; }
    out.key.n = const_cast<unsigned char*>(n);
    out.key.nlen = nlen;
    out.key.e = const_cast<unsigned char*>(exponent.value);
    out.key.elen = exponent.length;
    out.ok = true;
    return out;
}

std::string rsaPkcs1v15Encrypt(std::string_view plain) {
    static const ParsedKey parsed = parseServerPublicKey();
    if (!parsed.ok) return {};
    const std::size_t k = parsed.key.nlen;
    if (plain.size() + 11 > k) return {};
    std::string block(k, '\0');
    auto* em = reinterpret_cast<unsigned char*>(block.data());
    em[0] = 0x00;
    em[1] = 0x02;
    std::mt19937 rng{std::random_device{}()};
    const std::size_t psLen = k - plain.size() - 3;
    for (std::size_t i = 0; i < psLen; ++i) {
        unsigned char b = 0;
        while (b == 0) b = static_cast<unsigned char>(rng() & 0xFF);
        em[2 + i] = b;
    }
    em[2 + psLen] = 0x00;
    std::copy(plain.begin(), plain.end(), block.begin() + static_cast<std::ptrdiff_t>(3 + psLen));
    if (br_rsa_i31_public(em, k, &parsed.key) != 1) return {};
    return block;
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
    if (!exchange_response) return std::unexpected("qoder PAT exchange: " + exchange_response.error().message);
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
    if (!response) return std::unexpected("qoder chat: " + response.error().message);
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
