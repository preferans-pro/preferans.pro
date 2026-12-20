// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2025 Oleksandr Kozlov

#pragma once

#include "common/common.hpp"
#include "common/proto.hpp"

#include <emscripten/em_types.h>
#include <emscripten/html5.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>

namespace pref {

inline constexpr auto VirtualW = 2560.f;
inline constexpr auto VirtualH = 1440.f;

inline constexpr auto OriginalCardHeight = 726.f;
inline constexpr auto OriginalCardWidth = 500.f;
inline constexpr auto CardAspectRatio = OriginalCardWidth / OriginalCardHeight;
inline constexpr auto CardHeight = VirtualH / 5.f;
inline constexpr auto CardWidth = CardHeight * CardAspectRatio;
inline constexpr auto CardOverlapX = CardWidth * 0.51f;
inline constexpr auto CardOverlapY = CardHeight * 0.24f;
inline constexpr auto CardBorderMargin = VirtualW / 30.f;
inline constexpr auto MyCardBorderMarginY = CardHeight / 10.8f;
inline constexpr auto CardInnerMargin = VirtualW / 100.f;
inline constexpr auto FontSpacing = 1.f;
inline constexpr auto BorderMargin = VirtualW / 52.f;
inline constexpr auto ToolbarButtonSize = VirtualW / 30.f;
inline constexpr auto ScrollBarWidth = static_cast<int>(VirtualW / 106.f);
inline constexpr auto MenuX = VirtualW - CardBorderMargin - CardWidth - CardInnerMargin;

inline constexpr auto SettingsIcon = "";
inline constexpr auto ScoreSheetIcon = "";
inline constexpr auto EnterFullScreenIcon = "";
inline constexpr auto ExitFullScreenIcon = "";
inline constexpr auto PartyMessagesIcon = "\uf086"; // comments
inline constexpr auto SendMessageIcon = "\uf1d8"; // paper plane
inline constexpr auto PartyIcon = "\uf0c0"; // users: the messages of the party in the chat
inline constexpr auto PhrasesIcon = "\uf10d"; // quote-left
inline constexpr auto ScoreboardIcon = "";
inline constexpr auto LadderIcon = "";
inline constexpr auto StatIcon = "";
inline constexpr auto LogoutIcon = "";
inline constexpr auto HandshakeIcon = "";
inline constexpr auto RemoveFriendIcon = "\uf503"; // user-minus
inline constexpr auto MicOnIcon = "";
inline constexpr auto MicOffIcon = "";
inline constexpr auto VoiceOnIcon = "";
inline constexpr auto VoiceOffIcon = "";
inline constexpr auto VoiceVolumeIcon = "\uf1de"; // sliders
inline constexpr auto AbandonGameIcon = "\uf52b"; // door-open: the toolbar's last button during a game
inline constexpr auto PauseIcon = ""; // pause and resume the game
inline constexpr auto ClockIcon = "\uf017"; // clock: the time of day
inline constexpr auto StopwatchIcon = "\uf2f2"; // stopwatch: the time of the game
inline constexpr auto HourglassIcon = "\uf252"; // hourglass-half: the bonus time of a player
inline constexpr auto HourglassEndIcon = "\uf253"; // hourglass-end: no bonus time left, lost on time
inline constexpr auto LeagueIcon = "\uf3ed"; // shield-halved
inline constexpr auto DiamondLeagueIcon = "\uf3a5"; // gem
inline constexpr auto ChampionIcon = "\uf521"; // crown
inline constexpr auto EyeIcon = "";
inline constexpr auto EyeSlashIcon = "";
inline constexpr auto LoginIcon = "\uf2f6"; // right-to-bracket
inline constexpr auto SignUpIcon = "\uf234"; // user-plus
inline constexpr auto ProfileIcon = "\uf007"; // user
inline constexpr auto DeleteAccountIcon = "\uf235"; // user-xmark
inline constexpr auto TermsIcon = "\uf15c"; // file-lines
inline constexpr auto ConfirmIcon = "\uf00c"; // check
inline constexpr auto AnnouncementIcon = "\uf0a1"; // bullhorn
inline constexpr auto WarningIcon = "\uf071"; // triangle-exclamation
inline constexpr auto MaintenanceIcon = "\uf7d9"; // screwdriver-wrench
// The marks of the friends' buttons, glyphs of the fonts of the text (see `TextCodepoints`)
inline constexpr auto CheckMark = "✓"; // accept a friend request
inline constexpr auto CrossMark = "✗"; // decline, withdraw a request, remove a friend
inline constexpr auto Ellipsis = "…"; // a friend request that waits for an answer
inline constexpr int LeftArrowIcon = 0xF112;
inline constexpr int RightArrowIcon = 0xF064;
inline constexpr int DownArrowIcon = 0xF3BE;

inline constexpr auto PREF_SEVEN_OF_SPADES_CARD = 0x1F0A7;
inline constexpr auto PREF_SEVEN_OF_CLUBS_CARD = 0x1F0D7;
inline constexpr auto PREF_SEVEN_OF_DIAMONDS_CARD = 0x1F0C7;
inline constexpr auto PREF_SEVEN_OF_HEARTS_CARD = 0x1F0B7;
inline constexpr auto PREF_EIGHT_OF_SPADES_CARD = 0x1F0A8;
inline constexpr auto PREF_EIGHT_OF_CLUBS_CARD = 0x1F0D8;
inline constexpr auto PREF_EIGHT_OF_DIAMONDS_CARD = 0x01F0C8;
inline constexpr auto PREF_EIGHT_OF_HEARTS_CARD = 0x1F0B8;
inline constexpr auto PREF_NINE_OF_SPADES_CARD = 0x1F0A9;
inline constexpr auto PREF_NINE_OF_CLUBS_CARD = 0x1F0D9;
inline constexpr auto PREF_NINE_OF_DIAMONDS_CARD = 0x1F0C9;
inline constexpr auto PREF_NINE_OF_HEARTS_CARD = 0x1F0B9;
inline constexpr auto PREF_TEN_OF_SPADES_CARD = 0x1F0AA;
inline constexpr auto PREF_TEN_OF_CLUBS_CARD = 0x1F0DA;
inline constexpr auto PREF_TEN_OF_DIAMONDS_CARD = 0x1F0CA;
inline constexpr auto PREF_TEN_OF_HEARTS_CARD = 0x1F0BA;
inline constexpr auto PREF_JACK_OF_SPADES_CARD = 0x1F0AB;
inline constexpr auto PREF_JACK_OF_CLUBS_CARD = 0x1F0DB;
inline constexpr auto PREF_JACK_OF_DIAMONDS_CARD = 0x01F0CB;
inline constexpr auto PREF_JACK_OF_HEARTS_CARD = 0x1F0BB;
inline constexpr auto PREF_QUEEN_OF_SPADES_CARD = 0x1F0AD;
inline constexpr auto PREF_QUEEN_OF_CLUBS_CARD = 0x1F0DD;
inline constexpr auto PREF_QUEEN_OF_DIAMONDS_CARD = 0x1F0CD;
inline constexpr auto PREF_QUEEN_OF_HEARTS_CARD = 0x1F0BD;
inline constexpr auto PREF_KING_OF_SPADES_CARD = 0x1F0AE;
inline constexpr auto PREF_KING_OF_CLUBS_CARD = 0x1F0DE;
inline constexpr auto PREF_KING_OF_DIAMONDS_CARD = 0x1F0CE;
inline constexpr auto PREF_KING_OF_HEARTS_CARD = 0x1F0BE;
inline constexpr auto PREF_ACE_OF_SPADES_CARD = 0x1F0A1;
inline constexpr auto PREF_ACE_OF_CLUBS_CARD = 0x1F0D1;
inline constexpr auto PREF_ACE_OF_DIAMONDS_CARD = 0x1F0C1;
inline constexpr auto PREF_ACE_OF_HEARTS_CARD = 0x1F0B1;

#define PREF_SEVEN_OF_SPADES PREF_SEVEN PREF_OF_ PREF_SPADES
#define PREF_SEVEN_OF_CLUBS PREF_SEVEN PREF_OF_ PREF_CLUBS
#define PREF_SEVEN_OF_DIAMONDS PREF_SEVEN PREF_OF_ PREF_DIAMONDS
#define PREF_SEVEN_OF_HEARTS PREF_SEVEN PREF_OF_ PREF_HEARTS
#define PREF_EIGHT_OF_SPADES PREF_EIGHT PREF_OF_ PREF_SPADES
#define PREF_EIGHT_OF_CLUBS PREF_EIGHT PREF_OF_ PREF_CLUBS
#define PREF_EIGHT_OF_DIAMONDS PREF_EIGHT PREF_OF_ PREF_DIAMONDS
#define PREF_EIGHT_OF_HEARTS PREF_EIGHT PREF_OF_ PREF_HEARTS
#define PREF_NINE_OF_SPADES PREF_NINE PREF_OF_ PREF_SPADES
#define PREF_NINE_OF_CLUBS PREF_NINE PREF_OF_ PREF_CLUBS
#define PREF_NINE_OF_DIAMONDS PREF_NINE PREF_OF_ PREF_DIAMONDS
#define PREF_NINE_OF_HEARTS PREF_NINE PREF_OF_ PREF_HEARTS
#define PREF_TEN_OF_SPADES PREF_TEN PREF_OF_ PREF_SPADES
#define PREF_TEN_OF_DIAMONDS PREF_TEN PREF_OF_ PREF_DIAMONDS
#define PREF_TEN_OF_HEARTS PREF_TEN PREF_OF_ PREF_HEARTS
#define PREF_TEN_OF_CLUBS PREF_TEN PREF_OF_ PREF_CLUBS
#define PREF_JACK_OF_SPADES PREF_JACK PREF_OF_ PREF_SPADES
#define PREF_JACK_OF_CLUBS PREF_JACK PREF_OF_ PREF_CLUBS
#define PREF_JACK_OF_DIAMONDS PREF_JACK PREF_OF_ PREF_DIAMONDS
#define PREF_JACK_OF_HEARTS PREF_JACK PREF_OF_ PREF_HEARTS
#define PREF_QUEEN_OF_SPADES PREF_QUEEN PREF_OF_ PREF_SPADES
#define PREF_QUEEN_OF_CLUBS PREF_QUEEN PREF_OF_ PREF_CLUBS
#define PREF_QUEEN_OF_DIAMONDS PREF_QUEEN PREF_OF_ PREF_DIAMONDS
#define PREF_QUEEN_OF_HEARTS PREF_QUEEN PREF_OF_ PREF_HEARTS
#define PREF_KING_OF_SPADES PREF_KING PREF_OF_ PREF_SPADES
#define PREF_KING_OF_CLUBS PREF_KING PREF_OF_ PREF_CLUBS
#define PREF_KING_OF_DIAMONDS PREF_KING PREF_OF_ PREF_DIAMONDS
#define PREF_KING_OF_HEARTS PREF_KING PREF_OF_ PREF_HEARTS
#define PREF_ACE_OF_SPADES PREF_ACE PREF_OF_ PREF_SPADES
#define PREF_ACE_OF_CLUBS PREF_ACE PREF_OF_ PREF_CLUBS
#define PREF_ACE_OF_DIAMONDS PREF_ACE PREF_OF_ PREF_DIAMONDS
#define PREF_ACE_OF_HEARTS PREF_ACE PREF_OF_ PREF_HEARTS

#define PREF_OK_CLICK 1
#define PREF_NO_CLICK -1

// clang-format off
#define PREF_CARDS \
    PREF_X(PREF_SEVEN_OF_SPADES) PREF_X(PREF_SEVEN_OF_CLUBS) PREF_X(PREF_SEVEN_OF_DIAMONDS) PREF_X(PREF_SEVEN_OF_HEARTS) \
    PREF_X(PREF_EIGHT_OF_SPADES) PREF_X(PREF_EIGHT_OF_CLUBS) PREF_X(PREF_EIGHT_OF_DIAMONDS) PREF_X(PREF_EIGHT_OF_HEARTS) \
    PREF_X(PREF_NINE_OF_SPADES) PREF_X(PREF_NINE_OF_CLUBS) PREF_X(PREF_NINE_OF_DIAMONDS) PREF_X(PREF_NINE_OF_HEARTS) \
    PREF_X(PREF_TEN_OF_SPADES) PREF_X(PREF_TEN_OF_CLUBS) PREF_X(PREF_TEN_OF_DIAMONDS) PREF_X(PREF_TEN_OF_HEARTS) \
    PREF_X(PREF_JACK_OF_SPADES) PREF_X(PREF_JACK_OF_CLUBS) PREF_X(PREF_JACK_OF_DIAMONDS) PREF_X(PREF_JACK_OF_HEARTS) \
    PREF_X(PREF_QUEEN_OF_SPADES) PREF_X(PREF_QUEEN_OF_CLUBS) PREF_X(PREF_QUEEN_OF_DIAMONDS) PREF_X(PREF_QUEEN_OF_HEARTS) \
    PREF_X(PREF_KING_OF_SPADES) PREF_X(PREF_KING_OF_CLUBS) PREF_X(PREF_KING_OF_DIAMONDS) PREF_X(PREF_KING_OF_HEARTS) \
    PREF_X(PREF_ACE_OF_SPADES) PREF_X(PREF_ACE_OF_CLUBS) PREF_X(PREF_ACE_OF_DIAMONDS) PREF_X(PREF_ACE_OF_HEARTS)
// clang-format on

#define PREF_NUMBER_00 "0"
#define PREF_NUMBER_01 "❶"
#define PREF_NUMBER_02 "❷"
#define PREF_NUMBER_03 "❸"
#define PREF_NUMBER_04 "❹"
#define PREF_NUMBER_05 "❺"
#define PREF_NUMBER_06 "❻"
#define PREF_NUMBER_07 "❼"
#define PREF_NUMBER_08 "❽"
#define PREF_NUMBER_09 "❾"
#define PREF_NUMBER_10 "❿"

[[nodiscard]] constexpr auto cardNameCodepoint(const CardNameView cardName) noexcept -> int
{
#define PREF_X(PREF_CARD_NAME)                                                                                         \
    if (cardName == (PREF_CARD_NAME)) { return PREF_CARD_NAME##_CARD; }
    PREF_CARDS
#undef PREF_X
    PREF_DE(cardName);
    std::unreachable();
}

[[nodiscard]] constexpr auto prettifyNumber(const int tricksTaken) noexcept -> std::string_view
{
    switch (tricksTaken) {
    case 0: return PREF_NUMBER_00;
    case 1: return PREF_NUMBER_01;
    case 2: return PREF_NUMBER_02;
    case 3: return PREF_NUMBER_03;
    case 4: return PREF_NUMBER_04;
    case 5: return PREF_NUMBER_05;
    case 6: return PREF_NUMBER_06;
    case 7: return PREF_NUMBER_07;
    case 8: return PREF_NUMBER_08;
    case 9: return PREF_NUMBER_09;
    case 10: return PREF_NUMBER_10;
    }
    std::unreachable();
}

inline constexpr const auto LocalStoragePrefix = "preferans_";

// ♠ - Spades | ♣ - Clubs | ♦ - Diamonds | ♥ - Hearts
// clang-format off
inline constexpr auto BidsRank = std::array{
     PREF_SIX PREF_SPADE,   PREF_SIX PREF_CLUB,   PREF_SIX PREF_DIAMOND,   PREF_SIX PREF_HEART,            PREF_SIX,
   PREF_SEVEN PREF_SPADE, PREF_SEVEN PREF_CLUB, PREF_SEVEN PREF_DIAMOND, PREF_SEVEN PREF_HEART,          PREF_SEVEN,
   PREF_EIGHT PREF_SPADE, PREF_EIGHT PREF_CLUB, PREF_EIGHT PREF_DIAMOND, PREF_EIGHT PREF_HEART,          PREF_EIGHT, PREF_MISER,
    PREF_NINE PREF_SPADE,  PREF_NINE PREF_CLUB,  PREF_NINE PREF_DIAMOND,  PREF_NINE PREF_HEART,           PREF_NINE, PREF_MISER_WT,
            PREF_NINE_WT,  PREF_TEN PREF_SPADE,      PREF_TEN PREF_CLUB, PREF_TEN PREF_DIAMOND, PREF_TEN PREF_HEART, PREF_TEN, PREF_PASS};

inline constexpr auto BidTable = std::array<std::array<std::string_view, 7>, 6>{
{{           "",   PREF_SIX PREF_SPADE,   PREF_SIX PREF_CLUB,   PREF_SIX PREF_DIAMOND,   PREF_SIX PREF_HEART,   PREF_SIX, ""},
 {           "", PREF_SEVEN PREF_SPADE, PREF_SEVEN PREF_CLUB, PREF_SEVEN PREF_DIAMOND, PREF_SEVEN PREF_HEART, PREF_SEVEN, ""},
 {           "", PREF_EIGHT PREF_SPADE, PREF_EIGHT PREF_CLUB, PREF_EIGHT PREF_DIAMOND, PREF_EIGHT PREF_HEART, PREF_EIGHT, ""},
 {PREF_MISER_WT,  PREF_NINE PREF_SPADE,  PREF_NINE PREF_CLUB,  PREF_NINE PREF_DIAMOND,  PREF_NINE PREF_HEART,  PREF_NINE, PREF_MISER},
 { PREF_NINE_WT,   PREF_TEN PREF_SPADE,   PREF_TEN PREF_CLUB,   PREF_TEN PREF_DIAMOND,   PREF_TEN PREF_HEART,   PREF_TEN, PREF_PASS}}};
// clang-format on

inline constexpr auto AllRanks = std::size(BidsRank);

inline constexpr auto BidCellW = VirtualW / 13.f;
inline constexpr auto BidCellH
    = ToolbarButtonSize; // a bid, in a grid of them: lower than a single decision (`layout::PrimaryH`)
inline constexpr auto BidGap = 12.f; // `layout::Gap`
inline constexpr auto BidRows = static_cast<int>(std::size(BidTable));
inline constexpr auto BidCols = static_cast<int>(std::size(BidTable[0]));
inline constexpr auto BidMenuW = BidCols * BidCellW + (BidCols - 1) * BidGap;
inline constexpr auto BidMenuH = BidRows * BidCellH + (BidRows - 1) * BidGap;
inline constexpr auto BidOriginX = (VirtualW - BidMenuW) / 2.f;
inline constexpr auto BidOriginY = (VirtualH - BidMenuH) / 2.f - VirtualH / 10.8f;

enum class GameLang : std::size_t {
    English,
    Ukrainian,
    Russian,
    Count,
};

// clang-format off
#define PREF_GAME_TEXT                                                                                                 \
    PREF_X(ACCEPT, "ACCEPT", "ПРИЙНЯТИ", "ПРИНЯТЬ")                                                                    \
    PREF_X(AcceptTermsToLogIn, "Accept the terms to log in.", "Прийміть умови, щоб увійти.", "Примите условия, чтобы войти.")\
    PREF_X(Agreements, "AGREEMENTS", "ДОМОВЛЕНОСТІ", "СОГЛАШЕНИЯ")                                                     \
    PREF_X(Amber, "Amber", "Бурштин", "Янтарь")                                                                        \
    PREF_X(Arithmetic123, "Arithmetic (1, 2, 3)", "Арифметична (1, 2, 3)", "Арифметическая (1, 2, 3)")                 \
    PREF_X(AskToJoinParty, "Ask to join the party", "Попроситися до групи", "Попроситься в группу")                    \
    PREF_X(AsksToJoinParty, "{} asks to join the party.", "{} просить прийняти до групи.", "{} просит принять в группу.") \
    PREF_X(Assistance, "Assistance", "Допомога", "Помощь")                                                             \
    PREF_X(Atlas, "Atlas", "Атласна", "Атласная")                                                                      \
    PREF_X(Back, "Back", "Назад", "Назад")                                                                            \
    PREF_X(Bluish, "Bluish", "Блакитний", "Голубоватый")                                                               \
    PREF_X(Catch, PREF_CATCH, "Ловлю", "Ловлю")                                                                        \
    PREF_X(CANCEL, "CANCEL", "СКАСУВАТИ", "ОТМЕНА")                                                                    \
    PREF_X(Check, PREF_CHECK, "Перевіряю", "Проверяю")                                                                 \
    PREF_X(Checked, "Checked", "Перевіряється", "Проверяется")                                                         \
    PREF_X(Closed, "Closed", "У темну", "Втёмную")                                                                     \
    PREF_X(ColorScheme, "Color scheme", "Кольорова схема", "Цветовая схема")                                           \
    PREF_X(ConfirmPassword, "Confirm password", "Підтвердіть пароль", "Подтвердите пароль")                            \
    PREF_X(ConfirmTitle, "CONFIRM", "ПІДТВЕРДИТИ", "ПОДТВЕРДИТЬ")                                                      \
    PREF_X(Consolation, "Consolation", "Консоляція", "Консоляция")                                                     \
    PREF_X(CurrentPlayers, "Current players:", "Поточні гравці:", "Текущие игроки:")                                   \
    PREF_X(Cyber, "Cyber", "Кібер", "Кибер")                                                                           \
    PREF_X(DECLINE, "DECLINE", "ВІДХИЛИТИ", "ОТКЛОНИТЬ")                                                               \
    PREF_X(DeclinedInvitation, "{} declined the invitation.", "{} відхилив(ла) запрошення.", "{} отклонил(а) приглашение.") \
    PREF_X(DPW, "D/P/W", "Г/П/В", "Г/П/В")                                                                             \
    PREF_X(Dark, "Dark", "Темний", "Тёмный")                                                                           \
    PREF_X(ChooseName, "Choose a name.", "Придумайте ім'я.", "Придумайте имя.")                                        \
    PREF_X(ChooseNameAndPassword, "Choose a name and password.", "Придумайте ім'я та пароль.", "Придумайте имя и пароль.")\
    PREF_X(ChoosePassword, "Choose a password.", "Придумайте пароль.", "Придумайте пароль.")                           \
    PREF_X(CreateAccount, "Create", "Створити", "Создать")                                                             \
    PREF_X(Date, "DATE", "ДАТА", "ДАТА")                                                                               \
    PREF_X(Deck, "Deck", "Колода", "Колода")                                                                           \
    PREF_X(DiscardSelectedCards, "Discard selected cards?", "Скинути вибрані карти?", "Сбросить выбранные карты?")     \
    PREF_X(DownThree, "Down three", "Без трьох", "Без трёх")                                                           \
    PREF_X(Dracula, "Dracula", "Дракула", "Дракула")                                                                   \
    PREF_X(Draw, "Draw", "Нічия", "Ничья")                                                                             \
    PREF_X(Duration, "DURATION", "ТРИВАЛІСТЬ", "ДЛИТЕЛЬНОСТЬ")                                                         \
    PREF_X(EndThePassing, "End the passing", "Вихід із розпасів", "Выход из распасов")                                 \
    PREF_X(English, "English", "Англійська", "Английский")                                                             \
    PREF_X(Enter, "Enter", "Увійти", "Войти")                                                                          \
    PREF_X(EnterName, "Enter your name.", "Введіть ім'я.", "Введите имя.")                                             \
    PREF_X(EnterNameAndPassword, "Enter your name and password.", "Введіть ім'я та пароль.", "Введите имя и пароль.")  \
    PREF_X(EnterPassword, "Enter your password.", "Введіть пароль.", "Введите пароль.")                                \
    PREF_X(GameOver, "GAME OVER", "КІНЕЦЬ ГРИ", "КОНЕЦ ИГРЫ")                                                          \
    PREF_X(Games, "GAMES", "К-ТЬ ІГОР", "К-ВО ИГР")                                                                    \
    PREF_X(GamesWithoutTalon, "Games without talon", "Ігри без прикупу", "Игры без прикупа")                           \
    PREF_X(Genesis, "Genesis", "Генезис", "Генезис")                                                                   \
    PREF_X(GiveMoreTotal, "Give {} more, total {}", "Віддаю ще {}, всього {}", "Отдаю ещё {}, всего {}")               \
    PREF_X(GoDownThreeTricks, "Go down three tricks?", "Піти без трьох взяток?", "Уйти без трёх взяток?")              \
    PREF_X(HalfWhist, PREF_HALF_WHIST, "Піввіста", "Полвиста")                                                         \
    PREF_X(IfSeasonEndedNow, "If the season ended now: {}", "Якби сезон скінчився: {}", "Если б сезон закончился: {}") \
    PREF_X(Jungle, "Jungle", "Джунглі", "Джунгли")                                                                     \
    PREF_X(Ladder, "LADDER", "ЛІДЕРИ", "ЛИДЕРЫ")                                                                       \
    PREF_X(Language, "Language", "Мова", "Язык")                                                                       \
    PREF_X(Lavanda, "Lavanda", "Лаванда", "Лаванда")                                                                   \
    PREF_X(LeagueBronze, "Bronze", "Бронза", "Бронза")                                                                 \
    PREF_X(LeagueChampion, "Champion", "Чемпіон", "Чемпион")                                                           \
    PREF_X(LeagueDiamond, "Diamond", "Діамант", "Алмаз")                                                               \
    PREF_X(LeagueGold, "Gold", "Золото", "Золото")                                                                     \
    PREF_X(LeagueLead, "You lead the season: {}", "Ви лідер сезону: {}", "Вы лидер сезона: {}")                        \
    PREF_X(LeagueNext, "You're {} — +{} MMR to {}", "У вас {} — +{} рейтингу до {}", "У вас {} — +{} рейтинга до {}")            \
    PREF_X(LeagueNow, "You're {} now", "Зараз у вас {}", "Сейчас у вас {}")                                           \
    PREF_X(LeaguePlatinum, "Platinum", "Платина", "Платина")                                                           \
    PREF_X(LeagueSilver, "Silver", "Срібло", "Серебро")                                                                \
    PREF_X(LogOut, "LOG OUT", "ВИЙТИ З АКАУНТА", "ВЫЙТИ ИЗ АККАУНТА")                                                                        \
    PREF_X(LogOutOfTheAccount, "Log out of your account?", "Вийти з акаунта?", "Выйти из аккаунта?")                   \
    PREF_X(AbandonGameTitle, "ABANDON GAME", "ПОКИНУТИ ГРУ", "ПОКИНУТЬ ИГРУ")                                            \
    PREF_X(AbandonGameQuestion, "Abandon this game?", "Покинути цю гру?", "Покинуть эту игру?")                      \
    PREF_X(                                                                                                            \
        AbandonEndsGame,                                                                                               \
        "The game will end for everyone with the results of the deals played.",                                       \
        "Гра закінчиться для всіх з результатами зіграних роздач.",                                                    \
        "Игра закончится для всех с результатами сыгранных сдач.")                                                     \
    PREF_X(AbandonPenaltyForMe, "On top of them, you will get:", "Понад них ви отримаєте:", "Сверх них вы получите:")  \
    PREF_X(NoMmrPenalty, "There is no MMR penalty.", "Штрафу до рейтингу не буде.", "Штрафа к рейтингу не будет.")              \
    PREF_X(DeleteAccountButton, "DELETE ACCOUNT", "ВИДАЛИТИ АКАУНТ", "УДАЛИТЬ АККАУНТ")                                \
    PREF_X(DeleteAccountTitle, "DELETE ACCOUNT", "ВИДАЛИТИ АКАУНТ", "УДАЛИТЬ АККАУНТ")                             \
    PREF_X(DeleteAccountWarning, "Your account with all its data will be removed.",                                    \
                                 "Ваш акаунт з усіма даними буде видалено.",                                           \
                                 "Ваш аккаунт со всеми данными будет удалён.")                                         \
    PREF_X(DeleteAccountConfirm, "Type your password to confirm.",                                                     \
                                 "Введіть пароль для підтвердження.",                                                  \
                                 "Введите пароль для подтверждения.")                                                  \
    PREF_X(DeleteButton, "DELETE", "ВИДАЛИТИ", "УДАЛИТЬ")                                                              \
    PREF_X(CancelButton, "CANCEL", "СКАСУВАТИ", "ОТМЕНА")                                                              \
    PREF_X(WrongPassword, "Wrong password.", "Невірний пароль.", "Неверный пароль.")                                   \
    PREF_X(FinishTheGameFirst, "Finish the game first.", "Спершу завершіть гру.", "Сначала завершите игру.")           \
    PREF_X(AccountNotDeleted, "The account couldn't be deleted.",                                                      \
                              "Не вдалося видалити акаунт.",                                                           \
                              "Не удалось удалить аккаунт.")                                                           \
    PREF_X(AccountDeleted, "Your account has been deleted.", "Ваш акаунт видалено.", "Ваш аккаунт удалён.")            \
    PREF_X(AccountSuspended, "Your account is suspended.", "Ваш акаунт призупинено.", "Ваш аккаунт приостановлен.")     \
    PREF_X(ServerMaintenance, "The server is under maintenance.\nTry again later.",                                    \
                              "На сервері тривають технічні роботи.\nСпробуйте пізніше.",                              \
                              "На сервере идут технические работы.\nПопробуйте позже.")                                \
    PREF_X(NoGamesDuringMaintenance, "No new games now: the server is under maintenance.",                             \
                                     "Нових ігор зараз немає: на сервері тривають технічні роботи.",                   \
                                     "Новых игр сейчас нет: на сервере идут технические работы.")                      \
    PREF_X(AnnouncementTitle, "ANNOUNCEMENT", "ОГОЛОШЕННЯ", "ОБЪЯВЛЕНИЕ")                                               \
    PREF_X(AdminMessageTitle, "FROM THE ADMINISTRATORS", "ВІД АДМІНІСТРАТОРІВ", "ОТ АДМИНИСТРАТОРОВ")                   \
    PREF_X(AdminWarningTitle, "WARNING", "ПОПЕРЕДЖЕННЯ", "ПРЕДУПРЕЖДЕНИЕ")                                             \
    PREF_X(MaintenanceTitle, "MAINTENANCE", "ТЕХНІЧНІ РОБОТИ", "ТЕХНИЧЕСКИЕ РАБОТЫ")                                   \
    PREF_X(SuspendedUntil, "Until", "До", "До")                                                                          \
    PREF_X(SuspendedForGood, "For good.", "Назавжди.", "Навсегда.")                                                     \
    PREF_X(BanReason, "Reason:", "Причина:", "Причина:")                                                                \
    PREF_X(KickedByAdmin, "An administrator has disconnected you.",                                                     \
                          "Адміністратор від’єднав вас від гри.",                                                       \
                          "Администратор отключил вас от игры.")                                                       \
    PREF_X(LoggedOutByAdmin, "Your session has ended. Log in again.",                                                   \
                             "Ваш сеанс завершено. Увійдіть знову.",                                                    \
                             "Ваш сеанс завершён. Войдите снова.")                                                      \
    PREF_X(AccountDeletedByAdmin, "An administrator has deleted your account.",                                        \
                                  "Адміністратор видалив ваш акаунт.",                                                  \
                                  "Администратор удалил ваш аккаунт.")                                                  \
    PREF_X(ProfileButton, "PROFILE", "ПРОФІЛЬ", "ПРОФИЛЬ")                                                             \
    PREF_X(ProfileTitle, "PROFILE", "ПРОФІЛЬ", "ПРОФИЛЬ")                                                              \
    PREF_X(AvatarSection, "Avatar", "Аватар", "Аватар")                                                                \
    PREF_X(UploadButton, "UPLOAD", "ЗАВАНТАЖИТИ", "ЗАГРУЗИТЬ")                                                         \
    PREF_X(RemoveButton, "REMOVE", "ВИДАЛИТИ", "УДАЛИТЬ")                                                              \
    PREF_X(ChangeNameButton, "CHANGE NAME", "ЗМІНИТИ ІМ'Я", "ИЗМЕНИТЬ ИМЯ")                                            \
    PREF_X(ChangePasswordButton, "CHANGE PASSWORD", "ЗМІНИТИ ПАРОЛЬ", "ИЗМЕНИТЬ ПАРОЛЬ")                               \
    PREF_X(NewName, "New name", "Нове ім'я", "Новое имя")                                                              \
    PREF_X(CurrentPassword, "Current password", "Поточний пароль", "Текущий пароль")                                   \
    PREF_X(NewPassword, "New password", "Новий пароль", "Новый пароль")                                                \
    PREF_X(ConfirmNewPassword, "Confirm new password", "Підтвердіть новий пароль", "Подтвердите новый пароль")        \
    PREF_X(NameChanged, "Your name has been changed.", "Ваше ім'я змінено.", "Ваше имя изменено.")                     \
    PREF_X(PasswordChanged, "Your password has been changed.", "Ваш пароль змінено.", "Ваш пароль изменён.")          \
    PREF_X(AvatarChanged, "Your avatar has been changed.", "Ваш аватар змінено.", "Ваш аватар изменён.")              \
    PREF_X(AvatarRemoved, "Your avatar has been removed.", "Ваш аватар видалено.", "Ваш аватар удалён.")              \
    PREF_X(PrivacySection, "Privacy", "Приватність", "Приватность")                                                    \
    PREF_X(ShowMeInLadder, "Appear in ladder", "Відображатися в лідерах", "Отображаться в лидерах")                    \
    PREF_X(InvalidImage, "This image can't be used.", "Це зображення не підходить.", "Это изображение не подходит.")  \
    PREF_X(ProfileNotChanged, "Something went wrong. Try again.", "Щось пішло не так. Спробуйте ще раз.",             \
                              "Что-то пошло не так. Попробуйте ещё раз.")                                              \
    PREF_X(Login, "LOG IN", "ЛОГІН", "ЛОГИН")                                                                          \
    PREF_X(LoginButton, "Log In", "Логін", "Логин")                                                                    \
    PREF_X(WrongNameOrPassword, "Wrong name or password.", "Невірне ім'я або пароль.",                               \
                                "Неверное имя или пароль.")                                                    \
    PREF_X(LoginFailed, "Login failed.", "Не вдалося увійти.", "Не удалось войти.")                                    \
    PREF_X(LoggingIn, "Logging in...", "Вхід...", "Вход...")                                                           \
    PREF_X(Lost, "Lost", "Поразка", "Поражение")                                                                       \
    PREF_X(MMR, "MMR", "РЕЙТИНГ", "РЕЙТИНГ")                                                                           \
    PREF_X(Miser, PREF_MISER, "Мізéр", "Мизéр")                                                                        \
    PREF_X(MisereCanBeOutbidBy, "Misère can be outbid by", "Мізер перебивається", "Мизер перебивается")                \
    PREF_X(MisereWithoutTalon, "Misère without talon —", "Мізер без прикупу —", "Мизер без прикупа —")                 \
    PREF_X(Nine, "9", "9", "9")                                                                                        \
    PREF_X(NineWTAnd10, "9WT and 10", "9БП и 10", "9БП и 10")                                                          \
    PREF_X(No, "No", "Ні", "Нет")                                                                                      \
    PREF_X(NobodyRanked, "Nobody is ranked yet", "Ще ніхто не в рейтингу", "Пока никто не в рейтинге")                 \
    PREF_X(NoMoreForMe, "No more for me", "Більше не беру", "Моих больше нет")                                         \
    PREF_X(NameIsTaken, "This name is taken.", "Це ім'я вже зайняте.", "Это имя уже занято.")                          \
    PREF_X(NameRules, "Name: 3-10 of a-z, A-Z, 0-9, _-.", "Ім'я: 3-10 з a-z, A-Z, 0-9, _-.", "Имя: 3-10 из a-z, A-Z, 0-9, _-.") \
    PREF_X(None, "", "", "")                                                                                           \
    PREF_X(UnknownGame, "Unknown", "Невідома", "Неизвестная")                                                                    \
    PREF_X(Offer, "Offer", "Запропонувати", "Предложить")                                                              \
    PREF_X(CounterOfferAction, "COUNTER", "СВІЙ ВАРІАНТ", "СВОЙ ВАРИАНТ")                                              \
    PREF_X(OfferClose, "Close offer", "Закрити пропозицію", "Закрыть предложение")                                    \
    PREF_X(OfferTakeMore, "Take more", "Беру ще", "Беру ещё")                                                         \
    PREF_X(OfferGiveMore, "Give more", "Віддаю ще", "Отдаю ещё")                                                       \
    PREF_X(OfferTotalTricks, "Total tricks", "Усього взяток", "Всего взяток")                                          \
    PREF_X(OfferCountUsed, "Already offered", "Вже було запропоновано", "Уже было предложено")                         \
    PREF_X(OfferCountBeyondRemaining, "Fewer tricks remain", "Залишилося менше взяток", "Осталось меньше взяток")     \
    PREF_X(OfferTakeRest, "Take the rest", "Решта мої", "Остальные мои")                                              \
    PREF_X(OfferAccepted, "Offer accepted", "Пропозицію прийнято", "Предложение принято")                              \
    PREF_X(OfferDeclined, "Offer declined", "Пропозицію відхилено", "Предложение отклонено")                           \
    PREF_X(OfferDeclineForDeal, "Don't ask again", "Більше не пропонувати", "Больше не предлагать")                     \
    PREF_X(OfferNoUnusedTricks, "All trick counts have been offered", "Усі варіанти вже запропоновано",               \
           "Все варианты уже предложены")                                                                           \
    PREF_X(Ok, "OK", "OK", "OK")                                                                                       \
    PREF_X(Openly, PREF_OPENLY, "У світлу", "В светлую")                                                               \
    PREF_X(Other, "Other", "Інше", "Другое")                                                                           \
    PREF_X(ScoreboardTitle, "SCOREBOARD", "ТАБЛИЦЯ РЕЗУЛЬТАТІВ", "ТАБЛИЦА РЕЗУЛЬТАТОВ")                              \
    PREF_X(FINDMATCH, "FIND MATCH", "ЗНАЙТИ ГРУ", "НАЙТИ ИГРУ")                                                        \
    PREF_X(PracticeGame, "Practice", "Тренувальна", "Тренировочная")                                                   \
    PREF_X(PracticeLabel, "Practice — Unranked", "Тренування — без рейтингу", "Тренировка — без рейтинга")              \
    PREF_X(PracticeNotRecorded, "Not recorded in statistics", "Не записується в статистику",                           \
           "Не записывается в статистику")                                                                             \
    PREF_X(GameNotRecorded, "This game is not recorded", "Ця гра не записується", "Эта игра не записывается")          \
    PREF_X(PracticeTitle, "PRACTICE", "ТРЕНУВАННЯ", "ТРЕНИРОВКА")                                                       \
    PREF_X(PracticeLeaveFailed, "Could not leave practice.", "Не вдалося вийти з тренування.", "Не удалось выйти из тренировки.") \
    PREF_X(PracticeLeaveTitle, "LEAVE PRACTICE", "ВИЙТИ З ТРЕНУВАННЯ", "ВЫЙТИ ИЗ ТРЕНИРОВКИ")                           \
    PREF_X(PracticeLeaveQuestion, "End this practice game and return to the lobby?",                                   \
        "Завершити тренування й повернутися до лобі?", "Завершить тренировку и вернуться в лобби?")                     \
    PREF_X(BotBadge, "Bot", "Бот", "Бот")                                                                              \
    PREF_X(FRIENDS, "FRIENDS", "ДРУЗІ", "ДРУЗЬЯ")                                                                      \
    PREF_X(AddBot, "ADD BOT", "ДОДАТИ БОТА", "ДОБАВИТЬ БОТА")                                                           \
    PREF_X(AddBotFailed, "Could not add a bot.", "Не вдалося додати бота.", "Не удалось добавить бота.")               \
    PREF_X(FindFriendsTitle, "FIND FRIENDS", "ПОШУК ДРУЗІВ", "ПОИСК ДРУЗЕЙ")                                           \
    PREF_X(PlayerIdLabel, "Your ID", "Ваш ID", "Ваш ID")                                                               \
    PREF_X(FriendIdLabel, "Friend's ID", "ID друга", "ID друга")                                                       \
    PREF_X(CopyPlayerId, "Copy your ID", "Скопіювати ваш ID", "Скопировать ваш ID")                                    \
    PREF_X(SearchRules, "Enter a friend's ID.", "Введіть ID друга.", "Введите ID друга.")                              \
    PREF_X(SearchRulesWhere, "They can find it in their", "Друг знайде його тут:", "Друг найдёт его здесь:")           \
    PREF_X(Searching, "Searching...", "Пошук...", "Поиск...")                                                          \
    PREF_X(NoPlayersFound, "No players found.", "Гравців не знайдено.", "Игроки не найдены.")                          \
    PREF_X(FriendRequests, "Friend requests", "Запити в друзі", "Заявки в друзья")                                     \
    PREF_X(SentRequests, "Sent requests", "Надіслані запити", "Отправленные заявки")                                   \
    PREF_X(Pending, "pending", "очікує", "ожидает")                                                                    \
    PREF_X(FriendMark, "friend", "друг", "друг")                                                                       \
    PREF_X(AddToFriends, "Add to friends", "Додати в друзі", "Добавить в друзья")                                      \
    PREF_X(AcceptFriendRequest, "Accept the friend request", "Прийняти запит у друзі", "Принять заявку в друзья")      \
    PREF_X(DeclineFriendRequest, "Decline the friend request", "Відхилити запит у друзі", "Отклонить заявку в друзья") \
    PREF_X(CancelFriendRequest, "Withdraw the friend request", "Скасувати запит у друзі", "Отменить заявку в друзья")  \
    PREF_X(RemoveFromFriends, "Remove from friends", "Видалити з друзів", "Удалить из друзей")                         \
    PREF_X(CancelFriendRemoval, "Cancel friend removal", "Скасувати видалення з друзів", "Отменить удаление из друзей") \
    PREF_X(RemoveFriendTitle, "REMOVE FRIEND", "ВИДАЛИТИ ДРУГА", "УДАЛИТЬ ДРУГА")                                      \
    PREF_X(ConfirmRemoveFriend, "Remove {} from friends?", "Видалити {} з друзів?", "Удалить {} из друзей?")          \
    PREF_X(TooltipFriendOnline, "Online", "У мережі", "В сети")                                                       \
    PREF_X(TooltipFriendInYourParty, "Online | In your party", "У мережі | У вашій групі", "В сети | В вашей группе") \
    PREF_X(TooltipFriendInParty, "Online | In another party", "У мережі | В іншій групі", "В сети | В другой группе") \
    PREF_X(FriendInYourParty, "In your party", "У вашій групі", "В вашей группе")                                   \
    PREF_X(FriendInParty, "In a party {}/{}", "У групі {}/{}", "В группе {}/{}")                                     \
    PREF_X(FriendInPartyWithOneBot, "In a party with a bot {}/{}", "У групі з ботом {}/{}", "В группе с ботом {}/{}")  \
    PREF_X(FriendInPartyWithBots, "In a party with bots {}/{}", "У групі з ботами {}/{}", "В группе с ботами {}/{}")   \
    PREF_X(FriendPlaysPractice, "Playing a practice game", "Грає тренувальну гру", "Играет тренировочную игру") \
    PREF_X(SpectateFriend, "Watch the game", "Дивитися гру", "Смотреть игру") \
    PREF_X(SpectateFailed, "This game can’t be watched right now.", "Зараз цю гру не можна дивитися.", "Сейчас эту игру нельзя смотреть.") \
    PREF_X(SpectatingEnded, "You’re no longer watching the game.", "Перегляд гри завершено.", "Просмотр игры завершён.") \
    PREF_X(SpectatedBy, "Watching: {}", "Дивляться: {}", "Смотрят: {}") \
    PREF_X(YouAreSpectating, "You’re watching {}", "Ви дивитеся гру: {}", "Вы смотрите игру: {}") \
    PREF_X(StopSpectatingTitle, "STOP WATCHING", "ПРИПИНИТИ ПЕРЕГЛЯД", "ПРЕКРАТИТЬ ПРОСМОТР") \
    PREF_X(StopSpectatingFailed, "Could not stop watching.", "Не вдалося припинити перегляд.", "Не удалось прекратить просмотр.") \
    PREF_X(TooltipFriendDisconnected, "Connection lost", "Зв’язок втрачено", "Связь потеряна")                        \
    PREF_X(TooltipFriendOffline, "Offline | Last seen", "Поза мережею | Був востаннє", "Не в сети | Виден последний раз") \
    PREF_X(LastSeenNever, "never", "ніколи", "никогда")                                                               \
    PREF_X(LastSeenJustNow, "just now", "щойно", "только что")                                                         \
    PREF_X(LastSeenMinutesAgo, "{}m ago", "{} хв тому", "{} мин назад")                                                \
    PREF_X(LastSeenHoursAgo, "{}h ago", "{} год тому", "{} ч назад")                                                   \
    PREF_X(LastSeenDaysAgo, "{}d ago", "{} дн. тому", "{} дн. назад")                                                   \
    PREF_X(WantsToBeFriends, "{} wants to be your friend.", "{} хоче додати вас у друзі.", "{} хочет добавить вас в друзья.") \
    PREF_X(AcceptedFriendRequest, "{} accepted your friend request.", "{} прийняв(ла) ваш запит у друзі.", "{} принял(а) вашу заявку в друзья.") \
    PREF_X(NowFriends, "You are friends now.", "Тепер ви друзі.", "Теперь вы друзья.")                                 \
    PREF_X(NowFriendsWithName, "{}: You are friends now.", "{}: Тепер ви друзі.", "{}: Теперь вы друзья.")                \
    PREF_X(PlayerNotFound, "The player isn't found.", "Гравця не знайдено.", "Игрок не найден.")                       \
    PREF_X(AlreadyFriends, "You are friends already.", "Ви вже друзі.", "Вы уже друзья.")                              \
    PREF_X(FriendRequestAlreadySent, "The request is sent already.", "Запит уже надіслано.", "Заявка уже отправлена.") \
    PREF_X(TooManyFriendRequests, "Too many requests wait for an answer.", "Забагато запитів чекають на відповідь.", "Слишком много заявок ждут ответа.") \
    PREF_X(CantAddYourself, "You can't add yourself.", "Не можна додати себе.", "Нельзя добавить себя.")               \
    PREF_X(HaveAccountLogIn, "Already have an account? Press Log In.", "Вже є акаунт? Натисніть «Логін».", "Уже есть аккаунт? Нажмите «Логин».")\
    PREF_X(InvitationExpired, "The invitation is no longer valid.", "Запрошення вже недійсне.", "Приглашение уже недействительно.") \
    PREF_X(FillLastSeat, "Invite a friend or add a bot", "Запросіть друга або додайте бота", "Пригласите друга или добавьте бота") \
    PREF_X(InviteToParty, "Invite to party", "Запросити до групи", "Пригласить в группу")                              \
    PREF_X(InvitesYouToParty, "{} invites you to a party.", "{} запрошує вас до групи.", "{} приглашает вас в группу.") \
    PREF_X(InvitesYouToPartyFromSpectating, \
           "{} invites you to a party. If you accept, you’ll stop watching the game.", \
           "{} запрошує вас до групи. Якщо прийняти, перегляд гри завершиться.", \
           "{} приглашает вас в группу. Если принять, просмотр игры завершится.") \
    PREF_X(InvitesYouToPartyFromPractice,                                                                              \
           "{} invites you to a party. Accepting ends the practice game.",                                             \
           "{} запрошує вас до групи. Якщо прийняти, тренування завершиться.",                                         \
           "{} приглашает вас в группу. Если принять, тренировка завершится.")                                         \
    PREF_X(LEAVE, "LEAVE", "ВИЙТИ", "ВЫЙТИ")                                                                           \
    PREF_X(LEAVEPARTY, "LEAVE PARTY", "ПОКИНУТИ ГРУПУ", "ПОКИНУТЬ ГРУППУ")                                             \
    PREF_X(NoAccountSignUp, "Don't have an account? Press Sign Up.", "Немає акаунта? Натисніть «Реєстрація».", "Нет аккаунта? Нажмите «Регистрация».")\
    PREF_X(NoFriends, "No friends yet", "Друзів ще немає", "Друзей пока нет")                                          \
    PREF_X(PLAY, "PLAY", "ГРАТИ", "ИГРАТЬ")                                                                            \
    PREF_X(PARTY, "PARTY", "ГРУПА", "ГРУППА")                                                                          \
    PREF_X(PartyInvitePending, "Withdraw the party invite", "Відкликати запрошення до групи", \
          "Отозвать приглашение в группу") \
    PREF_X(PartyIsFull, "The party is full.", "Група заповнена.", "Группа заполнена.")                                 \
    PREF_X(GameIsOn, "The game is on.", "Гра триває.", "Игра продолжается.")                                            \
    PREF_X(PartyJoinRequestPending, "Join request pending\nClick to cancel request", \
          "Запит на вступ очікує відповіді\nНатисніть, щоб скасувати запит", \
          "Запрос на вступление ожидает ответа\nНажмите, чтобы отменить запрос") \
    PREF_X(OddsMakeContract, "Odds: chance to make contract", "Шанси: виконати контракт", "Шансы: выполнить контракт") \
    PREF_X(OddsBidAndAllPass, "Bids: make contract; Pass: non-negative all-pass", \
           "Заявки: виконати контракт; Пас: не в мінус на розпасах", \
           "Заявки: выполнить контракт; Пас: не в минус на распасах") \
    PREF_X(OddsBidAndDefend, "Bids: make contract; Pass: non-negative defence", \
           "Заявки: виконати контракт; Пас: не в мінус у захисті", \
           "Заявки: выполнить контракт; Пас: не в минус в защите") \
    PREF_X(OddsWhistAndPass, "Whist: meet obligation; Pass: beat or tie whist", \
           "Віст: виконати норму; Пас: не гірше за віст", \
           "Вист: выполнить норму; Пас: не хуже виста") \
    PREF_X(OddsWhistAndHalfWhist, "Whist: meet obligation; Half-whist: beat or tie whist", \
           "Віст: виконати норму; Піввіст: не гірше за віст", \
           "Вист: выполнить норму; Полвиста: не хуже виста") \
    PREF_X(OddsCatchAndTrust, "Catch: set declarer; Trust: declarer makes", \
           "Ловлю: посадити; Довіряю: розігрувач виграє", \
           "Ловлю: посадить; Доверяю: разыгрывающий выиграет") \
    PREF_X(OddsCheckAndTrust, "Check: set declarer; Trust: declarer makes", \
           "Перевіряю: посадити; Довіряю: розігрувач виграє", \
           "Проверяю: посадить; Доверяю: разыгрывающий выиграет") \
    PREF_X(OddsMeetWhistObligation, "Odds: meet whist obligation", \
           "Шанси: виконати норму вісту", \
           "Шансы: выполнить норму виста") \
    PREF_X(OddsSetDeclarer, "Odds: set declarer", "Шанси: посадити розігрувача", "Шансы: посадить разыгрывающего") \
    PREF_X(OddsTakeZeroTricks, "Odds: take 0 tricks", "Шанси: взяти 0 взяток", "Шансы: взять 0 взяток") \
    PREF_X(OddsNonNegativeAllPass, "Odds: non-negative all-pass", \
           "Шанси: не в мінус на розпасах", \
           "Шансы: не в минус на распасах") \
    PREF_X(OddsRecommendedDiscard, "Recommended discard", "Рекомендований знос", "Рекомендуемый снос") \
    PREF_X(OddsDownThreeBest, "Recommended: down three", "Рекомендовано: без трьох", "Рекомендовано: без трёх") \
    PREF_X(OddsReasonExpectedScore, "Best estimated score", "Найкращий очікуваний рахунок", "Лучший ожидаемый счёт") \
    PREF_X(OddsReasonLowestBid, "No need to jump to a higher bid", \
           "Не потрібно перестрибувати на вищу заявку", "Нет смысла сразу повышать заявку") \
    PREF_X(OddsReasonAuctionPass, "Bidding higher isn’t worth it", \
           "Підвищувати заявку не варто", "Повышать заявку не стоит") \
    PREF_X(OddsReasonOpenAdvantage, "Clear scoring edge for open play", \
           "Відкрита гра помітно вигідніша", "Открытая игра явно выгоднее") \
    PREF_X(OddsReasonClosedDefault, "No clear edge for open play", \
           "Відкрита гра не має явної переваги", "У открытой игры нет явного преимущества") \
    PREF_X(OddsReasonDownThree, "Known loss looks no worse than playing", \
           "Відомий програш не гірший за гру", "Известный проигрыш не хуже игры") \
    PREF_X(OddsReasonOnlyChoice, "Only legal choice", "Єдиний дозволений вибір", "Единственный допустимый выбор") \
    PREF_X(OddsReasonDiscardScore, "Best-scoring discard and contract", \
           "Найвигідніший знос і контракт", "Самый выгодный снос и контракт") \
    PREF_X(OddsCalculating, "Calculating odds", "Розрахунок шансів", "Расчёт шансов")                                \
    PREF_X(OddsUnavailable, "Odds unavailable", "Не вдалося оцінити шанси", "Не удалось оценить шансы")             \
    PREF_X(ShowDecisionOdds, "Hints & odds", "Підказки та шанси", "Подсказки и шансы")                                 \
    PREF_X(Pass, PREF_PASS, "Пас", "Пас")                                                                              \
    PREF_X(PauseGame, "Pause game", "Пауза", "Пауза")                                                                  \
    PREF_X(GamePaused, "Paused", "Пауза", "Пауза")                                                                     \
    PREF_X(GameTime, "Game time", "Час гри", "Время игры")                                                             \
    PREF_X(GameTimePaused, "Game time (paused)", "Час гри (пауза)", "Время игры (пауза)")                              \
    PREF_X(TimeOfDay, "Time of day", "Час доби", "Время суток")                                                        \
    PREF_X(PausedBy, "Paused by {}", "Пауза від {}", "Паузу поставил(а) {}")                                           \
    PREF_X(PausedByYou, "You paused the game", "Ви призупинили гру", "Вы поставили игру на паузу")                      \
    PREF_X(PausesLeft, "Pauses left: {}", "Пауз залишилося: {}", "Осталось пауз: {}")                                   \
    PREF_X(NoPausesLeft, "You’ve used all 3 pauses", "Ви використали всі 3 паузи", "Вы использовали все 3 паузы")       \
    PREF_X(ResumeGame, "Resume game", "Продовжити гру", "Продолжить игру")                                              \
    PREF_X(ResumeIn, "Resume in {} s", "Продовжити через {} с", "Продолжить через {} с")                                \
    PREF_X(TurnTime, "Turn time", "Час ходу", "Время хода")                                                            \
    PREF_X(BonusTime, "Bonus time", "Бонусний час", "Бонусное время")                                                  \
    PREF_X(NoBonusTimeLeft, "No bonus time left", "Бонусного часу не залишилося", "Бонусного времени не осталось")     \
    PREF_X(                                                                                                            \
        BonusTimeRunning,                                                                                              \
        "Turn time is over: bonus time is running",                                                                    \
        "Час ходу вичерпано: іде бонусний час",                                                                        \
        "Время хода истекло: идёт бонусное время")                                                                     \
    PREF_X(                                                                                                            \
        LoseOnTimeWarning,                                                                                             \
        "If the turn time runs out, you lose on time",                                                                 \
        "Якщо час ходу вичерпається, ви програєте за часом",                                                           \
        "Если время хода истечёт, вы проиграете по времени")                                                           \
    PREF_X(PlayerTimeRanOut, "{}’s time ran out.", "Час гравця {} вичерпано.", "Время игрока {} истекло.")              \
    PREF_X(YouLostOnTime, "You lost on time.", "Ви програли за часом.", "Вы проиграли по времени.")                         \
    PREF_X(YourTimeRanOut, "Your time ran out.", "Ваш час вичерпано.", "Ваше время истекло.")                          \
    PREF_X(PlayerLostOnTime, "{} lost on time.", "{} програв(ла) за часом.", "{} проиграл(а) по времени.")             \
    PREF_X(MmrPenalty, "−{} MMR", "−{} рейтингу", "−{} рейтинга")                                                                \
    PREF_X(MmrBonus, "+{} MMR", "+{} рейтингу", "+{} рейтинга")                                                                  \
    PREF_X(                                                                                                            \
        PenaltyAfterDealsForPlayer,                                                                                    \
        "The game is over with the results of the deals played. On top of them, {} gets:",                            \
        "Гра закінчилася з результатами зіграних роздач. Понад них {} отримує:",                                       \
        "Игра окончена с результатами сыгранных сдач. Сверх них {} получает:")                                         \
    PREF_X(                                                                                                            \
        MmrAfterDealsForMe,                                                                                        \
        "The game is over with the results of the deals played. On top of them, you get:",                            \
        "Гра закінчилася з результатами зіграних роздач. Понад них ви отримуєте:",                                     \
        "Игра окончена с результатами сыгранных сдач. Сверх них вы получаете:")                                        \
    PREF_X(                                                                                                            \
        GameEndsWithCurrentResults,                                                                                    \
        "The game ends with the current results.",                                                                     \
        "Гра закінчується з поточними результатами.",                                                                  \
        "Игра заканчивается с текущими результатами.")                                                                 \
    PREF_X(PassHalfWhistWhist, "Pass, half-whist, whist", "Пас, піввіста, віст", "Пас, полвиста, вист")                \
    PREF_X(Passing, "Passing", "Розпаси", "Распасы")                                                                   \
    PREF_X(PassingProgression, "Passing progression", "Прогресія розпасів", "Прогрессия распасов")                     \
    PREF_X(ForehandMark, "Forehand", "Перша рука", "Первая рука")                                                      \
    PREF_X(Dealer, "dealer", "дилер", "дилер")                                                                         \
    PREF_X(YouAreDealer, "You're the dealer", "Ви дилер", "Вы дилер")                                                  \
    PREF_X(ToolbarPartyMessages, "Chat", "Чат", "Чат")                                                                 \
    PREF_X(PartyTypingOne, "{} is typing…", "{} друкує…", "{} печатает…")                                               \
    PREF_X(PartyTypingMany, "{} are typing…", "{} друкують…", "{} печатают…")                                          \
    PREF_X(ChatParty, "Party", "Група", "Группа")                                                                      \
    PREF_X(ChatTable, "Table", "Стіл", "Стол")                                                                         \
    PREF_X(ChatTableTitle, "TABLE", "СТІЛ", "СТОЛ")                                                                    \
    PREF_X(ChatPhrases, "Phrases", "Фрази", "Фразы")                                                                   \
    PREF_X(ChatPhrasesTitle, "PHRASES", "ФРАЗИ", "ФРАЗЫ")                                                              \
    PREF_X(NoFriendsOnline, "No friends online", "Немає друзів у мережі", "Нет друзей в сети")                         \
    PREF_X(FriendIsOffline, "Your friend is offline", "Вашого друга немає в мережі", "Вашего друга нет в сети")        \
    PREF_X(NoMessages, "No messages yet", "Повідомлень ще немає", "Сообщений пока нет")                                 \
    PREF_X(MessageHint, "Write a message", "Напишіть повідомлення", "Напишите сообщение")                               \
    PREF_X(NoMatchingPhrases, "No matching phrases", "Фраз не знайдено", "Фразы не найдены")                            \
    PREF_X(Password, "Password", "Пароль", "Пароль")                                                                   \
    PREF_X(ShowPassword, "Show password", "Показати пароль", "Показать пароль")                                        \
    PREF_X(HidePassword, "Hide password", "Приховати пароль", "Скрыть пароль")                                         \
    PREF_X(PasswordIsName, "The name and password must be different.", "Ім'я та пароль не повинні збігатися.", "Имя и пароль не должны совпадать.")\
    PREF_X(PasswordRules, "Password: 8-32 characters", "Пароль: 8-32 символи", "Пароль: 8-32 символа")                 \
    PREF_X(PasswordsDiffer, "The passwords don't match.", "Паролі не збігаються.", "Пароли не совпадают.")             \
    PREF_X(PressAcceptToContinue, "Press ACCEPT to continue.", "Натисніть «ПРИЙНЯТИ», щоб продовжити.", "Нажмите «ПРИНЯТЬ», чтобы продолжить.")\
    PREF_X(PressCreateToSignUp, "Press Create to sign up.", "Натисніть «Створити».", "Нажмите «Создать».")             \
    PREF_X(PressEnterToLogIn, "Press Enter to log in.", "Натисніть «Увійти».", "Нажмите «Войти».")                     \
    PREF_X(PlayerName, "Name", "Ім'я", "Имя")                                                                          \
    PREF_X(YouAbandonedTheGame, "You abandoned the game.", "Ви покинули гру.", "Вы покинули игру.")                                \
    PREF_X(PlayerAbandonedTheGame, "{} abandoned the game.", "{} покинув(ла) гру.", "{} покинул(а) игру.")                                \
    PREF_X(Connecting, "Connecting…", "Підключення…", "Подключение…")                                                 \
    PREF_X(Reconnecting, "Reconnecting…", "Перепідключення…", "Переподключение…")                                       \
    PREF_X(UpdatingTheGame, "Updating the game…", "Оновлення гри…", "Обновление игры…")                                \
    PREF_X(GameUpdatedTitle, "UPDATE", "ОНОВЛЕННЯ", "ОБНОВЛЕНИЕ")                                                      \
    PREF_X(                                                                                                            \
        ReloadThePageForUpdate,                                                                                        \
        "The game has been updated. Reload the page to get the new version.",                                          \
        "Гру оновлено. Перезавантажте сторінку, щоб отримати нову версію.",                                            \
        "Игра обновлена. Перезагрузите страницу, чтобы получить новую версию.")                                        \
    PREF_X(                                                                                                            \
        ConnectingCountdown,                                                                                           \
        "Connecting… ({}:{:02})",                                                                                      \
        "Підключення… ({}:{:02})",                                                                                    \
        "Подключение… ({}:{:02})")                                                                                    \
    PREF_X(PlayerIsBusy, "The player is busy.", "Гравець зайнятий.", "Игрок занят.")                                   \
    PREF_X(PlayerIsOffline, "The player is offline.", "Гравець не в мережі.", "Игрок не в сети.")                      \
    PREF_X(Poker, "Poker", "Покерна", "Покерная")                                                                      \
    PREF_X(PoolLength, "Pool length", "Довжина пульки", "Длина пульки")                                                \
    PREF_X(Preferans, "PREFERANS", "ПРЕФЕРАНС", "ПРЕФЕРАНС")                                                           \
    PREF_X(Ranked, "Ranked", "Рейтингова", "Рейтинговая")                                                              \
    PREF_X(ReadTermsToAccept, "Read to the end to accept.", "Дочитайте до кінця, щоб прийняти.", "Дочитайте до конца, чтобы принять.")\
    PREF_X(ResponsibleGreedy, "Responsible/Greedy", "Відповідальний/Жлобський", "Ответственный/Жлобский")              \
    PREF_X(SecondResponsible, "Second responsible", "Відповідає другий", "Отвечает второй")                          \
    PREF_X(Result, "RESULT", "РЕЗУЛЬТАТ", "РЕЗУЛЬТАТ")                                                                 \
    PREF_X(Russian, "Russian", "Російська", "Русский")                                                                 \
    PREF_X(RevealCards, "Reveal cards", "Відкрити карти", "Открыть карты")                                             \
    PREF_X(Reveals, "Reveals", "Відкривається", "Открывается")                                                         \
    PREF_X(RepeatPassword, "Type the password again.", "Введіть пароль ще раз.", "Введите пароль ещё раз.")            \
    PREF_X(SearchingForPlayers, "Searching for players...", "Пошук гравців...", "Поиск игроков...")                    \
    PREF_X(Season, "SEASON", "СЕЗОН", "СЕЗОН")                                                                         \
    PREF_X(AllSeasons, "ALL SEASONS", "УСІ СЕЗОНИ", "ВСЕ СЕЗОНЫ")                                                      \
    PREF_X(SeasonLeague, "Season {}: {}, {} of {}", "Сезон {}: {}, {} з {}", "Сезон {}: {}, {} из {}")                \
    PREF_X(Unranked, "You are unranked: no games yet",                                                                 \
                     "Ви поза рейтингом: ще без ігор",                                                                 \
                     "Вы вне рейтинга: ещё без игр")                                                                   \
    PREF_X(SendPhrase, "Send phrase", "Надіслати фразу", "Отправить фразу")                                            \
    PREF_X(SendMessage, "Send message", "Надіслати повідомлення", "Отправить сообщение")                               \
    PREF_X(PhrasesFieldHint, "Message or find a phrase", "Повідомлення або пошук фраз", "Сообщение или поиск фраз")      \
    PREF_X(ServerIsFull, "The server is full.", "Сервер заповнений.", "Сервер заполнен.")                              \
    PREF_X(ServerIsUnavailable, "The server is unavailable. Try again later.", "Сервер недоступний. Спробуйте пізніше.", "Сервер недоступен. Попробуйте позже.")\
    PREF_X(SignUp, "SIGN UP", "РЕЄСТРАЦІЯ", "РЕГИСТРАЦИЯ")                                                             \
    PREF_X(SignUpButton, "Sign Up", "Реєстрація", "Регистрация")                                                       \
    PREF_X(SignUpFailed, "Sign-up failed.", "Не вдалося зареєструватися.", "Не удалось зарегистрироваться.")           \
    PREF_X(SigningUp, "Signing up...", "Реєстрація...", "Регистрация...")                                              \
    PREF_X(Settings, "SETTINGS", "НАЛАШТУВАННЯ", "НАСТРОЙКИ")                                                          \
    PREF_X(SevenPlayed, "7 (played)", "7 (зіграною)", "7 (сыгранной)")                                                 \
    PREF_X(Music, "Music", "Музика", "Музыка")                                                                          \
    PREF_X(MyMicrophone, "My microphone", "Мій мікрофон", "Мой микрофон")                                              \
    PREF_X(VoiceChat, "Voice chat", "Голосовий чат", "Голосовой чат")                                                  \
    PREF_X(TextChat, "Text chat", "Текстовий чат", "Текстовый чат")                                                    \
    PREF_X(Communication, "Communication", "Спілкування", "Общение")                                                   \
    PREF_X(SettingNotSaved, "Could not save the setting.", "Не вдалося зберегти налаштування.", "Не удалось сохранить настройку.") \
    PREF_X(VoiceVolume, "Voice volume", "Гучність голосу", "Громкость голоса")                                         \
    PREF_X(VoiceVolumeTitle, "VOICE VOLUME", "ГУЧНІСТЬ ГОЛОСУ", "ГРОМКОСТЬ ГОЛОСА")                                    \
    PREF_X(ToolbarEnterFullscreen, "Enter fullscreen", "На весь екран", "На весь экран") \
    PREF_X(ToolbarExitFullscreen, "Exit fullscreen", "Вийти з повноекранного режиму", "Выйти из полноэкранного режима") \
    PREF_X(ToolbarBrowserFullscreen, "Exit fullscreen in the browser", "Вийдіть з повноекранного режиму в браузері", "Выйдите из полноэкранного режима в браузере") \
    PREF_X(ToolbarSettings, "Settings", "Налаштування", "Настройки") \
    PREF_X(ToolbarScoreboard, "Scoreboard", "Таблиця результатів", "Таблица результатов") \
    PREF_X(ToolbarScoreSheet, "Score sheet", "Пулька", "Пулька") \
    PREF_X(ToolbarMakeOffer, "Make an offer", "Зробити пропозицію", "Сделать предложение") \
    PREF_X(ToolbarOfferBlocked, "Blocked for this deal", "Заблоковано до кінця роздачі", "Заблокировано до конца сдачи") \
    PREF_X(ToolbarOfferDealFinished, "Deal over", "Роздачу завершено", "Сдача закончилась") \
    PREF_X(ToolbarOfferBeforePlay, "Card play hasn't started", "Розіграш ще не почався", "Розыгрыш ещё не начался") \
    PREF_X(ToolbarOfferPending, "Offer pending", "Очікується відповідь", "Ожидается ответ") \
    PREF_X(ToolbarOfferWait, "Wait for play to resume", "Зачекайте на продовження гри", "Дождитесь продолжения игры") \
    PREF_X(ToolbarOfferClosedPlay, "Open play or passing only", "Лише відкрита гра чи розпаси", "Только открытая игра или распасы") \
    PREF_X(ToolbarOfferMiserFirstLead, "Wait for the first card of the misère", "Зачекайте на перший хід у мізері", "Дождитесь первого хода в мизере") \
    PREF_X(ToolbarOfferNotPlaying, "Declarer or active whister only", "Лише розігрувач або активний вістуючий", "Только разыгрывающий или активный вистующий") \
    PREF_X(ToolbarOfferNextTurn, "Try again on your next turn", "Спробуйте ще раз у свій наступний хід", "Попробуйте снова в свой следующий ход") \
    PREF_X(ToolbarOfferNotTurn, "Not your turn", "Не ваш хід", "Не ваш ход") \
    PREF_X(ToolbarLogOut, "Log out", "Вийти з акаунта", "Выйти из аккаунта") \
    PREF_X(ToolbarAbandonGame, "Abandon game", "Покинути гру", "Покинуть игру") \
    PREF_X(ToolbarLeavePractice, "Leave practice", "Вийти з тренування", "Выйти из тренировки") \
    PREF_X(ToolbarStopSpectating, "Stop watching", "Припинити перегляд", "Прекратить просмотр") \
    PREF_X(ToolbarReturnToLobby, "Return to lobby", "Повернутися до лобі", "Вернуться в лобби") \
    PREF_X(ToolbarStatistics, "Statistics", "Статистика", "Статистика") \
    PREF_X(ToolbarMuteVoice, "Mute voice chat", "Вимкнути звук голосового чату", "Выключить звук голосового чата") \
    PREF_X(ToolbarUnmuteVoice, "Unmute voice chat", "Увімкнути звук голосового чату", "Включить звук голосового чата") \
    PREF_X(ToolbarMuteMic, "Mute microphone", "Вимкнути мікрофон", "Выключить микрофон") \
    PREF_X(ToolbarUnmuteMic, "Unmute microphone", "Увімкнути мікрофон", "Включить микрофон") \
    PREF_X(ToolbarLadder, "Ladder", "Лідери", "Лидеры") \
    PREF_X(ShowTimeOfDay, "Show time of day", "Показувати час доби", "Показывать время суток")                         \
    PREF_X(ShowPingAndFps, "Show Ping & FPS", "Показувати пінг та част. кадрів", "Показывать пинг и част. кадров")     \
    PREF_X(ShowFps, "Show FPS", "Показувати част. кадрів", "Показывать част. кадров")                                  \
    PREF_X(SlidingPassing, "Sliding passing", "Ковзні розпаси", "Скользящие распасы")                                  \
    PREF_X(Sochi, "Sochi", "Сочинка", "Сочинка")                                                                       \
    PREF_X(SoundEffects, "Sound effects", "Звукові ефекти", "Звуковые эффекты")                                        \
    PREF_X(Stalingrad, "Stalingrad", "Сталінград", "Сталинград")                                                       \
    PREF_X(TakeMoreTotal, "Take {} more, total {}", "Беру ще {}, всього {}", "Беру ещё {}, всего {}")                  \
    PREF_X(TalonBonus, "Talon bonus", "Премія за прикуп", "Премия за прикуп")                                          \
    PREF_X(TalonOnPassing, "Talon on passing", "Прикуп на розпасах", "Прикуп на распасах")                             \
    PREF_X(Ten, "10", "10", "10")                                                                                      \
    PREF_X(TenGame, "Ten game", "Десятерна гра", "Десятерная игра")                                                    \
    PREF_X(Time, "TIME", "ЧАС", "ВРЕМЯ")                                                                               \
    PREF_X(TooltipAssistance, "“American aid”, by analogy with the Marshall\n"                                         \
                              "Plan — once a player reaches the maximum\n"                                             \
                              "pool, they may help others close theirs.\n"                                             \
                              "If a player who has already closed their\n"                                             \
                              "pool gains additional pool points, they\n"                                              \
                              "can “transfer” them to a player who has\n"                                              \
                              "not yet closed (recording the points for\n"                                             \
                              "that player instead). This assistance is\n"                                             \
                              "not free: for each transferred point, the\n"                                            \
                              "assisting player scores 10 whists.",                                                    \
                              "\"Американська допомога\", за аналогією з\n"                                            \
                              "планом Маршалла — після досягнення\n"                                                   \
                              "максимального розміру пульки гравець може\n"                                            \
                              "допомагати іншим закривати її. Якщо гравець,\n"                                         \
                              "який уже закрив пульку, знову отримує очки\n"                                           \
                              "в пульку, він може \"залити\" їх одному з тих,\n"                                       \
                              "хто ще не закрився (записати їх йому\n"                                                 \
                              "замість себе). Допомога не є безкоштовною:\n"                                           \
                              "за кожне передане очко нараховується\n"                                                 \
                              "10 вістів на користь того, хто допомагає.",                                             \
                              "«Американская помощь», по аналогии с\n"                                                 \
                              "планом Маршалла — после достижения\n"                                                   \
                              "максимального размера пули игрок может\n"                                               \
                              "помогать другим закрывать её. Если игрок,\n"                                            \
                              "уже закрывший пулю, снова получает очки\n"                                              \
                              "в пулю, он может «залить» их одному из\n"                                               \
                              "не закрывшихся (записать ему вместо себя).\n"                                           \
                              "Помощь не бесплатна: за каждое переданное\n"                                            \
                              "очко начисляется 10 вистов в пользу\n"                                                  \
                              "помогающего.")                                                                          \
    PREF_X(TooltipVariant, "Sochi is treated as a game against the whister,\n"                                         \
                           "because whisting is difficult in this variant.\n"                                          \
                           "If the whister fails to meet their obligation,\n"                                          \
                           "they are penalized for every missing trick\n"                                              \
                           "at the value of the declared game.",                                                       \
                           "Сочинка вважається грою проти вістуючого,\n"                                               \
                           "бо у цьому варіанті вістувати складно.\n"                                                  \
                           "Якщо вістуючий не виконав зобов'язання,\n"                                                 \
                           "його штрафують за кожну недобрану взятку\n"                                                \
                           "за вартістю оголошеної гри.",                                                              \
                           "Сочинка считается игрой против вистующего,\n"                                              \
                           "поскольку вистование в ней затруднено. Если\n"                                             \
                           "вистующий не выполнил своих обязательств, его\n"                                           \
                           "штрафуют за каждую недобранную взятку исходя из\n"                                         \
                           "стоимости объявленной игры.")                                                              \
    PREF_X(TooltipPoolLength, "The game ends when each player\n"                                                       \
                              "scores 10 points in the pool.",                                                         \
                              "Гра закінчується, коли кожен із гравців\n"                                              \
                              "набирає 10 очок у пульці.",                                                             \
                              "Игра заканчивается, когда каждый из\n"                                                  \
                              "игроков набирает 10 очков в пульке.")                                                   \
    PREF_X(TooltipStalingrad, "On 6♠, whist is mandatory.",                                                            \
                              "При грі 6♠ віст є обов'язковим.",                                                       \
                              "При игре 6♠ вист является обязательным.")                                               \
    PREF_X(TooltipTenGame, "Ten-game is checked — the whisters can verify,\n"                                          \
                           "without risk, whether there is a card layout or\n"                                         \
                           "line of play that can set the declarer.",                                                  \
                           "Десятерна перевіряється — тобто вістуючі,\n"                                               \
                           "нічим не ризикуючи, перевіряють, чи є розклад\n"                                           \
                           "або план розіграшу, що дозволяє посадити\n"                                                \
                           "розігрувача.",                                                                             \
                           "Десятерная проверяется — то есть вистующие,\n"                                             \
                           "ничем не рискуя, проверяют, существует ли расклад\n"                                       \
                           "или план розыгрыша, позволяющий обремизить\n"                                              \
                           "разыгрывающего.")                                                                          \
    PREF_X(TooltipWhist, "Responsible whist — if whisters take fewer\n"                                                \
                         "tricks than required, they are penalized in full:\n"                                         \
                         "the game value for each missing trick.\n"                                                    \
                         "\n"                                                                                          \
                         "Greedy whist — if declarer goes down, whists are\n"                                          \
                         "recorded only for whisters. If one player passes,\n"                                         \
                         "the passer records only for no-trick. If two\n"                                              \
                         "players whist, each records whists and penalties\n"                                          \
                         "only for their own hand.",                                                                   \
                         "Відповідальний віст — недобір вістуючими взяток\n"                                           \
                         "до обов'язкової кількості карається ремізом у\n"                                             \
                         "повному обсязі, тобто за вартістю гри за кожну\n"                                            \
                         "недобрану взятку.\n"                                                                         \
                         "\n"                                                                                          \
                         "Жлобський віст — у разі ремізу розігрувача вісти\n"                                          \
                         "записують лише вістуючі. Якщо один гравець\n"                                                \
                         "сказав пас, пасуючий пише тільки за безвзяття.\n"                                            \
                         "Якщо вістують двоє, кожен записує вісти й\n"                                                 \
                         "ремізи лише за себе.",                                                                       \
                         "Ответственный вист — недобор вистующими взяток до\n"                                         \
                         "обязательного их количества наказывается ремизом в\n"                                        \
                         "полном объёме, то есть в размере стоимости игры за\n"                                        \
                         "каждую недобранную взятку.\n"                                                                \
                         "\n"                                                                                          \
                         "Жлобский вист — в случае ремиза разыгрывающего\n"                                            \
                         "висты записываются только вистующим. Если один из\n"                                         \
                         "игроков объявил пас, то пасующий записывает только\n"                                        \
                         "за безвзятие. Если вистуют двое, каждый из них\n"                                            \
                         "записывает висты и ремизы только за себя.")                                                  \
    PREF_X(TooltipWhistOnEightNine,                                                                                    \
           "On eight- and nine-games, if both defenders whist\n"                                                       \
           "and fail to take the required trick, only the\n"                                                           \
           "second whister is penalized.\n"                                                                            \
           "\n"                                                                                                        \
           "Example: on an eight-game where both defenders\n"                                                          \
           "whist and the declarer takes all 10 tricks, only\n"                                                        \
           "the second whister writes 6 to the dump. The first\n"                                                      \
           "whister was ready to take responsibility alone\n"                                                          \
           "(and play open), while the second whister forced\n"                                                        \
           "closed play and took over the risk.",                                                                      \
           "На восьмерній і дев'ятерній, якщо вістують обидва\n"                                                       \
           "захисники й не беруть обов'язкової взятки, за\n"                                                           \
           "недобір відповідає лише другий вістуючий.\n"                                                               \
           "\n"                                                                                                        \
           "Приклад: замовлено восьмерну, завістували обидва,\n"                                                       \
           "а розігрувач узяв усі 10 взяток — штраф (6 у гору)\n"                                                      \
           "пише тільки другий вістуючий. Перший був готовий\n"                                                        \
           "узяти відповідальність на себе й грати у світлу,\n"                                                        \
           "але другий своїм вістом перевів гру в темну й\n"                                                           \
           "перебрав ризик на себе.",                                                                                  \
           "На восьмерной и девятерной, если вистуют оба\n"                                                            \
           "защитника и не берут обязательную взятку, за\n"                                                            \
           "недобор отвечает только второй вистующий.\n"                                                               \
           "\n"                                                                                                        \
           "Пример: заказана восьмерная, завистовали оба, а\n"                                                         \
           "разыгрывающий взял все 10 взяток — штраф (6 в\n"                                                           \
           "гору) пишет только второй вистующий. Первый был\n"                                                         \
           "готов взять ответственность на себя и сыграть в\n"                                                         \
           "светлую, но второй своим вистом перевёл игру в\n"                                                          \
           "тёмную и принял риск на себя.")                                                                            \
    PREF_X(TooltipPassHalfWhistWhist, "If the player after declarer says pass, the\n"                                  \
                                      "second whister may go half-whist: treat the\n"                                  \
                                      "contract as made and record half of required\n"                                 \
                                      "tricks without play. After half-whist is called,\n"                             \
                                      "the partner who passed may return to whist.\n"                                  \
                                      "For a first-hand passer, this right exists only\n"                              \
                                      "on six- and seven-games, because on an eight-game\n"                            \
                                      "only one trick is required. Once whist is\n"                                    \
                                      "returned, the half-whist player can no longer\n"                                \
                                      "whist; their only possible call is pass.",                                      \
                                      "Якщо гравець після розігрувача сказав пас,\n"                                   \
                                      "другий вістуючий може піти за піввіста - тобто\n"                               \
                                      "визнати контракт зіграним і без розіграшу\n"                                    \
                                      "записати половину обов'язкових взяток. Після\n"                                 \
                                      "заявки піввіста партнер, що пасував, має право\n"                               \
                                      "повернути віст (завістувати). Для гравця, що\n"                                 \
                                      "пасував на першій руці, це право діє лише на\n"                                 \
                                      "шестерних і семерних іграх, бо на восьмерній\n"                                 \
                                      "обов'язкова кількість взяток дорівнює одній.\n"                                 \
                                      "Після повернення віста гравець, який заявив\n"                                  \
                                      "піввіста, втрачає право вістувати; його\n"                                      \
                                      "єдина можлива заявка - пас.",                                                   \
                                      "Если игрок, сидящий следующим за разыгрывающим,\n"                              \
                                      "объявил пас, второй вистующий может уйти за\n"                                  \
                                      "полвиста — то есть признать контракт сыгранным и\n"                             \
                                      "без розыгрыша записать половину обязательного\n"                                \
                                      "количества взяток. После объявления полвиста\n"                                 \
                                      "спасовавший партнёр имеет право вернуть вист\n"                                 \
                                      "(завистовать). Право вернуть вист у игрока,\n"                                  \
                                      "спасовавшего на первой руке, существует только на\n"                            \
                                      "шестерной и семерной играх, поскольку на\n"                                     \
                                      "восьмерной обязательное количество взяток равно\n"                              \
                                      "одной. После возврата виста игрок, ранее\n"                                     \
                                      "объявивший полвиста, теряет право вистовать; его\n"                             \
                                      "единственная возможная заявка — пас.")                                          \
    PREF_X(TooltipWhistPassHalfWhist, "The sequence \"whist, pass, half-whist\" is not\n"                              \
                                      "allowed, because this variant does not use the\n"                               \
                                      "gentleman-whist rules, where open whist is\n"                                   \
                                      "encouraged and first-hand pass is considered good.\n"                           \
                                      "If one player says whist and the other says pass,\n"                            \
                                      "the first player may not switch to half-whist\n"                                \
                                      "after the partner passes.",                                                     \
                                      "Комбінація \"віст, пас, піввіста\" не дозволена,\n"                             \
                                      "бо гра йде без правил джентльменського віста,\n"                                \
                                      "де заохочується гра у світлу, а пас на першій\n"                                \
                                      "руці вважається корисним. Якщо один гравець\n"                                  \
                                      "сказав віст, а інший - пас, перший не може\n"                                   \
                                      "після пасу партнера піти за піввіста.",                                         \
                                      "Комбинация \"вист, пас, полвиста\" не допускается,\n"                           \
                                      "так как игра ведётся без применения правил\n"                                   \
                                      "джентльменского виста, при которых поощряется игра\n"                           \
                                      "в светлую и считается полезным говорить пас на\n"                               \
                                      "первой руке. Если один игрок объявил вист, а\n"                                 \
                                      "другой — пас, первый не может после паса партнёра\n"                            \
                                      "уйти за полвиста.")                                                             \
    PREF_X(TooltipConsolation, "Consolation — a bonus for setting the declarer:\n"                                     \
                               "additional penalty points awarded on top of the\n"                                     \
                               "normal loss. When the declarer goes down, the\n"                                       \
                               "consolation is awarded for each trick short of the\n"                                  \
                               "contract, in the amount equal to the value of one\n"                                   \
                               "trick. For example, if a six-game goes down one,\n"                                    \
                               "each player records the tricks actually taken\n"                                       \
                               "and additionally one more for the undertrick.\n"                                       \
                               "In other words, the whisters score whist points\n"                                     \
                               "for the tricks they actually take, and\n"                                              \
                               "consolation for the actual undertricks, without\n"                                     \
                               "counting the penalty tricks. Consolation is\n"                                         \
                               "recorded by all players, regardless of whether\n"                                      \
                               "they whisted or passed.",                                                              \
                               "Консоляція - це премія за підсад розігрувача:\n"                                       \
                               "додаткові штрафні очки понад звичайного програшу.\n"                                   \
                               "Коли розігрувач іде в реміз, консоляція\n"                                             \
                               "нараховується за кожну недобрану ним взятку\n"                                         \
                               "за вартістю взятки. Наприклад, на шестерній\n"                                         \
                               "без однієї кожен пише за фактично взяті взятки\n"                                      \
                               "і додатково одну - за безвзяття. Тобто\n"                                              \
                               "вістуючі пишуть вісти за взяті взятки, а\n"                                            \
                               "консоляцію - за фактичний підсад, без рахунку\n"                                       \
                               "штрафних взяток. Консоляцію записують усі\n"                                           \
                               "гравці, незалежно від того, вістували чи ні.",                                         \
                               "Консоляция — премия за подсад разыгрывающего,\n"                                       \
                               "дополнительные штрафные очки, начисляемые сверх\n"                                     \
                               "обычного проигрыша. При ремизе разыгрывающего\n"                                       \
                               "консоляция начисляется за каждую недобранную им\n"                                     \
                               "взятку в размере стоимости взятки. Например, при\n"                                    \
                               "подсаде на шестерной без одной каждый пишет за\n"                                      \
                               "фактически взятые взятки и дополнительно одну —\n"                                     \
                               "за безвзятие. Другими словами, вистующие пишут\n"                                      \
                               "висты за фактически взятые взятки, а консоляцию —\n"                                   \
                               "за фактический подсад, без учёта штрафных взяток.\n"                                   \
                               "Консоляцию записывают все игроки, вне зависимости\n"                                   \
                               "от того, вистовали они или нет.")                                                      \
    PREF_X(TooltipDownThree, "A player who has won the bidding may, after taking\n"                                    \
                             "the talon, \"go down three\" without playing the\n"                                      \
                             "hand. In this case, they record \"down three\" in\n"                                     \
                             "the dump at the level of the contract they bid,\n"                                       \
                             "while the whisters record nothing. Sometimes going\n"                                    \
                             "down three is better than, for example, entering a\n"                                    \
                             "passing round.",                                                                         \
                             "Після взяття прикупу розігрувач  може\n"                                                 \
                             "\"піти без трьох\" без розіграшу. У такому разі\n"                                       \
                             "він записує в гору \"без трьох\" на тій грі,\n"                                          \
                             "до якої доторгувався, а вістуючі не пишуть\n"                                            \
                             "нічого. Іноді піти без трьох вигідніше, ніж,\n"                                          \
                             "наприклад, грати розпаси.",                                                              \
                             "Заторговавшийся игрок может после взятия прикупа\n"                                      \
                             "\"уйти без трёх\" без розыгрыша. В этом случае он\n"                                     \
                             "записывает в гору \"без трёх\" на той игре, до\n"                                        \
                             "которой доторговался, а вистующие ничего не пишут.\n"                                    \
                             "Иногда выгоднее уйти без трёх, чем, например,\n"                                         \
                             "играть распасовку.")                                                                     \
    PREF_X(TooltipTalonBonus, "No one should be punished for not knowing how to\n"                                     \
                              "put aces into the talon, nor should that skill be\n"                                    \
                              "rewarded.",                                                                             \
                              "Ніхто не має страждати через невміння\n"                                                \
                              "закладати тузи у прикуп, і саме це вміння\n"                                            \
                              "так само не має винагороджуватися.",                                                    \
                              "Никто не должен страдать из-за неумения класть в\n"                                     \
                              "прикуп тузы, и умение класть в прикуп тузы не\n"                                        \
                              "должно вознаграждаться.")                                                               \
    PREF_X(TooltipTalonOnPassing, "In passing, the two talon cards are turned up one\n"                                \
                                  "at a time for the first two tricks. In a\n"                                         \
                                  "three-player game, they only set the lead suit\n"                                   \
                                  "(card rank is ignored). In a four-player game,\n"                                   \
                                  "each talon card is the dealer's lead and wins the\n"                                \
                                  "trick if it is the highest card of its suit.",                                      \
                                  "При розпасах дві карти прикупу відкриваються по\n"                                  \
                                  "одній на перші дві взятки. У грі втрьох вони лише\n"                                \
                                  "задають масть ходу (номінал не враховується).\n"                                    \
                                  "У грі вчотирьох кожна карта прикупу — це хід\n"                                     \
                                  "здавача, і вона забирає взятку, якщо є найстаршою\n"                                \
                                  "картою своєї масті.",                                                               \
                                  "На распасах две карты прикупа открываются по одной\n"                              \
                                  "на первые две взятки. В игре втроём они лишь\n"                                     \
                                  "задают масть хода (номинал не учитывается).\n"                                      \
                                  "В игре вчетвером каждая карта прикупа — это ход\n"                                  \
                                  "сдающего, и она забирает взятку, если оказывается\n"                                \
                                  "старшей картой своей масти.")                                                       \
    PREF_X(TooltipSlidingPassing, "Sliding passing means that after a passing\n"                                       \
                                  "round, the deal moves to the next player\n"                                         \
                                  "clockwise instead of staying with the\n"                                            \
                                  "previous dealer.",                                                                  \
                                  "Ковзні розпаси — після розпасів здача\n"                                            \
                                  "переходить до наступного гравця по колу\n"                                          \
                                  "(за годинниковою стрілкою), а не лишається\n"                                       \
                                  "за попереднім здавачем.",                                                           \
                                  "Скользящая распасовка — после распасовки сдача\n"                                   \
                                  "переходит к следующему игроку по кругу (по часовой\n"                               \
                                  "стрелке), а не остаётся за предыдущим сдающим.")                                    \
    PREF_X(TooltipPassingProgression, "If passing happens several times in a row,\n"                                   \
                                      "the value of one trick rises each round.\n"                                     \
                                      "The growth is arithmetic, not geometric:\n"                                     \
                                      "each next passing adds one point per trick.\n"                                  \
                                      "So a trick is worth 1 on first passing,\n"                                      \
                                      "2 on second, and 3 on third.",                                                  \
                                      "Якщо розпаси відбуваються кілька разів поспіль,\n"                              \
                                      "вартість однієї взятки зростає від розпасів\n"                                  \
                                      "до розпасів. Зростання йде в арифметичній,\n"                                   \
                                      "а не в геометричній прогресії: кожні\n"                                         \
                                      "наступні розпаси додають по одному очку\n"                                      \
                                      "за взятку. Тобто на перших розпасах за\n"                                       \
                                      "взятку пишуть 1, на других - 2, на третіх - 3.",                                \
                                      "Если распасовка происходит несколько раз подряд,\n"                             \
                                      "стоимость одной взятки увеличивается от распасовки\n"                           \
                                      "к распасовке. Увеличение происходит в\n"                                        \
                                      "арифметической (в отличие от геометрической)\n"                                 \
                                      "прогрессии — цена каждой следующей распасовки\n"                                \
                                      "возрастает на одно очко. Таким образом, за взятку\n"                            \
                                      "на первой распасовке пишут в гору по одному очку,\n"                            \
                                      "на второй — по два, на третьей — по три.")                                      \
    PREF_X(TooltipEndThePassing, "Ending a passing round (single or otherwise) is\n"                                \
                                 "allowed only with a played seven-game or higher.",                                   \
                                 "Вийти з розпасів (одинарних чи будь-яких інших)\n"                                   \
                                 "можна тільки зіграною грою не нижче семерної.",                                      \
                                 "Выход из распасовки (как одинарной, так и любой\n"                                   \
                                 "другой) допускается только сыгранной игрой не\n"                                     \
                                 "ниже семерной.")                                                                     \
    PREF_X(TooltipGamesWithoutTalon, "Misère can be declared without talon to outbid a\n"                              \
                                     "nine-game, and a nine-game without talon to\n"                                   \
                                     "outbid misère without talon.",                                                   \
                                     "Можна оголосити мізер без прикупу, щоб перебити\n"                               \
                                     "дев'ятерну гру, а дев'ятерну без прикупу - щоб\n"                                \
                                     "перебити мізер без прикупу.",                                                    \
                                     "Можно объявить мизер без прикупа, чтобы перебить\n"                              \
                                     "девятерную игру, а девятерную без прикупа — чтобы\n"                             \
                                     "перебить мизер без прикупа.")                                                    \
    PREF_X(TopOfSeason, "TOP OF THE SEASON:", "ТОП СЕЗОНУ:", "ТОП СЕЗОНА:")                                            \
    PREF_X(Total, "TOTAL", "УСЬОГО", "ВСЕГО")                                                                          \
    PREF_X(Trust, PREF_TRUST, "Довіряю", "Доверяю")                                                                    \
    PREF_X(Type, "TYPE", "ТИП", "ТИП")                                                                                 \
    PREF_X(Ukrainian, "Ukrainian", "Українська", "Украинский")                                                         \
    PREF_X(Variant, "Variant", "Різновид", "Разновидность")                                                            \
    PREF_X(Whist, PREF_WHIST, "Віст", "Вист")                                                                          \
    PREF_X(WhistOnEightNine, "Whist on eight and nine", "Віст на 8-й і 9-й", "Вист на 8-й и 9-й")                \
    PREF_X(WhistPassHalfWhist, "Whist, pass, half-whist", "Віст, пас, піввіста", "Вист, пас, полвиста")                \
    PREF_X(Win, "Win", "Перемога", "Победа")                                                                           \
    PREF_X(WinRate, "WIN RATE", "ПЕРЕМОГ", "ПОБЕД")                                                                    \
    PREF_X(Yes, "Yes", "Так", "Да")                                                                                    \
    PREF_X(YourTable, "YOUR TABLE:", "ВАШ СТІЛ:", "ВАШ СТОЛ:")                                                         \
    PREF_X(YourTurn, "Your turn", "Ваш хід", "Ваш ход")                                                                \
    PREF_X(YourTurnFor, "Your turn for", "Ваш хід за", "Ваш ход за")
// clang-format on

enum class GameText : std::size_t {
#define PREF_X(PREF_TEXT_ID, PREF_LANG_EN, PREF_LANG_UA, PREF_LANG_RU) PREF_TEXT_ID,
    PREF_GAME_TEXT
#undef PREF_X
        Count
};

struct Localication {
    GameText id = GameText::None;
    std::string_view en;
    std::string_view ua;
    std::string_view ru;
};

inline constexpr auto localization = std::array{
#define PREF_X(PREF_TEXT_ID, PREF_LANG_EN, PREF_LANG_UA, PREF_LANG_RU)                                                 \
    Localication{GameText::PREF_TEXT_ID, PREF_LANG_EN, PREF_LANG_UA, PREF_LANG_RU},
    PREF_GAME_TEXT
#undef PREF_X
};
static_assert(std::size(localization) == std::to_underlying(GameText::Count));

inline constexpr auto WhistingButtons = std::array{GameText::Whist, GameText::HalfWhist, GameText::Pass};
inline constexpr auto MiserButtons = std::array{GameText::Catch, GameText::Trust};
inline constexpr auto TenGameButtons = std::array{GameText::Check, GameText::Trust};
inline constexpr auto HowToPlayButtons = std::array{GameText::Openly, GameText::Closed};

// The phrases come in sets of files, one file per language (`GameLang`): `<set>-en.txt`, `<set>-ua.txt` and
// `<set>-ru.txt`. Line N of every file of a set is the same phrase, which is how a phrase sent in one
// language is shown in another (`localizePhrase` in client.cpp). The default set is in the repository; the private
// one (`phrases*.txt`) is not: it is embedded only if all three files exist, otherwise the default set is used for
// everyone. Subscribers get the private set, everyone else the default one (`menuPhrases` in client.cpp).
[[nodiscard]] constexpr auto defaultPhrases(const GameLang lang) noexcept -> std::string_view
{
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wc23-extensions"
    static constexpr char en[] = {
#embed "../client/resources/text/default-phrases-en.txt"
    };
    static constexpr char ua[] = {
#embed "../client/resources/text/default-phrases-ua.txt"
    };
    static constexpr char ru[] = {
#embed "../client/resources/text/default-phrases-ru.txt"
    };
#pragma GCC diagnostic pop
    const auto langs = std::array{
        std::string_view{en, sizeof(en)}, std::string_view{ua, sizeof(ua)}, std::string_view{ru, sizeof(ru)}};
    return langs[std::to_underlying(lang)];
}

#if defined(__has_embed)
#if __has_embed("../client/resources/text/phrases-en.txt")                                                             \
    && __has_embed("../client/resources/text/phrases-ua.txt")                                                          \
    && __has_embed("../client/resources/text/phrases-ru.txt")
#define PREF_HAS_PRIVATE_PHRASES 1
#endif
#endif

[[nodiscard]] constexpr auto phrases(const GameLang lang) noexcept -> std::string_view
{
#if defined(PREF_HAS_PRIVATE_PHRASES)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wc23-extensions"
    static constexpr char en[] = {
#embed "../client/resources/text/phrases-en.txt"
    };
    static constexpr char ua[] = {
#embed "../client/resources/text/phrases-ua.txt"
    };
    static constexpr char ru[] = {
#embed "../client/resources/text/phrases-ru.txt"
    };
#pragma GCC diagnostic pop
    const auto langs = std::array{
        std::string_view{en, sizeof(en)}, std::string_view{ua, sizeof(ua)}, std::string_view{ru, sizeof(ru)}};
    return langs[std::to_underlying(lang)];
#else
    return defaultPhrases(lang);
#endif
}

// The terms of use, which a new player reads to the end and accepts before signing up: one file per language, as the
// phrases (`terms-en.txt`, `terms-ua.txt`, `terms-ru.txt`). Every line is a block of its own, which the game wraps: `#
// ` the title, `> ` a note (centered and dimmer), `## ` a heading, `- ` an item of a list, anything else a paragraph.
// A word that starts with `https://` is a link, which a click opens in a new tab. Empty lines are only for reading the
// file.
[[nodiscard]] constexpr auto termsOfUse(const GameLang lang) noexcept -> std::string_view
{
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wc23-extensions"
    static constexpr char en[] = {
#embed "../client/resources/text/terms-en.txt"
    };
    static constexpr char ua[] = {
#embed "../client/resources/text/terms-ua.txt"
    };
    static constexpr char ru[] = {
#embed "../client/resources/text/terms-ru.txt"
    };
#pragma GCC diagnostic pop
    const auto langs = std::array{
        std::string_view{en, sizeof(en)}, std::string_view{ua, sizeof(ua)}, std::string_view{ru, sizeof(ru)}};
    return langs[std::to_underlying(lang)];
}

[[nodiscard]] constexpr auto getCloseReason(const std::uint16_t code) noexcept -> std::string_view
{
    switch (code) {
    case 1000: return "Normal closure";
    case 1001: return "Going away";
    case 1002: return "Protocol error";
    case 1003: return "Unsupported data";
    case 1005: return "No status heceived";
    case 1006: return "Abnormal closure";
    case 1007: return "Invalid payload";
    case 1008: return "Policy violation";
    case 1009: return "Message too big";
    case 1010: return "Mandatory extension";
    case 1011: return "Internal error";
    case 1012: return "Service sestart";
    case 1013: return "Try again later";
    case 1014: return "Bad gateway";
    case 1015: return "TLS handshake failed";
    }
    return "Unknown";
}

// clang-format off
#define PREF_WS_RESULTS \
    PREF_X(SUCCESS) PREF_X(DEFERRED) PREF_X(NOT_SUPPORTED) PREF_X(FAILED_NOT_DEFERRED) PREF_X(INVALID_TARGET) \
    PREF_X(UNKNOWN_TARGET) PREF_X(INVALID_PARAM) PREF_X(FAILED) PREF_X(NO_DATA) PREF_X(TIMED_OUT)

#define PREF_HTML_EVENTS \
    PREF_X(KEYPRESS) PREF_X(KEYDOWN) PREF_X(KEYUP) PREF_X(CLICK) PREF_X(MOUSEDOWN) PREF_X(MOUSEUP) PREF_X(DBLCLICK) PREF_X(MOUSEMOVE) PREF_X(WHEEL) \
    PREF_X(RESIZE) PREF_X(SCROLL) PREF_X(BLUR) PREF_X(FOCUS) PREF_X(FOCUSIN) PREF_X(FOCUSOUT) PREF_X(DEVICEORIENTATION) PREF_X(DEVICEMOTION)   \
    PREF_X(ORIENTATIONCHANGE) PREF_X(FULLSCREENCHANGE) PREF_X(POINTERLOCKCHANGE) PREF_X(VISIBILITYCHANGE) PREF_X(TOUCHSTART)    \
    PREF_X(TOUCHEND) PREF_X(TOUCHMOVE) PREF_X(TOUCHCANCEL) PREF_X(GAMEPADCONNECTED) PREF_X(GAMEPADDISCONNECTED) PREF_X(BEFOREUNLOAD) \
    PREF_X(BATTERYCHARGINGCHANGE) PREF_X(BATTERYLEVELCHANGE) PREF_X(WEBGLCONTEXTLOST) PREF_X(WEBGLCONTEXTRESTORED)         \
    PREF_X(MOUSEENTER) PREF_X(MOUSELEAVE) PREF_X(MOUSEOVER) PREF_X(MOUSEOUT) PREF_X(CANVASRESIZED) PREF_X(POINTERLOCKERROR)
// clang-format on

[[nodiscard]] constexpr auto emResult(const EMSCRIPTEN_RESULT value) noexcept -> std::string_view
{
    switch (value) {
#define PREF_X(PREF_RESULT)                                                                                            \
    case EMSCRIPTEN_RESULT_##PREF_RESULT: return #PREF_RESULT;
        PREF_WS_RESULTS
#undef PREF_X
    }
    return "UNKNOWN";
}

[[nodiscard]] constexpr auto htmlEvent(const int value) noexcept -> std::string_view
{
    switch (value) {
#define PREF_X(PREF_EVENT)                                                                                             \
    case EMSCRIPTEN_EVENT_##PREF_EVENT: return #PREF_EVENT;
        PREF_HTML_EVENTS
#undef PREF_X
    }
    return "UNKNOWN";
}

} // namespace pref
