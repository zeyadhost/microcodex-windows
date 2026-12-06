// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace microcodex {

// Settings and context usage reported by CodexApi::status().
struct CodexApiStatus {
    std::string model;
    std::string reasoning_effort;
    std::size_t saved_turns = 0;
    // The larger of the last reported input token count and the byte-based
    // estimate, the same size compaction compares against its threshold.
    std::size_t context_tokens = 0;
    std::size_t context_limit_tokens = 0;
    // Zero when automatic compaction is off.
    std::size_t compact_at_tokens = 0;
    // Whether the next turn compacts the context before its request, for
    // example after switching to a model with a smaller context window.
    bool compaction_pending = false;
    // The models setModel() accepts, in catalog order.
    std::vector<std::string> models;
};

}  // namespace microcodex
