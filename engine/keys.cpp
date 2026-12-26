#include "keys.h"
#include <cstring>
#include <map>

namespace qv {

int keyByName(const std::string &n)
{
    static const std::map<std::string, int> k = {
        {"esc", 1}, {"minus", 12}, {"equal", 13}, {"backspace", 14}, {"tab", 15}, {"enter", 28}, {"ret", 28}, {"ctrl", 29},
        {"semicolon", 39}, {"apostrophe", 40}, {"grave", 41}, {"shift", 42}, {"backslash", 43}, {"comma", 51}, {"dot", 52},
        {"slash", 53}, {"rshift", 54}, {"alt", 56}, {"space", 57}, {"spc", 57}, {"capslock", 58}, {"numlock", 69},
        {"rctrl", 97}, {"print", 99}, {"ralt", 100}, {"altgr", 100}, {"home", 102}, {"up", 103}, {"pageup", 104}, {"left", 105},
        {"right", 106}, {"end", 107}, {"down", 108}, {"pagedown", 109}, {"insert", 110}, {"delete", 111}, {"mute", 113},
        {"volumedown", 114}, {"volumeup", 115}, {"pause", 119}, {"super", 125}, {"meta", 125}, {"win", 125}, {"menu", 127},
    };
    if (auto i = k.find(n); i != k.end()) return i->second;
    if (n.size() == 1) return keyForChar(n[0]).first;
    if (n[0] == 'f' && n.size() <= 3) {
        int f = atoi(n.c_str() + 1);
        if (f >= 1 && f <= 10) return 58 + f;
        if (f == 11 || f == 12) return 76 + f;
    }
    return 0;
}

std::vector<int> parseChord(const std::string &s)
{
    std::vector<int> out;
    for (size_t i = 0; i <= s.size();) {
        size_t e = s.find('+', i);
        if (e == std::string::npos) e = s.size();
        if (e == i) return {};
        int k = keyByName(s.substr(i, e - i));
        if (!k) return {};
        out.push_back(k);
        i = e + 1;
    }
    return out;
}

std::pair<int, bool> keyForChar(char c)
{
    static const char *plain[] = {"\0331234567890-=\b\t", "qwertyuiop[]\n", "asdfghjkl;'`", "\\zxcvbnm,./"};
    static const char *shifted[] = {"\033!@#$%^&*()_+\b\t", "QWERTYUIOP{}\n", "ASDFGHJKL:\"~", "|ZXCVBNM<>?"};
    static const int first[] = {1, 16, 30, 43};
    if (c == ' ') return {57, false};
    if (!c) return {0, false};
    for (int r = 0; r < 4; r++) {
        if (const char *p = strchr(plain[r], c)) return {first[r] + static_cast<int>(p - plain[r]), false};
        if (const char *p = strchr(shifted[r], c)) return {first[r] + static_cast<int>(p - shifted[r]), true};
    }
    return {0, false};
}

int keyByScancode(unsigned code)
{
    static const std::map<unsigned, int> later = {
        {0x10, 165}, {0x19, 163}, {0x1C, 96}, {0x1D, 97}, {0x20, 113}, {0x21, 140}, {0x22, 164}, {0x24, 166}, {0x2E, 114}, {0x30, 115}, {0x32, 172},
        {0x35, 98}, {0x37, 99}, {0x38, 100}, {0x45, 69}, {0x46, 119}, {0x47, 102}, {0x48, 103}, {0x49, 104}, {0x4B, 105}, {0x4D, 106}, {0x4F, 107},
        {0x50, 108}, {0x51, 109}, {0x52, 110}, {0x53, 111}, {0x5B, 125}, {0x5C, 126}, {0x5D, 127}, {0x5E, 116}, {0x65, 217}, {0x69, 159}, {0x6A, 158},
    };
    if (code & 0x100) { auto i = later.find(code & 0xFF); return i == later.end() ? 0 : i->second; }
    switch (code) {
    case 0x45: return 119;                             // Pause; Num Lock is the one with 0x100
    case 0x54: return 99;                              // Print Screen while Alt is down
    case 0x56: case 0x57: case 0x58: return static_cast<int>(code);
    case 0x70: return 93; case 0x73: return 89; case 0x79: return 92; case 0x7B: return 94; case 0x7D: return 124;       // Japanese keyboards
    }
    return code <= 0x53 ? static_cast<int>(code) : 0;
}

} // namespace qv
