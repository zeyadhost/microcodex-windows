// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>

#include "tool.h"

namespace microcodex {

std::shared_ptr<const ToolBase> makeWebFetchTool();

}  // namespace microcodex
