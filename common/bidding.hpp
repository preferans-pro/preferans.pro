// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include "common/common.hpp"

#include <algorithm>
#include <array>
#include <string_view>

namespace pref::bidding {

// The order of actual auction bids. Pass is not a contract and has no rank.
// clang-format off
inline constexpr auto Order = std::array<std::string_view, 28>{
    PREF_SIX PREF_SPADE,   PREF_SIX PREF_CLUB,   PREF_SIX PREF_DIAMOND,   PREF_SIX PREF_HEART,   PREF_SIX,
    PREF_SEVEN PREF_SPADE, PREF_SEVEN PREF_CLUB, PREF_SEVEN PREF_DIAMOND, PREF_SEVEN PREF_HEART, PREF_SEVEN,
    PREF_EIGHT PREF_SPADE, PREF_EIGHT PREF_CLUB, PREF_EIGHT PREF_DIAMOND, PREF_EIGHT PREF_HEART, PREF_EIGHT,
    PREF_MISER,
    PREF_NINE PREF_SPADE,  PREF_NINE PREF_CLUB,  PREF_NINE PREF_DIAMOND,  PREF_NINE PREF_HEART,  PREF_NINE,
    PREF_MISER_WT,         PREF_NINE_WT,
    PREF_TEN PREF_SPADE,   PREF_TEN PREF_CLUB,   PREF_TEN PREF_DIAMOND,   PREF_TEN PREF_HEART,   PREF_TEN};
// clang-format on

[[nodiscard]] constexpr auto rank(const std::string_view bid) -> int
{
    const auto at = std::ranges::find(Order, bid);
    return at == Order.end() ? -1 : static_cast<int>(at - Order.begin());
}

[[nodiscard]] constexpr auto isMisere(const std::string_view bid) -> bool
{ return bid == PREF_MISER or bid == PREF_MISER_WT; }

// Restrictions from the player's own bid. The caller checks the auction floor separately.
[[nodiscard]] constexpr auto mayName(const std::string_view bid, const std::string_view ownBid, const bool final)
    -> bool
{
    if (bid == PREF_PASS) { return not final; }
    if (rank(bid) < 0 or ownBid == PREF_PASS) { return false; }
    if (final) {
        if (bid == PREF_NINE_WT) { return false; }
        if (isMisere(ownBid)) { return bid == ownBid; }
        if (ownBid == PREF_NINE_WT) {
            // Nine WT may be finalized as nine or ten, but not as another special bid.
            return bid.starts_with(PREF_NINE) or bid.starts_with(PREF_TEN);
        }
        return not isMisere(bid) and rank(bid) >= rank(ownBid);
    }
    if (isMisere(ownBid)) { return bid == PREF_MISER_WT; }
    return not isMisere(bid) or ownBid.empty();
}

// Minimum rank that a non-pass auction bid must strictly exceed.
// Forehand may match an opponent's highest bid without lowering the deal's minBid or repeating their own bid.
[[nodiscard]] constexpr auto auctionFloor(
    const std::string_view minBid, const std::string_view ownBid, const int opponentHighestRank, const bool isForehand)
    -> int
{
    auto floor = minBid == PREF_SEVEN ? rank(PREF_SIX) : -1;
    floor = std::max(floor, rank(ownBid));
    if (opponentHighestRank >= 0) {
        floor = std::max(floor, isForehand ? opponentHighestRank - 1 : opponentHighestRank);
    }
    return floor;
}

} // namespace pref::bidding
