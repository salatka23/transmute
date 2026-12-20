#pragma once

#include "win64/gui/events.hpp"
#include "win64/gui/offscreen.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>

namespace transmute::win64::controls {

struct Progress {
    using Word=std::uint32_t;
    static constexpr Word automatic=0xff000000;
    struct Range { int low{},high{100}; } range;
    int position{},step{10};
    Word state{1},paper{automatic},ink{automatic};
    Va timer{};
    unsigned phase{};
    bool dirty{};

    Word limits(int low,int high) {
        if (high<=low) return 0;
        auto old=std::uint16_t(range.low)|(Word(range.high)<<16);
        range={low,high};
        position=std::clamp(position,low,high);
        dirty=true;
        return old;
    }

    int move(std::int64_t value,bool wrap=false) {
        if (wrap && value>range.high) value=range.low;
        dirty=true;
        return std::exchange(position,int(std::clamp<std::int64_t>(value,range.low,range.high)));
    }

    std::optional<Va> message(Call& c,events::Timers& timers,Va hwnd,Word style,Word id,Va w,Va l) {
        switch (id) {
        case 0x401: return limits(std::uint16_t(l),std::uint16_t(l>>16));
        case 0x402: return move(int(w));
        case 0x403: return move(std::int64_t(position)+int(w));
        case 0x404: return std::exchange(step,int(w));
        case 0x405: return move(std::int64_t(position)+step,true);
        case 0x406: return limits(int(w),int(l));
        case 0x407:
            if (l) c.memory.write(l,range);
            return w ? range.low : range.high;
        case 0x408: return position;
        case 0x409: dirty=true; return std::exchange(ink,Word(l));
        case 0x40a: // PBM_SETMARQUEE. Use the guest timer queue, no host display loop.
            if (timer) timers.pending.erase({hwnd,std::exchange(timer,0)});
            if ((style&8) && w) {
                Va id=1;
                while (timers.pending.contains({hwnd,id})) ++id;
                timer=timers.set(hwnd,id,l ? Word(l) : 30u,0);
            }
            phase=0;
            dirty=true;
            return 1;
        case 0x40d: return step;
        case 0x40e: return paper;
        case 0x40f: return ink;
        case 0x410:
            if (w<1 || w>3) return 0;
            dirty=true;
            return std::exchange(state,Word(w));
        case 0x411: return state;
        case 0x2001: dirty=true; return std::exchange(paper,Word(l));
        case 0x113:
            if (!timer || w!=timer) return {};
            ++phase;
            dirty=true;
            return 0;
        default: return {};
        }
    }

    void draw(offscreen::Surface& canvas,offscreen::Rect area,Word style) const {
        auto bg=paper==automatic ? 0xf0f0f0u : paper;
        auto fg=ink==automatic ? (state==2 ? 0x3030c0u : state==3 ? 0x00c0f0u : 0x00a040u) : ink;
        canvas.fill(area,bg);
        const bool vertical=style&4;
        const int length=vertical ? area.bottom : area.right;
        const int breadth=vertical ? area.right : area.bottom;
        auto fill=[&](int from,int to) {
            if (vertical) canvas.fill({0,length-to,breadth,length-from},fg);
            else canvas.fill({from,0,to,breadth},fg);
        };
        if (style&8) {
            int block=std::max(1,length/4);
            int start=int((std::uint64_t(phase)*std::max(1,length/24))%(length+block));
            fill(std::min(length,start),std::min(length,start+block));
        } else {
            auto value=std::int64_t(position)-range.low, span=std::int64_t(range.high)-range.low;
            int end=int(value*length/span);
            if (style&1) fill(0,end);
            else {
                int stride=std::max(3,breadth*2/3);
                for (int i=0;i<end;i+=stride) fill(i,std::min(i+stride-2,end));
            }
        }
        canvas.present();
    }
};

} // namespace transmute::win64::controls
