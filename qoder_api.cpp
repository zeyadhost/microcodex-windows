// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "qoder_api.h"

#include <array>
#include <chrono>
#include <thread>

#include "json.h"

namespace microcodex {
namespace {

const std::array<QoderModelInfo, 14> kQoderModels{{
    {"auto", "Qoder Auto", true},
    {"ultimate", "Qoder Ultimate", true},
    {"performance", "Qoder Performance", true},
    {"efficient", "Qoder Efficient", false},
    {"lite", "Qoder Lite", false},
    {"qmodel_preview", "Qwen3.8 Max Preview (Qoder)", true},
    {"qmodel", "Qwen3.7 Plus (Qoder)", true},
    {"qmodel_latest", "Qwen3.7 Max (Qoder)", true},
    {"dmodel", "DeepSeek V4 Pro (Qoder)", true},
    {"dfmodel", "DeepSeek V4 Flash (Qoder)", true},
    {"gm51model", "GLM 5.2 (Qoder)", true},
    {"kmodel_latest", "Kimi K3 (Qoder)", false},
    {"kmodel", "Kimi K2.7 Code (Qoder)", false},
    {"mmodel", "MiniMax M3 (Qoder)", false},
}};

bool modelReasoning(const std::string& model) {
    for (const QoderModelInfo& info : kQoderModels) {
        if (info.id == model) return info.reasoning;
    }
    return true;
}

std::string makeTurnId(std::size_t turn_number) {
    return "qoder-turn-" + std::to_string(turn_number);
}

}  // namespace

std::span<const QoderModelInfo> qoderModelCatalog() {
    return kQoderModels;
}

QoderApi::QoderApi(QoderApiConfig config) : config_(std::move(config)) {}

QoderApi::QoderApi(QoderApiConfig config, CodexEventEmitter& events) : config_(std::move(config)), events_(&events) {}

void QoderApi::emitEvent(const CodexEvent& event) const noexcept {
    if (events_ != nullptr) events_->emit(event);
}

void QoderApi::interrupt() noexcept {
    std::lock_guard lock(turn_mutex_);
    if (active_turn_stop_) active_turn_stop_->request_stop();
}

void QoderApi::shutdown() noexcept {
    std::lock_guard lock(turn_mutex_);
    shutdown_requested_ = true;
    if (active_turn_stop_) active_turn_stop_->request_stop();
}

bool QoderApi::turnInProgress() const noexcept {
    std::lock_guard lock(turn_mutex_);
    return turn_running_;
}

std::string QoderApi::model() const {
    return config_.model;
}

std::expected<void, std::string> QoderApi::setModel(std::string model) {
    bool known = false;
    for (const QoderModelInfo& info : kQoderModels) {
        if (info.id == model) {
            known = true;
            break;
        }
    }
    if (!known) return std::unexpected("unknown Qoder model '" + model + "'");
    std::lock_guard lock(turn_mutex_);
    if (turn_running_) return std::unexpected("cannot change model during a turn");
    config_.model = std::move(model);
    return {};
}

std::vector<QoderApi::ToolExecutionResult> QoderApi::executeToolCalls(const std::vector<qoder::ChatMessage::ToolCall>& calls,
                                                                      const std::stop_token stop_token,
                                                                      const std::string_view turn_id) const {
    // One worker thread per call: Qoder emits all of a round's tool calls in
    // a single assistant message, so independent calls run in parallel.
    // Results stay in call order regardless of completion order.
    std::vector<ToolExecutionResult> results(calls.size());
    std::vector<std::thread> workers;
    workers.reserve(calls.size());

    for (std::size_t index = 0; index < calls.size(); ++index) {
        results[index].call = calls[index];
    }

    auto run_one = [&](std::size_t index) {
        ToolExecutionResult& result = results[index];
        const qoder::ChatMessage::ToolCall& call = result.call;
        if (stop_token.stop_requested()) {
            result.output = "Tool execution interrupted";
            return;
        }

        emitEvent(CodexEvent{CodexEventType::ToolStarted, std::string(turn_id), call.id, call.name, call.arguments_json, nullptr, true});

        const ToolBase* tool = nullptr;
        for (const auto& candidate : config_.tools) {
            if (candidate->name() == call.name) {
                tool = candidate.get();
                break;
            }
        }
        if (tool == nullptr) {
            result.output = "Unknown tool '" + call.name + "'";
            emitEvent(CodexEvent{CodexEventType::ToolFinished, std::string(turn_id), call.id, call.name, result.output, nullptr, false});
            return;
        }

        auto execution = tool->executeJson(call.arguments_json, stop_token);
        std::string output;
        bool succeeded = false;
        if (execution) {
            output = std::move(execution->output);
            succeeded = true;
        } else {
            output = execution.error();
        }
        if (output.size() > config_.maximum_tool_output_bytes) {
            output.resize(config_.maximum_tool_output_bytes);
            output += "\n[output truncated]";
        }
        result.output = output;
        result.succeeded = succeeded;
        emitEvent(CodexEvent{CodexEventType::ToolFinished, std::string(turn_id), call.id, call.name, output, nullptr, succeeded});
    };

    for (std::size_t index = 0; index < calls.size(); ++index) {
        workers.emplace_back(run_one, index);
    }
    for (std::thread& worker : workers) {
        if (worker.joinable()) worker.join();
    }
    return results;
}

std::expected<CodexApiResponse, std::string> QoderApi::sendUserMessage(const std::string_view message) {
    {
        std::lock_guard lock(turn_mutex_);
        if (shutdown_requested_) return std::unexpected("agent is shut down");
        if (turn_running_) return std::unexpected("a turn is already running");
        turn_running_ = true;
        active_turn_stop_.emplace();
    }
    struct TurnGuard {
        std::mutex& mutex;
        bool& running;
        std::optional<std::stop_source>& stop;
        ~TurnGuard() {
            std::lock_guard lock(mutex);
            running = false;
            stop.reset();
        }
    } guard{turn_mutex_, turn_running_, active_turn_stop_};

    const std::stop_token stop_token = active_turn_stop_->get_token();
    ++turn_number_;
    const std::string turn_id = makeTurnId(turn_number_);
    emitEvent(CodexEvent{CodexEventType::TurnStarted, turn_id, {}, {}, {}, nullptr, true});

    if (!credentials_) {
        auto credentials = qoder::credentialsFromPat(config_.personal_access_token, stop_token);
        if (!credentials) {
            emitEvent(CodexEvent{CodexEventType::Error, turn_id, {}, {}, credentials.error(), nullptr, false});
            return std::unexpected(credentials.error());
        }
        credentials_ = std::move(*credentials);
    }

    qoder::ChatMessage user_message;
    user_message.role = "user";
    user_message.content = std::string(message);
    messages_.push_back(std::move(user_message));

    std::vector<qoder::ToolDefinition> tool_definitions;
    tool_definitions.reserve(config_.tools.size());
    for (const auto& tool : config_.tools) {
        const std::string flat = tool->toJsonString();
        qoder::ToolDefinition definition;
        if (auto name = json::jsonStringMember(flat, "name"); name && *name) definition.name = **name;
        if (auto description = json::jsonStringMember(flat, "description"); description && *description) {
            definition.description = **description;
        }
        if (auto parameters = json::findJsonMember(flat, "parameters"); parameters && *parameters) {
            definition.parameters_json = std::string(**parameters);
        }
        if (!definition.name.empty()) tool_definitions.push_back(std::move(definition));
    }

    CodexApiResponse final_response;
    std::size_t rounds = 0;

    while (rounds < config_.maximum_tool_rounds) {
        if (stop_token.stop_requested()) {
            emitEvent(CodexEvent{CodexEventType::TurnInterrupted, turn_id, {}, {}, "interrupted", nullptr, false});
            return std::unexpected("turn interrupted");
        }

        qoder::ChatRequest request;
        request.model = config_.model;
        request.system = config_.instructions;
        if (!config_.user_instructions.empty()) {
            if (!request.system.empty()) request.system += "\n\n";
            request.system += config_.user_instructions;
        }
        request.messages = messages_;
        request.tools = tool_definitions;
        request.is_reasoning = modelReasoning(config_.model);

        std::string assistant_text;
        std::vector<qoder::ChatMessage::ToolCall> calls;
        std::string stream_error;
        long input_tokens = 0;
        long output_tokens = 0;

        auto handler = [&](const qoder::StreamEvent& event) -> bool {
            switch (event.type) {
                case qoder::StreamEvent::Type::text_delta:
                    assistant_text += event.text;
                    emitEvent(CodexEvent{CodexEventType::TextDelta, turn_id, {}, {}, event.text, nullptr, true});
                    break;
                case qoder::StreamEvent::Type::reasoning_delta:
                    // Reasoning is not user-visible text: emitting it as a
                    // delta would leak the model's thinking monologue into
                    // the transcript.
                    break;
                case qoder::StreamEvent::Type::tool_call:
                    calls.push_back(event.tool_call);
                    break;
                case qoder::StreamEvent::Type::usage:
                    input_tokens = event.input_tokens;
                    output_tokens = event.output_tokens;
                    (void)output_tokens;
                    break;
                case qoder::StreamEvent::Type::error:
                    stream_error = event.text;
                    return false;
                case qoder::StreamEvent::Type::done:
                    break;
            }
            return !stop_token.stop_requested();
        };

        auto chat_result = qoder::chat(*credentials_, request, handler, stop_token);
        if (!chat_result) {
            // A 401/403 likely means the job token expired; re-exchange once.
            if (chat_result.error().find("401") != std::string::npos || chat_result.error().find("403") != std::string::npos) {
                credentials_.reset();
                auto fresh = qoder::credentialsFromPat(config_.personal_access_token, stop_token);
                if (fresh) {
                    credentials_ = std::move(*fresh);
                    continue;
                }
            }
            emitEvent(CodexEvent{CodexEventType::Error, turn_id, {}, {}, chat_result.error(), nullptr, false});
            return std::unexpected(chat_result.error());
        }
        if (!stream_error.empty()) {
            emitEvent(CodexEvent{CodexEventType::Error, turn_id, {}, {}, stream_error, nullptr, false});
            return std::unexpected(stream_error);
        }

        final_response.input_tokens = static_cast<std::size_t>(input_tokens);

        qoder::ChatMessage assistant_message;
        assistant_message.role = "assistant";
        assistant_message.content = assistant_text;
        assistant_message.tool_calls = calls;
        messages_.push_back(std::move(assistant_message));

        if (calls.empty()) {
            final_response.text = assistant_text;
            emitEvent(CodexEvent{CodexEventType::TurnCompleted, turn_id, {}, {}, assistant_text, nullptr, true});
            return final_response;
        }

        ++rounds;
        auto results = executeToolCalls(calls, stop_token, turn_id);
        for (const ToolExecutionResult& result : results) {
            qoder::ChatMessage tool_message;
            tool_message.role = "tool";
            tool_message.tool_call_id = result.call.id;
            tool_message.content = result.output;
            messages_.push_back(std::move(tool_message));
        }
    }

    emitEvent(CodexEvent{CodexEventType::Error, turn_id, {}, {}, "tool round limit reached", nullptr, false});
    return std::unexpected("tool round limit reached");
}

std::expected<void, std::string> QoderApi::initializeConversation() {
    return {};
}

std::expected<std::vector<SavedTurn>, std::string> QoderApi::readHistoryBefore(std::size_t, std::size_t) const {
    return std::vector<SavedTurn>{};
}

std::size_t QoderApi::savedTurnCount() const {
    return turn_number_;
}

std::expected<void, std::string> QoderApi::resetConversation() {
    std::lock_guard lock(turn_mutex_);
    if (turn_running_) return std::unexpected("cannot reset during a turn");
    messages_.clear();
    turn_number_ = 0;
    return {};
}

std::expected<CodexApiStatus, std::string> QoderApi::status() const {
    CodexApiStatus status;
    status.model = config_.model;
    status.reasoning_effort = config_.reasoning_effort;
    status.saved_turns = turn_number_;
    std::size_t bytes = 0;
    for (const qoder::ChatMessage& message : messages_) bytes += message.content.size();
    status.context_tokens = bytes / 4;
    status.context_limit_tokens = 1'000'000;
    status.compact_at_tokens = 0;
    status.compaction_pending = false;
    for (const QoderModelInfo& info : kQoderModels) status.models.push_back(std::string(info.id));
    return status;
}

std::expected<void, std::string> QoderApi::setReasoningEffort(std::string effort) {
    std::lock_guard lock(turn_mutex_);
    if (turn_running_) return std::unexpected("cannot change effort during a turn");
    config_.reasoning_effort = std::move(effort);
    return {};
}

std::optional<std::string> QoderApi::conversationId() const {
    return std::nullopt;
}

std::string QoderApi::reasoningEffort() const {
    return config_.reasoning_effort;
}

}  // namespace microcodex
