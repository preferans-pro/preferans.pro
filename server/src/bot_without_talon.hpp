// SPDX-License-Identifier: AGPL-3.0-only
// Forecasts for bidding without the talon: the original hand is played unchanged in each sampled deal.
#pragma once

#include "bot.hpp"

namespace pref::bot {

struct WithoutTalonForecast {
    double miserValue = -std::numeric_limits<double>::infinity();
    Contract nineContract{.level = 9, .trump = 0};
    double nineValue = -std::numeric_limits<double>::infinity();
    int samples{};
};

// Each candidate uses the same hidden layouts. No discarded cards are chosen: the closed talon remains in Rest.
// A caller can tell a forecast with no completed samples by its count and negative-infinity values.
[[nodiscard]] inline auto forecastWithoutTalon(
    const Cards hand,
    const int seat,
    const int forehand,
    const std::vector<Claim>& claims,
    const Budget& budget,
    const std::uint64_t seed,
    const bool wantMiser,
    const bool wantNine) -> WithoutTalonForecast
{
    auto result = WithoutTalonForecast{};
    if ((not wantMiser and not wantNine)
        or count(hand) != 10
        or seat < 0
        or seat >= Seats
        or forehand < 0
        or forehand >= Seats) {
        return result;
    }
    auto knowledge = Knowledge{};
    knowledge.known[static_cast<std::size_t>(seat)] = hand;
    knowledge.sizes = {10, 10, 10};
    knowledge.restSize = 2;
    knowledge.unknown = ~hand;
    knowledge.claims = claims;
    auto rng = std::mt19937_64{seed};
    auto& solver = thisThreadSolver();
    const auto target = 1U << static_cast<unsigned>(seat);
    auto miserSum = 0.0;
    auto nineSums = std::array<std::array<double, 5>, 2>{};
    while (not budget.isOver(result.samples)) {
        const auto layout = sample(knowledge, rng);
        if (not layout) { break; }
        auto position = SolverPosition{};
        for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = (*layout)[s]; }
        position.seat = forehand;
        if (wantMiser) {
            solver.reset({.trump = NoSuit, .target = target, .maximizers = 7U & ~target});
            const auto tricks = miserTricks(solver, position);
            miserSum += declaringValue({.level = Miser, .trump = NoSuit}, seat, *layout, tricks);
        }
        if (wantNine) {
            for (auto t = 0uz; t < Trumps.size(); ++t) {
                solver.reset({.trump = Trumps[t], .target = target, .maximizers = target});
                const auto tricks = solver.solve(position);
                for (auto level = 9; level <= 10; ++level) {
                    nineSums[static_cast<std::size_t>(level - 9)][t]
                        += declaringValue({.level = level, .trump = Trumps[t]}, seat, *layout, tricks);
                }
            }
        }
        ++result.samples;
    }
    if (result.samples == 0) { return result; }
    const auto n = static_cast<double>(result.samples);
    if (wantMiser) { result.miserValue = miserSum / n; }
    if (wantNine) {
        for (auto level = 9; level <= 10; ++level) {
            for (auto t = 0uz; t < Trumps.size(); ++t) {
                const auto value = nineSums[static_cast<std::size_t>(level - 9)][t] / n;
                if (value > result.nineValue) {
                    result.nineValue = value;
                    result.nineContract = {.level = level, .trump = Trumps[t]};
                }
            }
        }
    }
    return result;
}

} // namespace pref::bot
