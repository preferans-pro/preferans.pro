// SPDX-License-Identifier: AGPL-3.0-only
// The frozen control of the arena: the bot of an older commit, kept apart from the current one (`frozen_bot.cmake`
// builds it as `pref::bot_frozen` in `frozen_bot.cpp`, when the build is configured with PREF_ARENA_FROZEN_REV or
// PREF_ARENA_FROZEN_DIR). Only this header is seen by the arena: it takes the current `bot::DealState` and returns the
// frozen bot's decision as a message.
#pragma once

#include "bot_turn.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace pref::frozen {

#ifdef PREF_ARENA_FROZEN
inline constexpr auto Available = true;

// The decision of the frozen bot for a deal state: `samples` sampled deals whatever the time (a repeatable decision),
// or the time of the server when there are none
[[nodiscard]] auto decide(const bot::DealState& state, std::uint64_t seed, std::optional<int> samples) -> Message;

// Which snapshot it is: the commit and the hash of its files
[[nodiscard]] auto identity() -> std::string;
#else
inline constexpr auto Available = false;
#endif

} // namespace pref::frozen
