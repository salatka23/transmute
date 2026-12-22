#pragma once

#include "win64/gui/bitmaps.hpp"
#include "win64/gui/message_acp.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <array>
#include <utility>
#include <vector>

namespace transmute::win64::controls {

struct Rebar {
    using Word = std::uint32_t;
    using Rect = offscreen::Rect;
    using Accept = std::function<bool(Va)>;

    struct Band {
        Word style{}, fore{0xffffffff}, back{0xffffffff};
        std::u16string text;
        int image{-1};
        Va child{};
        Word min_width{}, min_height{}, width{};
        Va bitmap{};
        Word id{}, height{}, maximum{}, step{}, ideal{};
        Va data{};
        Word header{};
        Rect bounds{}, content{};
        bool operator==(const Band&) const = default;
    };
    struct Placement {
        Va child;
        Word id, index;
        Rect bounds, content;
        bool show;
    };
    std::vector<Band> bands;
    std::vector<int> heights;
    Word background{0xf0f0f0}, ink{}, extended{};
    Va images{}, tips{}, target{};
    int height{};
    bool changed{}, laying_out{}, unicode{true};
    int count() const { return int(bands.size()); }
    bool valid(int i) const { return i>=0 && i<count(); }

    // REBARBANDINFO has several public versions. Check cbSize before
    // touching trailing fields, including the 64-bit lParam at offset 96.
    bool band(Call& c, int i, Va p, bool insert, bool get, bool wide, const Accept& accept) {
        if (!p || (insert ? (i < -1 || i > count() || count()>=4096) : !valid(i))) return false;
        if (i==-1) i=count();
        auto& m=c.memory;
        auto bytes=m.read<Word>(p);
        if (bytes<76 || bytes>128) return false;
        auto mask=m.read<Word>(p+4);
        if (((mask&0x200) && bytes<92) || ((mask&0x400) && bytes<104) ||
            ((mask&0x800) && bytes<108) || ((mask&0x3000) && bytes<128)) return false;
        Band b=insert ? Band{} : bands[i];
        auto field=[&](unsigned bit,unsigned offset,auto& value) {
            if (!(mask&bit)) return;
            if (get) m.write(p+offset,value);
            else value=m.read<std::remove_reference_t<decltype(value)>>(p+offset);
        };
        field(1,8,b.style);
        field(2,12,b.fore);
        field(2,16,b.back);
        if (mask&4) {
            auto ptr=m.read<Va>(p+24);
            if (get) {
                auto capacity=m.read<Word>(p+32);
                if (ptr && capacity) {
                    if (wide) {
                        auto n=std::min(b.text.size(),std::size_t(capacity-1));
                        if (n) m.write(ptr,b.text.data(),n*2);
                        m.write(ptr+n*2,char16_t{});
                    } else {
                        auto s=utf8(b.text);
                        auto n=std::min(s.size(),std::size_t(capacity-1));
                        if (n) m.write(ptr,s.data(),n);
                        m.write(ptr+n,std::uint8_t{});
                    }
                }
            } else if (ptr) b.text=wide ? c.wide(ptr) : acp::decode(c.narrow(ptr));
            else b.text.clear();
        }
        field(8,36,b.image);
        field(16,40,b.child);
        field(32,48,b.min_width);
        field(32,52,b.min_height);
        if (get && !b.bounds.empty()) b.width=Word(b.bounds.right-b.bounds.left);
        field(64,56,b.width);
        field(128,64,b.bitmap);
        field(256,72,b.id);
        if (bytes>=88 && (b.style&0x40)) {
            field(32,76,b.height);
            field(32,80,b.maximum);
            field(32,84,b.step);
        }
        field(0x200,88,b.ideal);
        field(0x400,96,b.data);
        field(0x800,104,b.header);
        if (get) {
            if (mask&0x1000) m.write(p+108,Rect{});
            if (mask&0x2000) m.write(p+124,Word{});
            return true;
        }
        if (b.min_width>8192 || b.min_height>8192 || b.height>8192 ||
            b.header>8192 || b.min_width*b.min_height>16*1024*1024) return false;
        if (b.child) {
            if (!accept(b.child)) return false;
            for (int j=0; j<count(); ++j)
                if ((insert || j!=i) && bands[j].child==b.child) return false;
        }
        if (insert) bands.insert(bands.begin()+i,std::move(b));
        else if (b==bands[i]) return true;
        else bands[i]=std::move(b);
        changed=true;
        return true;
    }

    // Compute complete rows before sending notifications or moving HWNDs.
    // The returned records are copies; callbacks are free to mutate bands.
    std::vector<Placement> layout(offscreen::Surface& canvas, int width, gdi::Bitmaps& bitmaps) {
        changed=false;
        heights.clear();
        height=0;
        std::vector<Placement> result;
        int x=0, row_height=0;
        std::size_t start=0;
        auto finish=[&] {
            if (!row_height) return;
            for (auto k=start; k<result.size(); ++k) {
                auto& place=result[k];
                if (!place.show) continue;
                auto& b=bands[place.index];
                int child_height=place.content.bottom-place.content.top;
                if (k+1==result.size() && !(b.style&2)) {
                    auto extra=std::max(0,width-place.bounds.right);
                    place.bounds.right+=extra;
                    place.content.right+=extra;
                }
                place.bounds.bottom=height+row_height;
                place.content.top=height+(row_height-child_height)/2;
                place.content.bottom=place.content.top+child_height;
                b.bounds=place.bounds;
                b.content=place.content;
            }
            height+=row_height;
            heights.push_back(row_height);
            start=result.size();
            x=row_height=0;
        };
        for (Word i=0; i<bands.size(); ++i) {
            auto& b=bands[i];
            if (b.style&8) {
                b.bounds=b.content={};
                result.push_back({b.child,b.id,i,{},{},false});
                continue;
            }
            int label=(b.style&0x100) ? 0 : 7;
            if (!b.text.empty() && !(b.style&0x400))
                label+=std::min(8192,canvas.measure(b.text).width)+6;
            if (auto pic=bitmaps.item_size(images,b.image)) label+=pic->width+4;
            if (b.header) label=int(b.header);
            const int edge=(b.style&4) ? 2 : 0;
            int minimum=std::min(8192,label+int(b.min_width)+2*edge);
            if (x && ((b.style&1) || x+minimum>width)) finish();
            int requested=int(std::min(b.width,8192u));
            int w=std::max(minimum,std::min(requested,std::max(0,width-x)));
            int h=std::max(int(b.min_height),int(b.height));
            if (!h) h=20;
            row_height=std::max(row_height,h+2*edge);
            int right=std::max(x,x+w-edge);
            result.push_back({b.child,b.id,i,{x,height,x+w,height+h},
                              {std::min(x+label+edge,right),height,right,height+h},true});
            x+=w;
        }
        finish();
        return result;
    }

    void draw(offscreen::Surface& canvas,Rect area,gdi::Bitmaps& bitmaps) const {
        canvas.fill(area,background);
        for (const auto& b : bands) {
            auto r=b.bounds;
            if (r.empty() || r.top>=area.bottom) continue;
            auto paper=b.back==0xffffffff ? background : b.back;
            canvas.fill(r,paper);
            int x=r.left+2;
            if (!(b.style&0x100)) {
                canvas.fill({x,r.top+3,x+2,r.bottom-3},0xb0b0b0);
                x+=6;
            }
            if (auto picture=bitmaps.item_size(images,b.image)) {
                bitmaps.draw_item(images,b.image,canvas,x,(r.top+r.bottom-picture->height)/2);
                x+=picture->width+4;
            }
            if (!b.text.empty() && !(b.style&0x400)) {
                r.right=b.content.left;
                canvas.text(std::array{r},x,(r.top+r.bottom-16)/2,b.text,
                            b.fore==0xffffffff ? ink : b.fore,paper,false);
            }
        }
        canvas.present();
    }

    std::optional<Va> message(Call& c,Word id,Va first,Va second,const Accept& accept) {
        auto& m=c.memory;
        int i=int(first);
        switch (id) {
        case 0x401: case 0x40a: return band(c,i,second,true,false,id==0x40a,accept);
        case 0x402:
            if (!valid(i)) return 0;
            bands.erase(bands.begin()+i);
            changed=true;
            return 1;
        case 0x403: case 0x404:
            if (!second || m.read<Word>(second)!=16) return 0;
            if (m.read<Word>(second+4)&1) {
                if (id==0x403) m.write(second+8,images);
                else { images=m.read<Va>(second+8); changed=true; }
            }
            return 1;
        case 0x405: case 0x41c: case 0x41d:
            return band(c,i,second,false,true,id==0x41c,accept);
        case 0x406: case 0x40b:
            return band(c,i,second,false,false,id==0x40b,accept);
        case 0x407: return std::exchange(target,first);
        case 0x408: {
            if (!second) return Va(-1);
            auto x=m.read<int>(second), y=m.read<int>(second+4);
            Word flags=1;
            int match=-1;
            for (int j=0; j<count(); ++j) {
                auto& b=bands[j];
                if (!b.bounds.contains(x,y)) continue;
                match=j;
                flags=b.content.contains(x,y) ? 8 : x<b.bounds.left+7 ? 4 : 2;
                break;
            }
            m.write(second+8,flags);
            m.write(second+12,match);
            return match;
        }
        case 0x409:
            if (!valid(i) || !second) return 0;
            m.write(second,bands[i].bounds);
            return 1;
        case 0x40c: return count();
        case 0x40d: return heights.size();
        case 0x40e: // RB_GETROWHEIGHT takes a band index, even for shared rows.
            return valid(i) ? bands[i].bounds.bottom-bands[i].bounds.top : 0;
        case 0x410:
            for (int j=0; j<count(); ++j) if (bands[j].id==Word(first)) return j;
            return Va(-1);
        case 0x411: return tips;
        case 0x412: tips=first; return 0;
        case 0x413: changed=true; return std::exchange(background,Word(second));
        case 0x414: return background;
        case 0x415: changed=true; return std::exchange(ink,Word(second));
        case 0x416: return ink;
        case 0x41b: return height;
        case 0x41e: case 0x41f:
            if (!valid(i)) return 0;
            bands[i].width=id==0x41e ? 0 : (second ? bands[i].ideal : 8192);
            changed=true;
            return 1;
        case 0x422: {
            if (!valid(i) || !second) return 0;
            auto& b=bands[i];
            m.write(second,Rect{b.content.left-b.bounds.left,b.content.top-b.bounds.top,
                                b.bounds.right-b.content.right,b.bounds.bottom-b.content.bottom});
            return 0;
        }
        case 0x423:
            if (!valid(i)) return 0;
            if (bool(second)==bool(bands[i].style&8)) {
                bands[i].style^=8;
                changed=true;
            }
            return 1;
        case 0x427: {
            auto dest=int(second);
            if (!valid(i) || !valid(dest)) return 0;
            auto b=std::move(bands[i]);
            bands.erase(bands.begin()+i);
            bands.insert(bands.begin()+dest,std::move(b));
            changed=true;
            return 1;
        }
        case 0x429: {
            Word mask=first ? Word(first) : ~Word{};
            return std::exchange(extended,(extended&~mask)|(Word(second)&mask));
        }
        case 0x42a: return extended;
        case 0x42c:
            if (!valid(i)) return 0;
            bands[i].width=Word(second);
            changed=true;
            return 1;
        case 0x2005: return std::exchange(unicode,first!=0);
        case 0x2006: return unicode;
        default: return {};
        }
    }
};
} // namespace transmute::win64::controls
