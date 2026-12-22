#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/message_acp.hpp"
#include "win64/gui/offscreen.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <vector>

namespace transmute::win64 {

// The status control owns each part's text. No guest string pointer is kept
// across messages. Right edges are client coordinates or -1 for full width.
struct StatusBar {
    struct Part {
        int edge{-1};
        unsigned type{};
        std::u16string text;
        Va data{};
    };
    std::vector<Part> parts{1};
    Part simple_part;
    bool simple{};

    offscreen::Rect rect(unsigned i, offscreen::Rect area) const {
        auto edge = [&](unsigned n) {
            return parts[n].edge < 0 ? area.right : std::min(area.right, parts[n].edge);
        };
        return {i ? edge(i - 1) : 0, 0, edge(i), area.bottom};
    }

    void draw(offscreen::Surface& surface, offscreen::Rect area) const {
        surface.fill(area, 0xf0f0f0);
        auto draw_part = [&](const Part& part, offscreen::Rect r) {
            if (r.empty()) return;
            if (!(part.type & 0x100)) surface.fill({r.left, 0, r.left + 1, r.bottom}, 0xaaaaaa);
            surface.text(std::array{r}, r.left + 3, 2, part.text, 0, 0xf0f0f0, false);
        };
        if (simple) draw_part(simple_part, area);
        else for (unsigned i = 0; i < parts.size(); ++i) draw_part(parts[i], rect(i, area));
        surface.present();
    }

    std::optional<Va> message(Call& c, unsigned id, Va first, Va second, offscreen::Rect area) {
        switch (id) {
        case 0x404: { // SB_SETPARTS
            if (!first || first > 256 || !second) return 0;
            std::vector<int> edges(first);
            c.memory.read(second, edges.data(), edges.size() * sizeof(int));
            parts.resize(first);
            for (unsigned i = 0; i < first; ++i) parts[i].edge = edges[i];
            return 1;
        }
        case 0x406: { // SB_GETPARTS
            if (second && first) {
                std::vector<int> edges(std::min<Va>(parts.size(), first));
                for (unsigned i = 0; i < edges.size(); ++i) edges[i] = parts[i].edge;
                c.memory.write(second, edges.data(), edges.size() * sizeof(int));
            }
            return parts.size();
        }
        case 0x407: c.memory.write(second, std::array<int, 3>{1, 1, 1}); return 1;
        case 0x409: simple = first != 0; return 1;
        case 0x40a:
            if (first >= parts.size()) return 0;
            c.memory.write(second, rect(unsigned(first), area));
            return 1;
        case 0x401: case 0x402: case 0x403:
        case 0x40b: case 0x40c: case 0x40d: {
            const bool wide = id>=0x40b;
            unsigned index = first & 0xff;
            if (index >= parts.size() && index != 255) return 0;
            auto& part = index == 255 ? simple_part : parts[index];
            if (id == 0x401 || id == 0x40b) { // SB_SETTEXTA/W
                part.type = first & 0xff00;
                part.data = second;
                part.text.clear();
                if (second && !(part.type & 0x1000))
                    part.text = wide ? c.wide(second,65536) : acp::decode(c.narrow(second,65536));
                return 1;
            }
            const bool get = id == 0x402 || id == 0x40d;
            if (get && (part.type & 0x1000)) return part.data;
            if (wide) {
                if (get && second)
                    c.memory.write(second,part.text.c_str(),(part.text.size()+1)*2);
                return (part.type << 16) | part.text.size();
            }
            auto text = utf8(part.text);
            if (text.size()>65535) text.resize(65535);
            if (get && second) c.memory.write(second,text.c_str(),text.size()+1);
            return (part.type << 16) | text.size();
        }
        case 0x40e: return simple;
        default: return std::nullopt;
        }
    }
};

} // namespace transmute::win64
