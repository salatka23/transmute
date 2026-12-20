#pragma once

#include "win64/memory.hpp"

#include <cstdint>
#include <optional>

namespace transmute::win64::shell_images {

// A private image index has the same meaning in each system image list.
// Public SIID values are identifiers, not offsets in an HIMAGELIST.
enum Glyph : unsigned {
    document, text, application, folder, open_folder, drive, network, printer,
    shortcut, archive, image, audio, video, computer, users, settings, recycle,
    warning, information, error, shield, count
};

struct Handles { Va list{}, icon{}; };
inline constexpr char16_t location[]=u"C:\\Windows\\System32\\shell32.dll";

inline std::optional<Glyph> stock(unsigned id) {
    switch (id) {
    case 0: return document;
    case 1: return text;
    case 2: case 82: return application;
    case 3: case 75: return folder;
    case 4: case 76: return open_folder;
    case 5: case 6: case 7: case 8: case 9: case 10: case 11: case 12:
    case 58: case 59: case 132: case 133: case 140: return drive;
    case 13: case 15: case 17: case 28: case 51: case 103: case 104: return network;
    case 16: case 50: case 52: case 53: case 54: return printer;
    case 29: return shortcut;
    case 31: case 32: case 84: return recycle;
    case 57: case 105: return archive;
    case 71: case 40: return audio;
    case 72: return image;
    case 73: return video;
    case 77: return shield;
    case 78: return warning;
    case 23: case 79: return information;
    case 80: return error;
    case 94: case 95: return computer;
    case 96: return users;
    case 106: return settings;
    default: return {};
    }
}

} // namespace transmute::win64::shell_images
