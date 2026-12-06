// Standalone end-to-end test of the native Qoder backend.
// Usage: QODER_PAT=pt-... qoder-test.exe [model]

#include "../qoder.h"

#include <cstdlib>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    const char* pat = std::getenv("QODER_PAT");
    if (pat == nullptr || !*pat) {
        std::cerr << "QODER_PAT env var required\n";
        return 2;
    }
    const std::string model = argc > 1 ? argv[1] : "lite";

    auto credentials = microcodex::qoder::credentialsFromPat(pat, {});
    if (!credentials) {
        std::cerr << "auth failed: " << credentials.error() << "\n";
        return 1;
    }
    std::cout << "auth ok: uid=" << credentials->user_id.substr(0, 8) << "... email=" << credentials->email << "\n";

    microcodex::qoder::ChatRequest request;
    request.model = model;
    request.system = "You are a helpful assistant.";
    request.messages.push_back({"user", "What is the weather in Paris? Use the get_weather tool, then after receiving the result say DONE.", "", {}});
    request.tools.push_back({"get_weather", "Get weather for a city",
                             R"({"type":"object","properties":{"city":{"type":"string"}},"required":["city"]})"});
    request.max_tokens = 500;

    std::string text;
    int tool_calls = 0;
    auto handler = [&](const microcodex::qoder::StreamEvent& event) {
        switch (event.type) {
            case microcodex::qoder::StreamEvent::Type::text_delta:
                text += event.text;
                break;
            case microcodex::qoder::StreamEvent::Type::tool_call:
                ++tool_calls;
                std::cout << "TOOL CALL: " << event.tool_call.name << " id=" << event.tool_call.id
                          << " args=" << event.tool_call.arguments_json << "\n";
                break;
            case microcodex::qoder::StreamEvent::Type::usage:
                if (event.input_tokens) std::cout << "usage: in=" << event.input_tokens << " out=" << event.output_tokens << "\n";
                break;
            case microcodex::qoder::StreamEvent::Type::error:
                std::cout << "STREAM ERROR: " << event.text << "\n";
                return false;
            default:
                break;
        }
        return true;
    };

    auto result = microcodex::qoder::chat(*credentials, request, handler, {});
    if (!result) {
        std::cerr << "chat failed: " << result.error() << "\n";
        return 1;
    }
    std::cout << "text: " << text.substr(0, 200) << "\n";
    std::cout << "tool calls: " << tool_calls << "\n";
    std::cout << (tool_calls > 0 ? "QODER_NATIVE_TEST_PASS" : "QODER_NATIVE_TEST_NO_TOOLCALL") << "\n";
    return 0;
}
