#pragma once

#include <condition_variable>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace microcodex {
class ToolBase;

struct UserQuestionRequest {
    std::uint64_t id = 0;
    std::string question;
    std::vector<std::string> options;
};

// One-way interactive-question broker shared by the question tool worker and
// the terminal UI. The tool blocks while the UI owns all terminal input.
class UserQuestionBroker {
public:
    std::uint64_t ask(std::string question, std::vector<std::string> options);
    std::optional<UserQuestionRequest> pending();
    void answer(std::uint64_t id, std::string value);
    std::expected<std::string, std::string> wait(std::uint64_t id, std::stop_token stop_token);
    void setInteractive(bool value);
    bool interactive() const;

private:
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::optional<UserQuestionRequest> pending_;
    std::uint64_t answered_id_ = 0;
    std::string answer_;
    std::uint64_t next_id_ = 1;
    bool interactive_ = false;
};

UserQuestionBroker& userQuestionBroker();
std::shared_ptr<const ToolBase> makeQuestionTool();

}  // namespace microcodex
