// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

// Native Qoder conversation engine. Owns the model/tool turn loop with
// conversation state in Qoder's native message format end to end — no
// Responses-format translation anywhere in the pipeline.

#include <cstddef>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "event-emitter.h"
#include "qoder.h"
#include "tool.h"

namespace microcodex {

struct QoderApiConfig {
    std::string personal_access_token;
    std::string model = "auto";
    std::string instructions;
    std::string user_instructions;
    long idle_timeout_seconds = 300;
    std::size_t maximum_tool_rounds = 128;
    std::size_t maximum_tool_output_bytes = std::size_t{64} * 1024;
    std::size_t tool_execution_timeout_seconds = 120;
    std::vector<std::shared_ptr<const ToolBase>> tools;
};

struct QoderApiResponse {
    std::string text;
    std::size_t input_tokens = 0;
    std::size_t output_tokens = 0;
    std::size_t tool_rounds = 0;
};

// Synchronous stateful Qoder conversation, mirroring CodexApi's usage
// shape: one worker thread calls sendUserMessage(); interrupt() may be
// called from another thread.
class QoderApi {
public:
    explicit QoderApi(QoderApiConfig config);
    QoderApi(QoderApiConfig config, CodexEventEmitter& events);
    ~QoderApi() = default;
    QoderApi(const QoderApi&) = delete;
    QoderApi& operator=(const QoderApi&) = delete;

    std::expected<QoderApiResponse, std::string> sendUserMessage(std::string_view message);

    void interrupt() noexcept;
    void shutdown() noexcept;
    [[nodiscard]] bool turnInProgress() const noexcept;
    [[nodiscard]] std::string model() const;
    std::expected<void, std::string> setModel(std::string model);

private:
    struct ToolExecutionResult {
        qoder::ChatMessage::ToolCall call;
        std::string output;
        bool succeeded = false;
    };

    std::vector<ToolExecutionResult> executeToolCalls(const std::vector<qoder::ChatMessage::ToolCall>& calls,
                                                      std::stop_token stop_token, std::string_view turn_id) const;
    void emitEvent(const CodexEvent& event) const noexcept;

    QoderApiConfig config_;
    CodexEventEmitter* events_ = nullptr;
    std::vector<qoder::ChatMessage> messages_;
    std::optional<qoder::Credentials> credentials_;
    std::size_t turn_number_ = 0;

    mutable std::mutex turn_mutex_;
    bool turn_running_ = false;
    bool shutdown_requested_ = false;
    std::optional<std::stop_source> active_turn_stop_;
};

// The Qoder model catalog: id, display name, whether it reasons.
struct QoderModelInfo {
    std::string_view id;
    std::string_view name;
    bool reasoning;
};
std::span<const QoderModelInfo> qoderModelCatalog();

}  // namespace microcodex
