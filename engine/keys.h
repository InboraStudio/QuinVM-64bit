// keys.h -- key names, for the command line and the tests.
#pragma once
#include <string>
#include <utility>
#include <vector>

namespace qv {
int keyByName(const std::string &name);                // Linux key code, 0 = unknown
std::vector<int> parseChord(const std::string &s);     // "ctrl+shift+t"; empty = not understood
std::pair<int, bool> keyForChar(char c);               // US layout: key and whether Shift is held
int keyByScancode(unsigned code);                      // as Windows gives it, 0x100 for the keys that came later. 0: none, or not a real key
}
