// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include <cstdint>

namespace pref {

// Whatever logs for a table puts this ID first into the line: the tables run on one thread and take turns at every
// suspension point, so only the ID tells which table a line is about
using TableId = std::uint64_t;

} // namespace pref
