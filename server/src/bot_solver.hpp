// SPDX-License-Identifier: AGPL-3.0-only
// The exact play of a deal whose hands are all known: how many tricks the seats of `target` take from here on, when
// the seats of `maximizers` try to make it as many and the others as few as they can (a two-sided game).
//   a contract: the declarer is the target and maximizes;
//   a misère: the declarer is the target, the defenders maximize (they push tricks to the declarer);
//   an all-pass deal, seen by one player: they are the target, the other two maximize ("paranoid").
// Alpha-beta search over whole tricks, with a table of the positions at the starts of the tricks and the cards that
// are equivalent (next to each other among the cards still in play, in one hand) tried once.
#pragma once

#include "bot_rules.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <tuple>
#include <type_traits>
#include <vector>

namespace pref::bot {

struct SolverRules {
    int trump = NoSuit;
    unsigned target{}; // seats as bits
    unsigned maximizers{};
    // All-pass: forehand leads the first three tricks, the first two in the suits of the talon cards
    bool allPass{};
    int forehand{};
    std::array<int, 2> talonSuits{NoSuit, NoSuit};
};

// A position: the hands, and the trick being played
struct SolverPosition {
    std::array<Cards, Seats> hands{};
    int seat{}; // to play
    int trickNo{}; // the tricks played before this one
    int lead = NoSuit; // the suit of the trick, once there is one (or the talon card's)
    int best = -1; // the card that wins the trick so far, and its seat
    int winner = -1;
    int played{}; // cards in the trick
    Cards trick{}; // the cards in it
};

class Solver {
public:
    Solver()
        : m_table(TableSize)
    {
    }

    explicit Solver(const SolverRules& rules)
        : Solver{}
    { reset(rules); }

    // Other rules (another sampled deal may have another talon): what is known of the positions is forgotten
    auto reset(const SolverRules& rules) -> void
    {
        m_rules = rules;
        if (++m_generation == 0) {
            std::ranges::fill(m_table, Entry{});
            m_generation = 1;
        }
    }

    // The tricks of the target from this position on, the current trick included; no more than `cap` of them (a
    // misère needs to know whether the declarer is caught, not by how much: it is far quicker)
    [[nodiscard]] auto solve(const SolverPosition& position, const int cap = Tricks) -> int
    { return mtd(position, cap); }

    // The same after `card` is played by the seat to play
    [[nodiscard]] auto solveAfter(const SolverPosition& position, const int card, const int cap = Tricks) -> int
    {
        auto next = position;
        const auto gained = play(next, card);
        if (gained >= cap) { return cap; }
        return gained + mtd(next, cap - gained);
    }

    [[nodiscard]] auto nodes() const noexcept -> std::uint64_t
    { return m_nodes; }

    template<typename Fn>
    [[nodiscard]] auto runChecked(const std::uint64_t nodeLimit, const std::function<bool()>& cancelled, Fn&& fn)
    {
        using Result = std::invoke_result_t<Fn>;
        m_nodeLimit = nodeLimit > std::numeric_limits<std::uint64_t>::max() - m_nodes
            ? std::numeric_limits<std::uint64_t>::max()
            : m_nodes + nodeLimit;
        m_cancelled = &cancelled;
        struct ClearCancellation {
            const std::function<bool()>*& pointer;
            ~ClearCancellation()
            { pointer = nullptr; }
        };
        const auto clearCancellation = ClearCancellation{m_cancelled};
        try {
            if (nodeLimit == 0 or cancelled()) { throw Interrupted{}; }
            if constexpr (requires { Result{std::nullopt}; }) {
                return fn();
            } else {
                return std::optional<Result>{fn()};
            }
        } catch (const Interrupted&) {
            if constexpr (requires { Result{std::nullopt}; }) {
                return Result{std::nullopt};
            } else {
                return std::optional<Result>{std::nullopt};
            }
        }
    }

    auto checkCancelled() -> void
    {
        if (m_cancelled != nullptr and (m_nodes >= m_nodeLimit or ((m_nodes & 1023U) == 0 and (*m_cancelled)()))) {
            throw Interrupted{};
        }
        ++m_nodes;
    }

    [[nodiscard]] auto optimalLineUnchecked(SolverPosition position) -> std::array<int, Seats>
    {
        if (m_rules.allPass) { throw Interrupted{}; }
        auto result = std::array<int, Seats>{};
        auto value = solve(position);
        while (count(position.hands[static_cast<std::size_t>(position.seat)]) != 0) {
            checkCancelled();
            auto list = std::array<int, Tricks>{};
            const auto n = moves(position, list);
            auto found = false;
            for (auto i = 0; i < n; ++i) {
                auto next = position;
                const auto gained = play(next, list[static_cast<std::size_t>(i)]);
                const auto needed = value - gained;
                const auto maximize = ((m_rules.maximizers >> static_cast<unsigned>(position.seat)) & 1U) != 0;
                // The current value is already exact. One bound suffices to identify a move that attains it.
                const auto bound = maximize ? search(next, needed - 1, needed) : search(next, needed, needed + 1);
                if (maximize ? bound < needed : bound > needed) { continue; }
                if (next.played == 0) { ++result[static_cast<std::size_t>(next.seat)]; }
                position = next;
                value -= gained;
                found = true;
                break;
            }
            if (not found) { throw Interrupted{}; }
        }
        return result;
    }

    [[nodiscard]] auto valueAtMost(const SolverPosition& position, const int limit) -> bool
    {
        const auto left = count(position.hands[static_cast<std::size_t>(position.seat)]);
        if (limit < 0) { return false; }
        if (limit >= left) { return true; }
        return search(position, limit, limit + 1) <= limit;
    }

    [[nodiscard]] auto valueAtLeast(const SolverPosition& position, const int limit) -> bool
    {
        const auto left = count(position.hands[static_cast<std::size_t>(position.seat)]);
        if (limit <= 0) { return true; }
        if (limit > left) { return false; }
        return search(position, limit - 1, limit) >= limit;
    }

    [[nodiscard]] auto valueEquals(const SolverPosition& position, const int expected) -> bool
    {
        const auto left = count(position.hands[static_cast<std::size_t>(position.seat)]);
        if (expected < 0 or expected > left) { return false; }
        if (expected > 0 and search(position, expected - 1, expected) < expected) { return false; }
        if (expected < left and search(position, expected, expected + 1) > expected) { return false; }
        return true;
    }

    // An optimal legal line, including the individual winners. Interrupted searches never return a result.
    // The table may retain completed bounds, but an interrupted node never writes a bound.
    [[nodiscard]] auto optimalLine(
        SolverPosition position, const std::uint64_t nodeLimit, const std::function<bool()>& cancelled)
        -> std::optional<std::array<int, Seats>>
    {
        if (m_rules.allPass) { return std::nullopt; }
        return runChecked(nodeLimit, cancelled, [&] { return optimalLineUnchecked(position); });
    }

    // Plays the card; returns the tricks the target gains with it
    [[nodiscard]] auto play(SolverPosition& p, const int card) const -> int
    {
        const auto s = static_cast<std::size_t>(p.seat);
        p.hands[s] &= ~bit(card);
        if (p.lead < 0) { p.lead = suitOf(card); }
        if (p.best < 0 or beats(card, p.best, p.lead, m_rules.trump)) {
            p.best = card;
            p.winner = p.seat;
        }
        p.trick |= bit(card);
        if (++p.played < Seats) {
            p.seat = (p.seat + 1) % Seats;
            return 0;
        }
        const auto gained = (m_rules.target >> static_cast<unsigned>(p.winner)) & 1U;
        ++p.trickNo;
        p.seat = p.winner;
        p.lead = NoSuit;
        if (m_rules.allPass and p.trickNo < 3) {
            p.seat = m_rules.forehand;
            if (p.trickNo < 2) { p.lead = m_rules.talonSuits[static_cast<std::size_t>(p.trickNo)]; }
        }
        p.best = p.winner = -1;
        p.played = 0;
        p.trick = 0;
        return static_cast<int>(gained);
    }

private:
    struct Interrupted { };
    // MTD(f): the exact value by searches with null windows, which cut off far more than a full window
    [[nodiscard]] auto mtd(const SolverPosition& p, const int cap) -> int
    {
        auto lower = 0;
        auto upper = std::min(cap, count(p.hands[static_cast<std::size_t>(p.seat)]));
        auto value = (lower + upper) / 2;
        while (lower < upper) {
            const auto beta = value == lower ? value + 1 : value;
            value = search(p, beta - 1, beta);
            if (value < beta) {
                upper = value;
            } else {
                lower = std::min(value, upper); // more than the cap is the cap
            }
        }
        return lower;
    }

    static constexpr auto TableBits = 18U;
    static constexpr auto TableSize = std::size_t{1} << TableBits;

    struct Entry {
        std::uint64_t a{};
        std::uint64_t b{};
        std::int8_t lower{};
        std::int8_t upper{};
        std::uint32_t generation{};
    };

    [[nodiscard]] auto key(const SolverPosition& p) const -> std::pair<std::uint64_t, std::uint64_t>
    {
        const auto a = std::uint64_t{p.hands[0]} | (std::uint64_t{p.hands[1]} << 32U);
        // the leader, and the lead of the trick (a talon card's suit in an all-pass deal)
        const auto b = std::uint64_t{p.hands[2]}
            | (static_cast<std::uint64_t>(p.seat) << 32U)
            | (static_cast<std::uint64_t>(p.lead + 1) << 34U);
        return {a, b};
    }

    [[nodiscard]] auto slot(const std::uint64_t a, const std::uint64_t b) -> Entry&
    {
        auto h = a * 0x9E3779B97F4A7C15ULL ^ (b + 0x632BE59BD9B4E019ULL + (a << 6U) + (a >> 2U));
        h ^= h >> 29U;
        h *= 0xBF58476D1CE4E5B9ULL;
        h ^= h >> 32U;
        return m_table[h & (TableSize - 1)];
    }

    // The tricks the leader takes for sure by leading their top cards one after another: the top trumps, and the
    // top cards of the other suits too when nobody else has a trump (or there is none)
    [[nodiscard]] auto sureTricks(const SolverPosition& p) const -> int
    {
        const auto s = static_cast<std::size_t>(p.seat);
        const auto mine = p.hands[s];
        const auto others = (p.hands[0] | p.hands[1] | p.hands[2]) & ~mine;
        const auto top = [&](const int suit) {
            auto n = 0;
            auto left = mine & suitCards(suit);
            const auto theirs = others & suitCards(suit);
            while (left != 0) {
                const auto card = highest(left);
                if ((theirs >> static_cast<unsigned>(card)) != 0) { break; } // one of theirs is above it
                left &= ~bit(card);
                ++n;
            }
            return n;
        };
        const auto trump = m_rules.trump;
        if (trump != NoSuit and (others & suitCards(trump)) != 0) { return top(trump); }
        auto n = trump != NoSuit ? count(mine & suitCards(trump)) : 0;
        for (auto suit = 0; suit < 4; ++suit) {
            if (suit != trump) { n += top(suit); }
        }
        return n;
    }

    // The cards to try: the legal ones, one of each run of equivalent cards, the likely best first
    [[nodiscard]] auto moves(const SolverPosition& p, std::array<int, Tricks>& out) const -> int
    {
        const auto s = static_cast<std::size_t>(p.seat);
        const auto hand = p.hands[s];
        const auto allowed = legal(hand, p.lead, m_rules.trump);
        const auto inPlay = p.hands[0] | p.hands[1] | p.hands[2] | p.trick;
        auto n = 0;
        // Only the mover's cards are walked: one starts a run when a card of another hand (or of the trick) lies
        // between it and the mover's card above it in the suit
        for (auto suit = 0; suit < 4; ++suit) {
            auto mine = allowed & suitCards(suit);
            const auto others = inPlay & suitCards(suit) & ~allowed;
            auto previous = -1;
            while (mine != 0) {
                const auto card = highest(mine);
                mine &= ~bit(card);
                if (previous < 0 or (others & (bit(previous) - 1) & ~((bit(card) << 1U) - 1)) != 0) {
                    out[static_cast<std::size_t>(n++)] = card;
                }
                previous = card;
            }
        }
        // the winning cards first, the cheapest of them; then the lowest of the others
        const auto wins = [&](const int card) {
            return p.best < 0 or beats(card, p.best, p.lead < 0 ? suitOf(card) : p.lead, m_rules.trump);
        };
        const auto isMaximizer = ((m_rules.maximizers >> static_cast<unsigned>(p.seat)) & 1U) != 0;
        const auto isTarget = ((m_rules.target >> static_cast<unsigned>(p.seat)) & 1U) != 0;
        const auto wantsTricks = isMaximizer == isTarget;
        // One who wants tricks leads high and wins as cheaply as they can; one who doesn't leads low, ducks under the
        // winning card as high as they can, and takes, when they must, with their highest card
        // Each card's place is worked out once (winning or not, then its rank), and the few cards are put in order by
        // insertion, which keeps the cards of an equal place in the order they were found
        auto keys = std::array<int, Tricks>{};
        for (auto i = 0; i < n; ++i) {
            const auto card = out[static_cast<std::size_t>(i)];
            const auto rank = rankOf(card);
            auto key = 0;
            if (p.played == 0) {
                key = wantsTricks ? 15 - rank : rank;
            } else {
                const auto first = wins(card) == wantsTricks; // the winners for one who wants tricks, else the others
                key = (first ? 0 : 16) + (wantsTricks ? rank : 15 - rank);
            }
            auto j = i;
            for (; j > 0 and keys[static_cast<std::size_t>(j - 1)] > key; --j) {
                keys[static_cast<std::size_t>(j)] = keys[static_cast<std::size_t>(j - 1)];
                out[static_cast<std::size_t>(j)] = out[static_cast<std::size_t>(j - 1)];
            }
            keys[static_cast<std::size_t>(j)] = key;
            out[static_cast<std::size_t>(j)] = card;
        }
        return n;
    }

    [[nodiscard]] auto search(const SolverPosition& p, int alpha, int beta) -> int
    {
        if (m_cancelled != nullptr and (m_nodes >= m_nodeLimit or ((m_nodes & 1023U) == 0 and (*m_cancelled)()))) {
            throw Interrupted{};
        }
        ++m_nodes;
        const auto left = count(p.hands[static_cast<std::size_t>(p.seat)]);
        if (left == 0) { return 0; }
        // the tricks still to be played, the current one included: the mover has a card for each
        const auto tricksLeft = left;
        // The target takes between none and all of them, so a window outside of that is settled without a search
        if (beta <= 0) { return 0; }
        if (alpha >= tricksLeft) { return tricksLeft; }
        // One who leads freely and holds the top cards takes a trick with each: at least so many for the target when
        // it is the target's side that wants tricks, at most the rest when it is the side that keeps them from it
        if (p.played == 0 and p.lead == NoSuit and not m_rules.allPass) {
            const auto inTarget = ((m_rules.target >> static_cast<unsigned>(p.seat)) & 1U) != 0;
            const auto maximizes = ((m_rules.maximizers >> static_cast<unsigned>(p.seat)) & 1U) != 0;
            if (inTarget == maximizes) {
                const auto sure = std::min(sureTricks(p), tricksLeft);
                if (inTarget) {
                    if (sure >= beta) { return sure; }
                } else if (tricksLeft - sure <= alpha) {
                    return tricksLeft - sure;
                }
            }
        }
        Entry* entry = nullptr;
        auto [ka, kb] = std::pair<std::uint64_t, std::uint64_t>{};
        if (p.played == 0) {
            std::tie(ka, kb) = key(p);
            entry = &slot(ka, kb);
            if (entry->generation == m_generation and entry->a == ka and entry->b == kb) {
                if (entry->lower >= beta) { return entry->lower; }
                if (entry->upper <= alpha) { return entry->upper; }
                if (entry->lower == entry->upper) { return entry->lower; }
                alpha = std::max(alpha, static_cast<int>(entry->lower));
                beta = std::min(beta, static_cast<int>(entry->upper));
            }
        }
        const auto alphaIn = alpha;
        const auto betaIn = beta;
        const auto maximize = ((m_rules.maximizers >> static_cast<unsigned>(p.seat)) & 1U) != 0;
        auto list = std::array<int, Tricks>{};
        const auto n = moves(p, list);
        auto value = maximize ? -1 : tricksLeft + 1;
        for (auto i = 0; i < n; ++i) {
            auto next = p;
            const auto gained = play(next, list[static_cast<std::size_t>(i)]);
            const auto child = gained + search(next, alpha - gained, beta - gained);
            if (maximize) {
                value = std::max(value, child);
                alpha = std::max(alpha, value);
            } else {
                value = std::min(value, child);
                beta = std::min(beta, value);
            }
            if (alpha >= beta) { break; }
        }
        if (entry != nullptr) {
            auto lower = 0;
            auto upper = tricksLeft;
            if (entry->generation == m_generation and entry->a == ka and entry->b == kb) {
                lower = entry->lower;
                upper = entry->upper;
            }
            if (value <= alphaIn) {
                upper = std::min(upper, value);
            } else if (value >= betaIn) {
                lower = std::max(lower, value);
            } else {
                lower = upper = value;
            }
            *entry
                = {.a = ka,
                   .b = kb,
                   .lower = static_cast<std::int8_t>(lower),
                   .upper = static_cast<std::int8_t>(upper),
                   .generation = m_generation};
        }
        return value;
    }

    SolverRules m_rules;
    std::vector<Entry> m_table;
    std::uint32_t m_generation{};
    std::uint64_t m_nodes{};
    std::uint64_t m_nodeLimit{};
    const std::function<bool()>* m_cancelled{};
};

} // namespace pref::bot
