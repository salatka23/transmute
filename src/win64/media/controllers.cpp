#include "win64/media/controllers.hpp"

#include <fstream>
#include <sstream>

namespace transmute::win64::media {

const std::array<Controllers::Slot, Controllers::slots>& Controllers::read(Context& x) {
    const auto& source = x.core.controllers;
    if (source.empty()) return now_;
    auto before = now_;
    if (source == "host") read_host_controllers(now_);
    else read_file(source);
    for (unsigned i = 0; i < slots; ++i) {
        now_[i].changes = before[i].changes;
        if (now_[i].connected && (!before[i].connected || !(now_[i].pad == before[i].pad))) ++now_[i].changes;
    }
    return now_;
}

// A line for each controller: its slot and what is not at rest, as in
//   0 buttons=0x1000 lt=255 lx=-32768 wireless charge=2
void Controllers::read_file(const std::string& path) {
    std::ifstream in(path);
    std::stringstream all;
    all << in.rdbuf();
    if (all.str() == text_) return;
    text_ = all.str();
    now_ = {};
    for (std::string line; std::getline(all, line);) {
        std::istringstream words(line);
        unsigned slot = slots;
        if (!(words >> slot) || slot >= slots) continue;
        auto& s = now_[slot];
        s.connected = s.motors = true;
        for (std::string word; words >> word;) {
            const auto equals = word.find('=');
            const auto name = word.substr(0, equals);
            const auto value = equals == word.npos ? 0 : std::strtol(word.c_str() + equals + 1, nullptr, 0);
            if (name == "buttons") s.pad.buttons = Word(value);
            else if (name == "lt") s.pad.left_trigger = Byte(value);
            else if (name == "rt") s.pad.right_trigger = Byte(value);
            else if (name == "lx") s.pad.lx = std::int16_t(value);
            else if (name == "ly") s.pad.ly = std::int16_t(value);
            else if (name == "rx") s.pad.rx = std::int16_t(value);
            else if (name == "ry") s.pad.ry = std::int16_t(value);
            else if (name == "wireless") s.wired = false;
            else if (name == "charge") s.charge = Dword(value);
        }
    }
}

// A file takes note of it. The motors of real controllers stay still.
void Controllers::rumble(Context& x, unsigned slot, Word left, Word right) {
    if (!now_[slot].motors || x.core.controllers == "host") return;
    std::ofstream(x.core.controllers + ".motors", std::ios::app) << slot << ' ' << left << ' ' << right << '\n';
}

} // namespace transmute::win64::media
