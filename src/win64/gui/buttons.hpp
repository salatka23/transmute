#pragma once

#include "win64/gui/offscreen.hpp"

#include <algorithm>
#include <cstdint>

namespace transmute::win64::buttons {

using Word = std::uint32_t;
enum Kind : Word {
    push, default_push, box, auto_box, radio, three, auto_three, group, user, auto_radio
};

inline Word kind(Word style) { return style & 15; }
inline bool is_radio(Word style) { return kind(style)==radio || kind(style)==auto_radio; }
inline Word maximum(Word style) {
    switch (kind(style)) {
    case three: case auto_three: return 2;
    case radio: case auto_radio: case box: case auto_box: return 1;
    default: return 0;
    }
}

inline Word dialog_code(Word style) {
    if (is_radio(style)) return 0x2040; // DLGC_BUTTON | DLGC_RADIOBUTTON
    switch (kind(style)) {
    case group: return 0x100;
    case default_push: return 0x2010;
    case push: return 0x2020;
    default: return 0x2000;
    }
}

struct State {
    Word check{};
    bool pushed{}, keyboard{};
    bool tracking{}; // between press and release

    Word bits(bool focus) const { return check | (pushed ? 4 : 0) | (focus ? 8 : 0); }

    void set_check(Word& style, Word n) {
        check = std::min(n,maximum(style));
        if (is_radio(style)) {
            if (check) style |= 0x10000;
            else style &= ~0x10000u;
        }
    }

    // Distinct offscreen indicators. Drawing uses the guest backing only.
    void draw(offscreen::Surface& canvas, offscreen::Rect area, Word style, bool enabled) const {
        using Color = offscreen::Color;
        const Color ink = enabled ? 0x242424 : 0x888888;
        const Color fill = pushed ? 0xdddddd : 0xffffff;
        if (!maximum(style) || (style & 0x1000)) { // BS_PUSHLIKE
            canvas.fill(area,ink);
            canvas.fill({1,1,area.right-1,area.bottom-1},check ? 0xdddddd : fill);
            return;
        }
        const int cy=area.bottom/2;
        for (int y=-6;y<=6;++y) {
            for (int x=-6;x<=6;++x) {
                int d=x*x+y*y;
                const bool round=is_radio(style);
                if (round && d>40) continue;
                bool edge=round ? d>29 : x==-6 || x==6 || y==-6 || y==6;
                bool mark=check && (round ? d<=10 : check==2 ? y>=-1 && y<=1 && x>=-4 && x<=4 :
                    (x>=-4 && x<=-1 && y>=x+3 && y<=x+4) ||
                    (x>=-1 && x<=4 && y>=1-x && y<=2-x));
                canvas.fill({x+8,y+cy,x+9,y+cy+1},edge || mark ? ink : fill);
            }
        }
    }
};

} // namespace transmute::win64::buttons
