// SPDX-License-Identifier: AGPL-3.0-only
// Exact uniform dealing of the cards a bot doesn't see. The hard facts (how many cards each slot holds, which cards a
// slot can't have) define a set of layouts, and `dealing::Plan` draws from it with every layout equally likely. Soft
// evidence (what a bid tells) is not handled here: `sample` in `bot.hpp` weighs the layouts drawn from this set.
#pragma once

#include "bot_rules.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <random>
#include <unordered_map>
#include <vector>

namespace pref::bot::dealing {

// The places the unseen cards go: the three hands and the rest (the closed talon, or the discards not seen)
inline constexpr auto Slots = 4;
using Room = std::array<int, Slots>; // the cards a slot still takes

namespace detail {

// Binomial coefficients up to 32 cards: the largest count of layouts, 32!/(8!)^4 (about 1e17), fits 64 bits
inline constexpr auto Binomials = [] {
    auto table = std::array<std::array<std::uint64_t, 33>, 33>{};
    for (auto n = 0uz; n < 33; ++n) {
        table[n][0] = 1;
        for (auto k = 1uz; k <= n; ++k) { table[n][k] = table[n - 1][k - 1] + table[n - 1][k]; }
    }
    return table;
}();

} // namespace detail

// How the layouts are counted and drawn. Every card is dealt to one slot that has room and may hold it. The cards are
// taken in a fixed order, the most constrained first, and `ways(i, room)` is the number of ways to deal cards `i` on
// when the slots have `room` left (so the state is the capacities, as the cards before `i` are fixed). The card `i`
// goes to slot `s` by chance `ways(i + 1, room - s) / ways(i, room)`, which makes every layout as likely as any other:
// the product of those chances along a layout is `1 / ways(0, need)`, whatever the layout. The table is built once and
// serves every draw, those of the rejection of soft evidence included.
//
// When every card has the same slots to go to (nothing excluded, or the same voids for all), no table is needed: a
// random order of the cards, cut by the sizes of the slots, is already uniform.
class Plan {
public:
    // `need`: the cards each slot takes; `excluded`: the cards a slot can't have. Not feasible (no layout) when the
    // sizes don't add up to the cards, a card has no slot, or the exclusions leave a slot short of cards.
    Plan(const Cards unknown, const Room& need, const std::array<Cards, Slots>& excluded)
        : need_{need}
    {
        auto sum = 0;
        auto positive = 0U;
        for (auto s = 0uz; s < Slots; ++s) {
            if (need[s] < 0) { return; }
            sum += need[s];
            if (need[s] > 0) { positive |= 1U << s; }
        }
        if (sum != count(unknown)) { return; }
        for (auto cards = unknown; cards != 0; cards &= cards - 1) {
            const auto card = lowest(cards);
            auto mask = 0U;
            for (auto s = 0uz; s < Slots; ++s) {
                if ((excluded[s] & bit(card)) == 0 and (positive & (1U << s)) != 0) { mask |= 1U << s; }
            }
            if (mask == 0) { return; }
            steps_.push_back({.card = card, .mask = mask});
        }
        std::ranges::stable_sort(steps_, [](const Step& a, const Step& b) {
            const auto ca = std::popcount(a.mask);
            const auto cb = std::popcount(b.mask);
            return ca != cb ? ca < cb : a.mask < b.mask;
        });
        single_ = std::ranges::all_of(steps_, [&](const Step& s) { return s.mask == steps_.front().mask; });
        if (steps_.empty()) {
            total_ = 1;
        } else if (single_) {
            // every slot that needs cards can have them, or one of them can have none: no layout then
            if (steps_.front().mask != positive) { return; }
            total_ = 1;
            auto left = static_cast<std::size_t>(sum);
            for (const auto n : need) {
                total_ *= detail::Binomials[left][static_cast<std::size_t>(n)];
                left -= static_cast<std::size_t>(n);
            }
        } else {
            ways_.reserve(1024);
            total_ = build(0, need);
        }
        if (total_ == 0) { steps_.clear(); }
    }

    // How many layouts there are (0: none)
    [[nodiscard]] auto layouts() const noexcept -> std::uint64_t
    { return total_; }

    [[nodiscard]] auto feasible() const noexcept -> bool
    { return total_ != 0; }

    // Whether the cards have the same slots to go to, which needs no table
    [[nodiscard]] auto isSingleGroup() const noexcept -> bool
    { return single_; }

    // The states of the table of counts (0 for the fast path)
    [[nodiscard]] auto states() const noexcept -> std::size_t
    { return std::size(ways_); }

    // Adds one uniformly random layout of the cards to `slots`. Not to be called when the plan isn't feasible.
    template<class Rng>
    void deal(Rng& rng, std::array<Cards, Slots>& slots) const
    {
        if (single_) {
            auto cards = std::array<int, 32>{};
            for (auto i = 0uz; i < std::size(steps_); ++i) { cards[i] = steps_[i].card; }
            std::shuffle(std::begin(cards), std::begin(cards) + static_cast<std::ptrdiff_t>(std::size(steps_)), rng);
            auto at = 0uz;
            for (auto s = 0uz; s < Slots; ++s) {
                for (auto n = 0; n < need_[s]; ++n) { slots[s] |= bit(cards[at++]); }
            }
            return;
        }
        auto room = need_;
        for (auto i = 0uz; i < std::size(steps_); ++i) {
            auto pick = std::uniform_int_distribution<std::uint64_t>{0, waysAt(i, room) - 1}(rng);
            for (auto s = 0uz; s < Slots; ++s) {
                if ((steps_[i].mask & (1U << s)) == 0 or room[s] == 0) { continue; }
                --room[s];
                const auto here = waysAt(i + 1, room);
                if (pick < here) {
                    slots[s] |= bit(steps_[i].card);
                    break;
                }
                pick -= here;
                ++room[s];
            }
        }
    }

private:
    struct Step {
        int card{};
        unsigned mask{}; // the slots that have room for it and may hold it
    };

    [[nodiscard]] static auto key(const std::size_t i, const Room& room) noexcept -> std::uint32_t
    {
        auto result = static_cast<std::uint32_t>(i);
        for (const auto n : room) { result = result << 6U | static_cast<std::uint32_t>(n); }
        return result;
    }

    [[nodiscard]] auto waysAt(const std::size_t i, const Room& room) const -> std::uint64_t
    { return i == std::size(steps_) ? 1 : ways_.at(key(i, room)); }

    // Fills the table below `(i, room)`: all its children are visited, so the draws only look the counts up
    [[nodiscard]] auto build(const std::size_t i, Room room) -> std::uint64_t
    {
        if (i == std::size(steps_)) { return 1; }
        if (const auto found = ways_.find(key(i, room)); found != std::end(ways_)) { return found->second; }
        auto total = std::uint64_t{};
        for (auto s = 0uz; s < Slots; ++s) {
            if ((steps_[i].mask & (1U << s)) == 0 or room[s] == 0) { continue; }
            --room[s];
            total += build(i + 1, room);
            ++room[s];
        }
        ways_.emplace(key(i, room), total);
        return total;
    }

    Room need_{};
    std::vector<Step> steps_;
    std::unordered_map<std::uint32_t, std::uint64_t> ways_;
    std::uint64_t total_{};
    bool single_{};
};

} // namespace pref::bot::dealing
