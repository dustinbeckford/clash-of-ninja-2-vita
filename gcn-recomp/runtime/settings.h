// The settings page inside the game: language, picture, sound and controls, the same on every platform and in every game.
//
// A frontend describes its rows (add), hands every pad through input() and draws image() over the game's picture while
// the page is open. The page draws itself, so a game needs nothing but a way in: request_open(), called by the game's own
// Options menu, or the shortcut, Z and START held together for half a second.
#pragma once
#include "hw/pad.h"
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace settings {
constexpr int W = 960, H = 544;

struct Row {
    std::string key, tab, label, help;       // key: its name in the file; tab: the heading it stands under
    std::vector<std::string> choices;
    int value = 0;                           // the default, until the file says otherwise
    std::function<void(int)> apply;          // called once by add, then at every change
    bool fixed = false;                      // the value is what this program is, whatever the file says (its text language)
    bool restart = false;                    // the change shows only after the game has started again
    bool shows_buttons = false;              // the page draws which button is which while this row is chosen
};

void load(const std::string& file);          // key=value lines; call before add
void add(Row row);
int value(const char* key, int otherwise = 0);
void set(const char* key, int v);            // a change made elsewhere, such as F11: kept and shown, not applied
void on_restart(std::function<void()> fn);   // starts the program again; without it the page says to do so
// The player's buttons for the game's A B X Y Z L R START, for the pictures on the page. KEYS: names of keys.
enum class Pad { KEYS, PLAYSTATION, XBOX, GAMECUBE, SWITCH };
void buttons(Pad kind, std::vector<std::string> names);

void request_open();                         // from any thread
void close();                                // what has not been confirmed is undone
bool is_open();
void input(PadState& p);                     // the first pad, once a frame; while the page is open the game gets an empty pad
// The page as W x H pixels, R first, premultiplied alpha, top line first; *changed since the last call.
const uint32_t* image(bool* changed);
}  // namespace settings
