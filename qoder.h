// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

// Native Qoder provider backend. Implements Qoder's upstream protocol
// directly: PAT -> job token exchange, COSY request signing (AES-128-CBC
// identity wrapped in RSA-PKCS1v1.5, MD5 signature), the custom base64
// body encoding, and SSE chat with native tool calls. No translation
// layer: tool definitions and tool results are serialized in Qoder's own
// message format end to end.

#include <cstddef>
#include <expected>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace microcodex::qoder {

struct Credentials {
    std::string access_token;
    std::string refresh_token;
    std::string user_id;
    std::string email;
    std::string name;
    std::int64_t expires_at_unix = 0;
};

// Exchanges a personal access token (pt-...) for a short-lived job token
// and reads the account profile. Cached per process; re-exchanges when
// expired.
std::expected<Credentials, std::string> credentialsFromPat(const std::string& pat, std::stop_token stop_token);

struct ToolDefinition {
    std::string name;
    std::string description;
    std::string parameters_json;  // JSON schema object text
};

struct ChatMessage {
    std::string role;  // "user" | "assistant" | "tool" | "system"
    std::string content;
    // Assistant messages may carry native tool calls; tool messages carry
    // the matching tool_call_id.
    std::string tool_call_id;
    struct ToolCall {
        std::string id;
        std::string name;
        std::string arguments_json;
    };
    std::vector<ToolCall> tool_calls;
};

struct StreamEvent {
    enum class Type { text_delta, reasoning_delta, tool_call, usage, error, done };
    Type type;
    std::string text;  // delta text for text/reasoning
    ChatMessage::ToolCall tool_call;
    long input_tokens = 0;
    long output_tokens = 0;
    std::string finish_reason;
};

using StreamHandler = std::function<bool(const StreamEvent&)>;  // return false to abort

struct ChatRequest {
    std::string model;  // e.g. "lite", "ultimate", "performance"
    std::string system;
    std::vector<ChatMessage> messages;
    std::vector<ToolDefinition> tools;
    long max_tokens = 32768;
    bool is_reasoning = false;
    std::string session_id;  // empty -> derived
};

// Performs one streaming chat request. Events are delivered through the
// handler as SSE chunks arrive. Returns an error string on transport or
// protocol failure.
std::expected<void, std::string> chat(const Credentials& credentials,
                                      const ChatRequest& request,
                                      const StreamHandler& handler,
                                      std::stop_token stop_token);

// Exposed for tests: the custom base64-variant body encoding.
std::string encodeBody(std::string_view plaintext);

}  // namespace microcodex::qoder
