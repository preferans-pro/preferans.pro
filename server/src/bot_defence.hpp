// SPDX-License-Identifier: AGPL-3.0-only
// Early defence by information sets (experimental: off unless `tuning.defenceLevels` is 1 or more).
//
// The card a defender plays is chosen by `chooseCard` from deals of the unseen cards, each played out exactly. Every
// such deal is solved with the hidden cards known, so the defenders' later cards are chosen *per deal*: in one deal
// they duck the declarer's card, in another they cover it, though at the table they can't tell the two apart. That
// fusion of strategies overrates the defence in a misère, where a capture of several tricks takes one plan that works
// against what the declarer may hold, and in a contract where the defenders must guess.
//
// Here the first cards of the defence are chosen as one policy per *observable* state, for the deals where that is
// small: a defence whose cards are all open to the decider (a misère, a ten, an open whist: the hands of both defenders
// are known) hides nothing but the declarer's cards and the discard, which are at most C(12, 2) = 66 layouts. They are
// enumerated, not sampled. The tree has two kinds of nodes:
//   - a defender's: every legal card is tried, and the one whose value, averaged over the layouts still possible
//     (weighted by the claims of the bids, as `sample` does), is the best is *the* card of this state, for every
//     layout;
//   - the declarer's: each layout plays its own best card (the declarer sees all, so it answers the policy, never the
//     other way round), and the layouts that play the same card form the state the defenders see next, which has the
//     layouts where that card was legal and no other (a card off the lead's suit says the declarer is void in it).
// So a defender's card never depends on which layout is the true one. After `levels` of the defenders' own cards the
// tree ends and each layout is played out exactly as before (`Solver`), which is the leaf and the fallback: whatever is
// beyond the horizon is still solved with the hidden cards known. A misère counts every trick of the declarer
// (`miserTricks`), a contract the way its role needs it; the value of a deal is the same table of `dealValue` that
// `chooseCard` uses, indexed by the tricks of the declarer.
//
// It is iterative: level 1 is the plain estimate over the enumerated layouts, and each deeper level replaces it only if
// it is finished within the node limit and the time share. Nothing here is searched without a bound, and an interrupted
// level leaves no trace; when not even level 1 finishes (or the deal isn't eligible), the caller samples as before.
//
// Limits (on purpose): the declarer is the only hidden hand (a closed defence hides the partner's cards too, and the
// partner's choices would need a policy of their own); no all-pass deals; and the declarer is taken to know the policy,
// which makes the estimate on the cautious side.
#pragma once

#include "bot.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace pref::bot {

// The most layouts searched: the twelve cards a declarer may have discarded two of
inline constexpr auto DefenceMaxLayouts = std::size_t{66};

namespace detail {

struct LayoutEnumerator {
    const Knowledge& knowledge;
    std::vector<int> cards;
    std::array<int, 4> left{};
    Layout current{};
    std::vector<Layout> found;
    std::size_t limit{};
    std::uint64_t visits{};
    bool overflow{};

    auto go(const std::size_t i) -> void
    {
        if (overflow) { return; }
        if (++visits > 1'000'000) {
            overflow = true;
            return;
        }
        if (i == std::size(cards)) {
            if (std::size(found) == limit) {
                overflow = true;
                return;
            }
            found.push_back(current);
            return;
        }
        const auto card = cards[i];
        for (auto s = 0uz; s < 4; ++s) {
            if (left[s] == 0 or (knowledge.excluded[s] & bit(card)) != 0) { continue; }
            --left[s];
            current[s] |= bit(card);
            go(i + 1);
            current[s] &= ~bit(card);
            ++left[s];
        }
    }
};

} // namespace detail

// Every layout of the unseen cards that agrees with the hard facts of `k`, when there are no more than `limit` of them
// (and at least one): the same set `dealAny` draws from, listed. Nothing when there are more, or none.
[[nodiscard]] inline auto enumerateLayouts(const Knowledge& k, const std::size_t limit)
    -> std::optional<std::vector<Layout>>
{
    const auto expected = layoutCount(k);
    if (expected == 0 or expected > limit) { return std::nullopt; }
    auto e = detail::LayoutEnumerator{.knowledge = k, .cards = {}, .found = {}};
    for (auto cards = k.unknown; cards != 0; cards &= cards - 1) { e.cards.push_back(lowest(cards)); }
    for (auto s = 0uz; s < Seats; ++s) { e.left[s] = k.sizes[s] - count(k.known[s]); }
    e.left[Rest] = k.restSize;
    e.current = {k.known[0], k.known[1], k.known[2], 0};
    e.limit = limit;
    e.go(0);
    if (e.overflow or std::size(e.found) != expected) { return std::nullopt; }
    return std::move(e.found);
}

// What a deal is worth to the one who decides, by the tricks the declarer ends with (all of them, the ones taken
// already included), and whether that is what the decider wants (for the odds only)
struct DefenceMeasure {
    std::array<double, Tricks + 1> value{};
    std::array<bool, Tricks + 1> good{};
};

// The measure of `chooseCard`: `dealValue`
[[nodiscard]] inline auto defenceMeasure(const Play& play) -> DefenceMeasure
{
    auto measure = DefenceMeasure{};
    for (auto t = 0; t <= Tricks; ++t) {
        measure.value[static_cast<std::size_t>(t)] = dealValue(play.stakes, play.position.seat, play.taken, t);
    }
    return measure;
}

struct DefenceLimits {
    int levels = 2; // the defenders' own cards decided as one policy per observable state (1: the plain estimate)
    int topCards = 3; // the cards searched past level 1, the best of the level before (0: all of them)
    std::uint64_t nodes = 1'500'000; // solver nodes, the tree's own included, over all the levels
    double timeShare = 0.6; // of the time left to the decision (none when it has no deadline)
    int lastTrick = 3; // the last trick (the first is 0) whose cards are chosen this way
};

// The limits the thread's `tuning` asks for, none when the early defence is off
[[nodiscard]] inline auto defenceLimits() -> std::optional<DefenceLimits>
{
    if (not(tuning.defenceLevels >= 1.0)) { return std::nullopt; }
    auto limits = DefenceLimits{};
    limits.levels = std::clamp(static_cast<int>(tuning.defenceLevels), 1, 8);
    limits.topCards = std::clamp(static_cast<int>(tuning.defenceTopCards), 0, 32);
    limits.nodes = static_cast<std::uint64_t>(std::max(1.0, tuning.defenceNodes));
    limits.timeShare = std::clamp(tuning.defenceTimeShare, 0.0, 1.0);
    limits.lastTrick = std::clamp(static_cast<int>(tuning.defenceLastTrick), 0, Tricks);
    return limits;
}

// What the searches did, for the arena and the tests (the thread's)
struct DefenceStats {
    std::uint64_t asked{}; // searches of eligible cards
    std::uint64_t found{}; // that finished at least level 1
    std::uint64_t fellBack{}; // that didn't (the sampled estimate decided)
    std::array<std::uint64_t, 9> byLevel{}; // the finished ones, by the deepest level
    std::uint64_t layouts{}; // the layouts of the searches, added
    std::uint64_t nodes{}; // the solver nodes spent
};
inline thread_local auto defenceStats = DefenceStats{};

// The layouts of the hidden cards to search for the card of `play`, when the early defence applies to it: a declared
// contract or misère, the decider and the mover both defenders, the hands of both defenders known, and a few enough
// layouts of the rest (the declarer's hand and the cards discarded), in an early enough trick.
[[nodiscard]] inline auto defenceLayouts(const Play& play, const Cards legalCards, const int lastTrick)
    -> std::optional<std::vector<Layout>>
{
    const auto& contract = play.stakes.contract;
    const auto declarer = play.stakes.declarer;
    if (contract.level == AllPass or (contract.level != Miser and contract.level < 6)) { return std::nullopt; }
    if (declarer < 0 or declarer >= Seats or play.seat == declarer or play.position.seat == declarer) {
        return std::nullopt;
    }
    if (play.position.trickNo > lastTrick or count(legalCards) < 2) { return std::nullopt; }
    const auto& k = play.knowledge;
    for (auto s = 0; s < Seats; ++s) {
        const auto i = static_cast<std::size_t>(s);
        if (s != declarer and count(k.known[i]) != k.sizes[i]) { return std::nullopt; }
    }
    auto layouts = enumerateLayouts(k, DefenceMaxLayouts);
    if (not layouts or std::size(*layouts) < 2) { return std::nullopt; }
    return layouts;
}

// The value of each card of the decision
struct DefenceScores {
    std::vector<int> candidates; // as `chooseCard` lists them: one of each run of equivalent cards
    std::vector<double> value; // the mean over the layouts, as the policy plays on
    std::vector<double> good; // the share of them that the measure calls good
    std::vector<bool> searched; // at `levels` (the others keep the value of an earlier level, which isn't comparable)
    int levels{};
    std::size_t layouts{};
    std::uint64_t nodes{};

    // The best of the cards searched at `levels` (the first, of equals), `candidates` has none empty
    [[nodiscard]] auto best() const -> std::size_t
    {
        auto result = std::size_t{};
        auto found = false;
        for (auto i = 0uz; i < std::size(candidates); ++i) {
            if (searched[i] and (not found or value[i] > value[result])) {
                result = i;
                found = true;
            }
        }
        return result;
    }
};

namespace detail {

// The layouts still possible, and the position each has: they differ in the declarer's cards only
struct DefenceNode {
    std::vector<SolverPosition> positions;
    std::vector<double> weights;
    int gained{}; // the tricks of the declarer since the root
};

struct DefenceOutcome {
    double value{};
    double good{};
};

[[nodiscard]] inline auto weightedMean(const std::vector<double>& weights, const std::vector<DefenceOutcome>& outcomes)
    -> DefenceOutcome
{
    auto sum = DefenceOutcome{};
    auto total = 0.0;
    for (auto i = 0uz; i < std::size(outcomes); ++i) {
        sum.value += weights[i] * outcomes[i].value;
        sum.good += weights[i] * outcomes[i].good;
        total += weights[i];
    }
    if (total <= 0.0) {
        // no weight at all (a floor of 0 and every layout breaks a claim): the layouts count alike
        sum = {};
        for (const auto& o : outcomes) {
            sum.value += o.value;
            sum.good += o.good;
        }
        const auto n = static_cast<double>(std::max<std::size_t>(1, std::size(outcomes)));
        return {sum.value / n, sum.good / n};
    }
    return {sum.value / total, sum.good / total};
}

class DefenceSearch {
public:
    DefenceSearch(Solver& solver, const DefenceMeasure& measure, const Play& play, DefenceNode root, const bool miser)
        : m_solver{solver}
        , m_measure{measure}
        , m_root{std::move(root)}
        , m_trump{play.stakes.contract.trump}
        , m_declarer{play.stakes.declarer}
        , m_before{play.taken[static_cast<std::size_t>(play.stakes.declarer)]}
        , m_miser{miser}
    {
    }

    // The value of each active card at `levels`: the defenders' own `levels` cards (the root's the first) chosen as a
    // policy, the rest of the deal exactly. `scores` has the candidates, and keeps the values of the cards not
    // searched. Throws what the solver throws when interrupted.
    [[nodiscard]] auto iterate(const int levels, const std::vector<bool>& active, DefenceScores scores) -> DefenceScores
    {
        scores.searched.assign(std::size(scores.candidates), false);
        for (auto i = 0uz; i < std::size(scores.candidates); ++i) {
            if (not active[i]) { continue; }
            const auto outcomes = evaluate(after(m_root, scores.candidates[i]), levels - 1);
            const auto mean = weightedMean(m_root.weights, outcomes);
            scores.value[i] = mean.value;
            scores.good[i] = mean.good;
            scores.searched[i] = true;
        }
        scores.levels = levels;
        return scores;
    }

private:
    // The cards of the deal not yet played that any layout may still hold, the trick's included: what makes two cards
    // equivalent (next to each other among them) whatever the layout
    [[nodiscard]] static auto inPlay(const DefenceNode& node) -> Cards
    {
        auto result = node.positions.front().trick;
        for (const auto& p : node.positions) { result |= p.hands[0] | p.hands[1] | p.hands[2]; }
        return result;
    }

    // `card` played by the one to move in every layout (it is legal in them all)
    [[nodiscard]] auto after(const DefenceNode& node, const int card) const -> DefenceNode
    {
        auto next = DefenceNode{.positions = node.positions, .weights = node.weights, .gained = node.gained};
        auto gained = 0;
        for (auto& p : next.positions) { gained = m_solver.play(p, card); }
        next.gained += gained;
        return next;
    }

    // Every layout played out exactly from here: the leaf
    [[nodiscard]] auto leaf(const DefenceNode& node) -> std::vector<DefenceOutcome>
    {
        auto result = std::vector<DefenceOutcome>(std::size(node.positions));
        const auto cap = std::max(0, Tricks - m_before - node.gained);
        for (auto i = 0uz; i < std::size(node.positions); ++i) {
            m_solver.checkCancelled();
            const auto& p = node.positions[i];
            const auto rest = m_miser ? miserTricks(m_solver, p) : m_solver.solve(p, cap);
            const auto total = static_cast<std::size_t>(std::clamp(m_before + node.gained + rest, 0, Tricks));
            result[i] = {m_measure.value[total], m_measure.good[total] ? 1.0 : 0.0};
        }
        return result;
    }

    [[nodiscard]] auto evaluate(const DefenceNode& node, const int levels) -> std::vector<DefenceOutcome>
    {
        m_solver.checkCancelled();
        const auto& front = node.positions.front();
        if (levels <= 0 or front.hands[static_cast<std::size_t>(front.seat)] == 0) { return leaf(node); }
        return front.seat == m_declarer ? declarerNode(node, levels) : defenderNode(node, levels);
    }

    // A defender to play: one card for all the layouts, the one that is worth the most on average
    [[nodiscard]] auto defenderNode(const DefenceNode& node, const int levels) -> std::vector<DefenceOutcome>
    {
        const auto& front = node.positions.front();
        const auto allowed = legal(front.hands[static_cast<std::size_t>(front.seat)], front.lead, m_trump);
        auto best = std::vector<DefenceOutcome>{};
        auto bestValue = -std::numeric_limits<double>::infinity();
        for (const auto card : distinctCards(allowed, inPlay(node))) {
            auto outcomes = evaluate(after(node, card), levels - 1);
            const auto value = weightedMean(node.weights, outcomes).value;
            if (value > bestValue + 1e-12) {
                bestValue = value;
                best = std::move(outcomes);
            }
        }
        return best;
    }

    // The declarer to play: each layout its own card, the worst for the defenders, against the policy that follows. The
    // layouts that play a card are the ones the defenders then see.
    [[nodiscard]] auto declarerNode(const DefenceNode& node, const int levels) -> std::vector<DefenceOutcome>
    {
        const auto n = std::size(node.positions);
        auto result = std::vector<DefenceOutcome>(n);
        auto chosen = std::vector<bool>(n, false);
        const auto seat = static_cast<std::size_t>(node.positions.front().seat);
        for (auto card = 0; card < 32; ++card) {
            auto next = DefenceNode{};
            auto group = std::vector<std::size_t>{};
            auto gained = 0;
            for (auto i = 0uz; i < n; ++i) {
                const auto& p = node.positions[i];
                if ((legal(p.hands[seat], p.lead, m_trump) & bit(card)) == 0) { continue; }
                group.push_back(i);
                next.positions.push_back(p);
                next.weights.push_back(node.weights[i]);
                gained = m_solver.play(next.positions.back(), card);
            }
            if (group.empty()) { continue; }
            next.gained = node.gained + gained;
            const auto outcomes = evaluate(next, levels);
            for (auto j = 0uz; j < std::size(group); ++j) {
                const auto i = group[j];
                if (not chosen[i] or outcomes[j].value < result[i].value) {
                    result[i] = outcomes[j];
                    chosen[i] = true;
                }
            }
        }
        return result;
    }

    Solver& m_solver;
    const DefenceMeasure& m_measure;
    DefenceNode m_root;
    int m_trump{};
    int m_declarer{};
    int m_before{};
    bool m_miser{};
};

} // namespace detail

// The values of the cards of `play`, by the policy search, when it applies (see the top of the file) and finishes level
// 1 within `limits`: the best card of the deepest level finished is `best()`. Nothing otherwise, and then the caller
// estimates by sampling. Every candidate is listed as `chooseCard` would; cards past level 1 are the `topCards` best.
[[nodiscard]] inline auto searchDefence(
    const Play& play,
    const Cards legalCards,
    const DefenceMeasure& measure,
    const Budget& budget,
    const DefenceLimits& limits) -> std::optional<DefenceScores>
{
    const auto layouts = defenceLayouts(play, legalCards, limits.lastTrick);
    if (not layouts) { return std::nullopt; }
    auto scores = DefenceScores{};
    scores.candidates = distinctCards(legalCards, ~play.gone);
    if (std::size(scores.candidates) < 2) { return std::nullopt; }
    const auto n = std::size(scores.candidates);
    scores.value.assign(n, 0.0);
    scores.good.assign(n, 0.0);
    scores.searched.assign(n, false);
    scores.layouts = std::size(*layouts);
    ++defenceStats.asked;
    defenceStats.layouts += std::size(*layouts);

    // the claims of the bids weigh the layouts as they weigh the samples
    auto root = detail::DefenceNode{};
    const auto floorChance = std::clamp(tuning.claimFloor, 0.0, 1.0);
    for (const auto& layout : *layouts) {
        auto position = play.position;
        for (auto s = 0uz; s < Seats; ++s) { position.hands[s] = layout[s]; }
        root.positions.push_back(position);
        const auto all = std::ranges::all_of(
            play.knowledge.claims, [&](const Claim& c) { return keeps(c, layout[static_cast<std::size_t>(c.seat)]); });
        root.weights.push_back(all ? 1.0 : floorChance);
    }

    using Clock = std::chrono::steady_clock;
    auto stop = Clock::time_point::max();
    if (budget.deadline != Clock::time_point::max()) {
        const auto now = Clock::now();
        stop = now + std::chrono::duration_cast<Clock::duration>((budget.deadline - now) * limits.timeShare);
    }
    const auto cancelled = std::function<bool()>{[&] {
        return (budget.serial != nullptr and budget.serial->load(std::memory_order_relaxed) != budget.expected)
            or Clock::now() >= stop;
    }};

    auto& solver = thisThreadSolver();
    solver.reset(solverRules(play.stakes, play.position.seat, play.forehand));
    auto search = detail::DefenceSearch{solver, measure, play, std::move(root), play.stakes.contract.level == Miser};
    const auto started = solver.nodes();
    auto active = std::vector<bool>(n, true);
    auto best = std::optional<DefenceScores>{};
    for (auto level = 1; level <= std::max(1, limits.levels); ++level) {
        const auto used = solver.nodes() - started;
        if (used >= limits.nodes) { break; }
        auto step = solver.runChecked(
            limits.nodes - used, cancelled, [&] { return search.iterate(level, active, best ? *best : scores); });
        if (not step) { break; }
        best = std::move(*step);
        if (limits.topCards > 0) {
            // the cards worth a deeper look: the best of this level
            auto order = std::vector<std::size_t>{};
            for (auto i = 0uz; i < n; ++i) {
                if (best->searched[i]) { order.push_back(i); }
            }
            std::ranges::stable_sort(
                order, [&](const std::size_t x, const std::size_t y) { return best->value[x] > best->value[y]; });
            active.assign(n, false);
            for (auto i = 0uz; i < std::min(order.size(), static_cast<std::size_t>(limits.topCards)); ++i) {
                active[order[i]] = true;
            }
        }
    }
    defenceStats.nodes += solver.nodes() - started;
    if (not best) {
        ++defenceStats.fellBack;
        return std::nullopt;
    }
    best->nodes = solver.nodes() - started;
    ++defenceStats.found;
    ++defenceStats.byLevel[static_cast<std::size_t>(std::clamp(best->levels, 0, 8))];
    return best;
}

// The card to play: the best of the policy search when it applies and finishes, otherwise `chooseCard`
[[nodiscard]] inline auto chooseDefendingCard(
    const Play& play, const Cards legalCards, const Budget& budget, const std::uint64_t seed) -> int
{
    if (const auto limits = defenceLimits()) {
        if (const auto scores = searchDefence(play, legalCards, defenceMeasure(play), budget, *limits)) {
            return scores->candidates[scores->best()];
        }
    }
    return chooseCard(play, legalCards, budget, seed);
}

} // namespace pref::bot
