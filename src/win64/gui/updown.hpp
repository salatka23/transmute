#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/offscreen.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace transmute::win64::controls {

// The up-down control (msctls_updown32), following the Microsoft Learn
// UDM_* reference. The default range is 100 at the bottom to 0 at the top.
// With UDS_SETBUDDYINT a position change rewrites the buddy's text.
struct UpDown {
    using Word=std::uint32_t;
    static constexpr Word set_buddy_int=2, no_thousands=0x80, horizontal=0x40;
    int low{100}, high{0}, position{};
    Word base{10};
    Va buddy{};
    std::vector<std::array<Word,2>> accel{{0,1}};
    bool unicode{true};
    bool text_changed{};

    int clamp(std::int64_t value) const {
        return int(std::clamp<std::int64_t>(value,std::min(low,high),std::max(low,high)));
    }

    int move(std::int64_t value) {
        const auto old=position;
        position=clamp(value);
        text_changed=true;
        return old;
    }

    // The buddy text for the current position: decimal with thousands
    // separators unless UDS_NOTHOUSANDS, or 0x-prefixed hexadecimal.
    std::u16string text(Word style) const {
        std::string digits;
        if (base==16) {
            char buffer[16];
            std::snprintf(buffer,sizeof buffer,"0x%04X",unsigned(position));
            digits=buffer;
        } else {
            auto magnitude=std::to_string(position<0 ? -std::int64_t(position) : std::int64_t(position));
            if (!(style&no_thousands))
                for (int i=int(magnitude.size())-3;i>0;i-=3) magnitude.insert(std::size_t(i),",");
            digits=(position<0 ? "-" : "")+magnitude;
        }
        return {digits.begin(),digits.end()};
    }

    std::optional<Va> message(Call& c,Word id,Va w,Va l) {
        auto& m=c.memory;
        switch (id) {
        case 0x465: // UDM_SETRANGE: LOWORD upper, HIWORD lower
            high=std::int16_t(l);
            low=std::int16_t(l>>16);
            position=clamp(position);
            return 0;
        case 0x466: return Word(std::uint16_t(high))|(Word(std::uint16_t(low))<<16);
        case 0x467: return Word(std::uint16_t(move(std::int16_t(l))));
        case 0x468: return Word(std::uint16_t(position));
        case 0x469: return std::exchange(buddy,w);
        case 0x46a: return buddy;
        case 0x46b: { // UDM_SETACCEL
            if (!l || !w || w>256) return 0;
            accel.assign(std::size_t(w),{});
            m.read(l,accel.data(),accel.size()*sizeof(accel[0]));
            return 1;
        }
        case 0x46c: { // UDM_GETACCEL
            const auto n=std::min<std::size_t>(std::size_t(w),accel.size());
            if (l && n) m.write(l,accel.data(),n*sizeof(accel[0]));
            return accel.size();
        }
        case 0x46d:
            if (w!=10 && w!=16) return 0;
            text_changed=true;
            return std::exchange(base,Word(w));
        case 0x46e: return base;
        case 0x46f:
            low=int(w);
            high=int(l);
            position=clamp(position);
            return 0;
        case 0x470:
            if (w) m.write<std::int32_t>(w,low);
            if (l) m.write<std::int32_t>(l,high);
            return 0;
        case 0x471: return Word(move(std::int32_t(l)));
        case 0x472:
            if (l) m.write<std::int32_t>(l,0);
            return Word(position);
        case 0x2005: return std::exchange(unicode,w!=0);
        case 0x2006: return unicode;
        default: return {};
        }
    }

    void draw(offscreen::Surface& canvas,offscreen::Rect area,Word style) const {
        canvas.fill(area,0xf0f0f0u);
        const bool across=style&horizontal;
        const int mid=across ? area.right/2 : area.bottom/2;
        auto arrow=[&](offscreen::Rect box,bool forward) {
            const int cx=(box.left+box.right)/2, cy=(box.top+box.bottom)/2;
            for (int i=0;i<3;++i) {
                if (across) {
                    const int x=forward ? cx-1+i : cx+1-i;
                    canvas.fill({x,cy-i,x+1,cy+i+1},0x202020u);
                } else {
                    const int y=forward ? cy+1-i : cy-1+i;
                    canvas.fill({cx-i,y,cx+i+1,y+1},0x202020u);
                }
            }
        };
        if (across) {
            canvas.fill({mid,0,mid+1,area.bottom},0xa0a0a0u);
            arrow({0,0,mid,area.bottom},false);
            arrow({mid,0,area.right,area.bottom},true);
        } else {
            canvas.fill({0,mid,area.right,mid+1},0xa0a0a0u);
            arrow({0,0,area.right,mid},true);
            arrow({0,mid,area.right,area.bottom},false);
        }
        canvas.present();
    }
};

} // namespace transmute::win64::controls
