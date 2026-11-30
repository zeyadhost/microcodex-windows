#include "question.h"

#include "json.h"
#include "tool.h"

#include <chrono>
#include <mutex>

using namespace std::chrono_literals;

namespace microcodex {

std::uint64_t UserQuestionBroker::ask(std::string question, std::vector<std::string> options) {
    std::lock_guard lock(mutex_);
    const std::uint64_t id = next_id_++;
    pending_ = UserQuestionRequest{id, std::move(question), std::move(options)};
    return id;
}

std::optional<UserQuestionRequest> UserQuestionBroker::pending() {
    std::lock_guard lock(mutex_);
    return pending_;
}

void UserQuestionBroker::answer(const std::uint64_t id, std::string value) {
    {
        std::lock_guard lock(mutex_);
        if (!pending_ || pending_->id != id) return;
        answered_id_ = id;
        answer_ = std::move(value);
        pending_.reset();
    }
    condition_.notify_all();
}

std::expected<std::string, std::string> UserQuestionBroker::wait(const std::uint64_t id,
                                                                 const std::stop_token stop_token) {
    std::unique_lock lock(mutex_);
    while (answered_id_ != id) {
        if (stop_token.stop_requested()) {
            if (pending_ && pending_->id == id) pending_.reset();
            return std::unexpected("Question interrupted");
        }
        condition_.wait_for(lock, 50ms);
    }
    return answer_;
}

void UserQuestionBroker::setInteractive(const bool value) {
    std::lock_guard lock(mutex_);
    interactive_ = value;
}

bool UserQuestionBroker::interactive() const {
    std::lock_guard lock(mutex_);
    return interactive_;
}

UserQuestionBroker& userQuestionBroker() {
    static UserQuestionBroker broker;
    return broker;
}

class QuestionTool final : public ToolBase {
public:
    std::string_view name() const override { return "ask_user_question"; }

    std::optional<std::chrono::seconds> timeout() const override { return std::chrono::seconds(0); }

    std::string toJsonString() const override {
        return detail::toolJsonString({
            .name = name(),
            .description = "Ask the user a blocking question when a decision or missing requirement cannot be inferred. Provide two to four concise options when useful.",
            .parameters = R"({"type":"object","properties":{"question":{"type":"string"},"options":{"type":"array","items":{"type":"string"},"minItems":2,"maxItems":4}},"required":["question"],"additionalProperties":false})",
        });
    }

    std::expected<ToolResult, std::string> executeJson(const std::string_view arguments,
                                                       const std::stop_token stop_token) const override {
        static std::mutex question_mutex;
        const std::lock_guard question_lock(question_mutex);
        if (!userQuestionBroker().interactive()) return std::unexpected("User questions are unavailable outside the interactive terminal");
        ToolArguments parsed(arguments);
        auto question = parsed.string("question");
        if (!question) return std::unexpected(question.error());
        std::vector<std::string> options;
        if (auto raw = json::findJsonMember(arguments, "options"); raw && raw->has_value()) {
            auto elements = json::jsonArrayElements(**raw);
            if (!elements) return std::unexpected(elements.error());
            for (const std::string_view element : *elements) {
                auto value = json::string(element);
                if (!value) return std::unexpected(value.error());
                options.push_back(*value);
            }
        }
        const std::uint64_t id = userQuestionBroker().ask(*question, std::move(options));
        auto answer = userQuestionBroker().wait(id, stop_token);
        if (!answer) return std::unexpected(answer.error());
        return ToolResult{"User answer: " + *answer, {}};
    }
};

std::shared_ptr<const ToolBase> makeQuestionTool() { return std::make_shared<QuestionTool>(); }

}  // namespace microcodex
