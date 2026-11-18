#pragma once
// Issue 049, amendment v3.18 (P2.5e): the FRAME RATE row of PC SETTINGS as plain rules, no game data.
//  - The row's values for a screen: 50 and 60 always; the screen's rate divided by 4, 3 and 2 where that is above 60;
//    the screen's own rate (above 60); UNLOCKED last. Only this rule is in the code (the owner, 2026-11-17).
//  - What the settings file keeps (`frame_rate=`): 50, 60, a number, `screen` or `unlocked`; what is saved changes
//    only when a value is chosen in the menu.
//  - The value in use on a screen for what is saved: a number where the screen's row has it, else the highest value
//    of the row under it; `screen` the screen's own rate; `unlocked` UNLOCKED.
#include <string>
#include <vector>

namespace dw5xl::framerate {
enum class Kind { Number, Screen, Unlocked };

// A value of the row. Number: hz pictures a second (50 = the game's own, no in-between pictures). Screen: the screen's
// own rate (hz). Unlocked: no limit from the game (hz 0). `divisor`: refreshes between two pictures on a fixed-rate
// screen for the screen's even steps (Screen 1, its half 2, ...), 0 where the value is not a whole step (50, and 60
// on a screen it does not divide).
struct Value {
    Kind kind = Kind::Number;
    int hz = 50;
    int divisor = 0;
    bool operator==(const Value &o) const { return kind == o.kind && hz == o.hz && divisor == o.divisor; }
};

// What the settings file keeps.
struct Choice {
    Kind kind = Kind::Number;
    int hz = 50;                                      // Number only
    bool operator==(const Choice &o) const { return kind == o.kind && (kind != Kind::Number || hz == o.hz); }
};

constexpr int kOriginal = 50;                         // the game's own rate, the default

// The screen's rate in whole hertz as the row uses it (59.94 -> 60, 143.98 -> 144); 0 or less: not known (60 used).
int wholeHz(double hz);
// The row for a screen of `screenHz` whole hertz.
std::vector<Value> row(int screenHz);
// The index in `values` of the value in use for `saved`.
int inUse(const Choice &saved, const std::vector<Value> &values);
// What is saved when the player chooses `value`.
Choice choiceOf(const Value &value);
// The settings file's text for a choice, and back. parse() is false for a text it does not know (the caller then
// uses 50 and says so).
std::string text(const Choice &choice);
bool parse(const std::string &text, Choice &out);
// What the row shows for a value: "50", "240", "UNLOCKED".
std::string label(const Value &value);

// ---- In the game only (dw5xl_frame_rate_setting.cpp; not in the unit test):
// The player's choice, shared by the window thread (PC SETTINGS) and the game (the in-between pictures). Read from the
// settings file (`frame_rate=`) at the first call; missing: 50; an unknown text: 50, said once in the log.
Choice current();
// PC SETTINGS: the player chose a value; it is saved in the settings file here.
void choose(const Choice &choice);
// Window thread, every frame: notes the whole hertz of the screen the window is on: the system's rate for that
// display; in a hidden window the test display's, from the display clock the window publishes. (The system may be
// asked from the window's thread only.)
void noteScreen();
// Any thread: the rate noted last; 0 when not known (row() then takes 60).
int screenHz();
// Any thread: the value in use now, for the saved choice on the screen noted last.
Value inUseNow();
}
