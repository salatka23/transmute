#pragma once

#include "win64/gui/list_items.hpp"

namespace transmute::win64::lists {

struct View : Items {
    std::shared_ptr<Header> header = std::make_shared<Header>();
    std::array<Va,3> images{};
    Word background{0xffffff}, ink{}, text_background{0xffffff};
    int top{}, scroll{}, view{}, selected_column{-1};

    explicit View(Word flags) : view(flags & 3) {
        owner = flags & 0x1000;
        style = flags;
    }
    void dispose(Call& c, gdi::Bitmaps& bitmaps) {
        if (style & 0x40) return; // LVS_SHAREIMAGELISTS
        for (auto list : images) if (list) {
            std::array<Va,1> args{list};
            Call release(c.memory,args);
            bitmaps.dispatch("ImageList_Destroy",release,{});
        }
        images.fill(0);
    }
    int header_height() const { return view==1 && !(style & 0x4000) ? Header::height : 0; }
    offscreen::Size icon(Host& h) const {
        return h.bitmaps.item_size(images[view==0 ? 0 : 1],0).value_or(offscreen::Size{0,0});
    }
    int height(Host& h) const { return std::max(20,icon(h).height+2); }
    int page(Host& h) const { return std::max(0,(h.area.bottom-header_height())/height(h)); }
    int width(Host& h) const { return header->count() ? header->total() : h.area.right; }

    Rect bounds(Host& h,int i,int sub=-1) const {
        auto dy=height(h);
        auto y=int(std::clamp(std::int64_t(i-top)*dy+header_height(),
                              std::int64_t(-0x70000000),std::int64_t(0x70000000)));
        if (sub>=0 && header->valid(sub)) {
            auto r=header->rect(sub);
            return {r.left-scroll,y,r.right-scroll,y+dy};
        }
        return {-scroll,y,width(h)-scroll,y+dy};
    }
    Rect part(Host& h,int i,int sub,int which) const {
        if (!which || (sub>=0 && which==2)) return bounds(h,i,sub);
        if (which==3) return bounds(h,i,std::max(sub,0));
        auto r=bounds(h,i,std::max(sub,0));
        auto size=icon(h);
        int x=r.left+2+(sub<=0 && (extended&4) ? 16 : 0);
        if (sub<=0 && !owner && valid(i))
            x += std::clamp(rows[i]->indent,0,4096)*size.width;
        if (which==1) {
            int y=r.top+(r.bottom-r.top-size.height)/2;
            return {x,y,x+size.width,y+size.height};
        }
        r.left=x+(sub<=0 ? size.width+2 : 0);
        return r;
    }
    int hit(Host& h, int x, int y, int& sub, Word& flags) const {
        sub=0;
        flags=1;
        if (!h.area.contains(x,y) || y<header_height() || x+scroll>=width(h)) return -1;
        int i=top+(y-header_height())/height(h);
        if (!valid(i)) return -1;
        int right=-scroll;
        for (auto j : header->order) {
            right+=header->columns[j].width;
            if (x<right) { sub=j; break; }
        }
        if (!sub && (extended&4) && x<bounds(h,i,0).left+16) flags=8;
        else flags=!sub && part(h,i,sub,1).contains(x,y) ? 2 : 4;
        return i;
    }
    bool ensure(Host& h, int i) {
        if (!valid(i)) return false;
        int rows_per_page=std::max(1,page(h));
        if (i<top) top=i;
        else if (i-top>=rows_per_page) top=i-rows_per_page+1;
        dirty=true;
        return true;
    }

    void draw(Host& h) {
        auto& canvas=h.canvas;
        auto paper=background==0xffffffff ? 0xffffff : background;
        canvas.fill(h.area,paper);
        int last=std::min(count(),top+page(h)+1);
        auto order=header->order;
        if (order.empty()) order.push_back(0);
        for (int i=top; i<last && valid(i); ++i) {
            auto r=bounds(h,i);
            if (r.top>=h.area.bottom) break;
            bool selected=state(i)&2;
            if (selected) canvas.fill((extended&0x20) ? r : bounds(h,i,0),0xd77800);
            for (auto sub : order) {
                if (header->count() && !header->valid(sub)) return;
                auto box=bounds(h,i,sub);
                if (box.left>=h.area.right) break;
                if (box.right<=0 || box.empty()) continue;
                Cell value;
                if (!cell(h,i,sub,sub && !(extended&2) ? 1 : 3,value)) return;
                auto picture=part(h,i,sub,1);
                int x=box.left+3;
                if (!sub && (extended&4)) {
                    int y=box.top+(box.bottom-box.top-12)/2;
                    canvas.fill({x,y,x+12,y+12},0x505050);
                    canvas.fill({x+1,y+1,x+11,y+11},0xffffff);
                    if ((state(i)&0xf000)==0x2000) canvas.fill({x+3,y+3,x+9,y+9},0x804000);
                    x+=16;
                }
                if (value.image>=0 && picture.right<=box.right) {
                    h.bitmaps.draw_item(images[view==0 ? 0 : 1],value.image,canvas,picture.left,picture.top);
                    x=picture.right+2;
                }
                if (!value.text.empty()) {
                    auto extent=canvas.measure(value.text,h.font);
                    int format=header->valid(sub) ? header->columns[sub].format&3 : 0;
                    if (format==1) x=std::max(x,box.right-extent.width-3);
                    if (format==2) x=std::max(x,(box.left+box.right-extent.width)/2);
                    bool highlighted=selected && (!sub || (extended&0x20));
                    auto text_color=highlighted ? 0xffffff : ink;
                    auto cell_color=highlighted ? 0xd77800 : text_background;
                    bool opaque=!highlighted && cell_color!=0xffffffff && cell_color!=paper;
                    canvas.text(std::array{box},x,box.top+(box.bottom-box.top-extent.height)/2,
                                value.text,text_color,cell_color,opaque,h.font);
                }
                if (extended & 1) canvas.fill({box.right-1,box.top,box.right,box.bottom},0xe0e0e0);
            }
            if (extended & 1) canvas.fill({r.left,r.bottom-1,r.right,r.bottom},0xe0e0e0);
        }
        canvas.present();
    }

    bool column_width(Host& h,int i,int value) {
        if (!header->valid(i)) return false;
        if (value==-1 || value==-2) {
            if (value==-2 && i==header->order.back()) {
                value=std::max(0,h.area.right-header->rect(i).left);
            } else {
                int w=value==-2 ? h.canvas.measure(header->columns[i].text,h.font).width+8 : 0;
                // Limit a virtual control to its visible working set.
                auto last=owner ? std::min(count(),top+page(h)+1) : count();
                for (int j=owner ? top : 0; j<last; ++j) {
                    Cell value;
                    if (!cell(h,j,i,1,value)) return false;
                    auto text=h.canvas.measure(value.text,h.font);
                    w=std::max(w,text.width+8+(i ? 0 : icon(h).width));
                }
                value=std::min(w,Header::width_limit);
            }
        }
        return header->set_width(i,value);
    }

    struct Label {
        Va hwnd;
        int index;
        Va generation;
        Ref row;
        Text original;
        bool ending{};
    };
    std::shared_ptr<Label> label;

    int editing(const Label& active) const {
        if (owner && revision!=active.generation) return -1;
        return locate(active.index,active.row);
    }

    struct Press { int item; Word message; Va generation; };
    std::optional<Press> pressed;

    void action(Host& h,int code,int i,int sub,int x,int y) {
        struct Activation { Change item; Word keys,pad; };
        static_assert(sizeof(Activation)==72);
        Activation n{};
        n.item.hdr={h.hwnd,h.id,code,0};
        n.item.index=i;
        n.item.sub=sub;
        n.item.x=x;
        n.item.y=y;
        n.item.data=valid(i) ? data(i) : 0;
        n.keys=h.modifiers;
        auto p=h.scratch(sizeof(n));
        h.call.memory.write(p,n);
        h.notify(p);
    }

    void mouse(Host& h,Word id,Va buttons,Va point) {
        const int x=std::int16_t(point), y=std::int16_t(point>>16);
        int sub{};
        Word flags{};
        int i=hit(h,x,y,sub,flags);
        if (sub && !(extended&0x20)) i=-1; // LVS_EX_FULLROWSELECT
        h.modifiers|=(buttons&4) | ((buttons&8)>>2); // MK_SHIFT, MK_CONTROL
        const auto generation=revision;
        const bool right=id>=0x204;
        if (id==0x201 || id==0x204) { // button down
            pressed=Press{i,id,generation};
            if (i<0) {
                if (!(h.modifiers&6)) states(h,-1,0,2);
                return;
            }
            if (right && (state(i)&2)) change_state(h,i,1,1);
            else navigate(h,i,true);
            if (!right && flags==8 && !owner && !h.destroying && generation==revision)
                change_state(h,i,(state(i)&0xf000)==0x2000 ? 0x1000 : 0x2000,0xf000);
            return;
        }
        const bool twice=id==0x203 || id==0x206;
        auto down=std::exchange(pressed,{});
        if (!twice && (!down || down->message+1!=id || down->generation!=generation ||
                       down->item!=i)) return;
        action(h,right ? (twice ? -6 : -5) : (twice ? -3 : -2),i,sub,x,y);
        if (right || h.destroying || generation!=revision || !valid(i) || flags==8) return;
        if (twice==!(extended&0x40)) // LVS_EX_ONECLICKACTIVATE
            action(h,-114,i,sub,x,y);
    }

    void navigate(Host& h,int target,bool click) {
        const auto generation=revision;
        bool control=h.modifiers&2;
        bool range=(h.modifiers&4) && !(style&4);
        if (range && !valid(mark)) mark=std::max(next(-1,1),0);
        if (click && control && !range && !(style&4)) {
            mark=target;
            if (change_state(h,target,(state(target)^2)|1,3) && generation==revision)
                ensure(h,target);
            return;
        }
        if (owner && range) {
            int first=std::min(mark,target), end=std::max(mark,target)+1;
            if (!control && (!select_range(h,0,first,false) ||
                             !select_range(h,end,count(),false))) return;
            if (!select_range(h,first,end,true)) return;
        } else {
            bool only_target=!range && (state(target)&2) && selected_count()==1;
            if (!control && !only_target && !states(h,-1,0,2)) return;
            if (h.destroying || generation!=revision) return;
            if (range) {
                for (int j=std::min(mark,target), last=std::max(mark,target); j<=last; ++j) {
                    if (!change_state(h,j,2,2) || generation!=revision) return;
                }
            } else if (!control) mark=target;
        }
        if (!change_state(h,target,3,control ? 1 : 3) || generation!=revision) return;
        ensure(h,target);
    }

    void key_down(Host& h,Word key) {
        struct Key { Notification hdr; std::uint16_t code,pad; Word flags; };
        static_assert(sizeof(Key)==32);
        auto generation=revision;
        auto p=h.scratch(sizeof(Key));
        h.call.memory.write(p,Key{{h.hwnd,h.id,-155,0},std::uint16_t(key),0,0}); // LVN_KEYDOWN
        h.notify(p);
        if (h.destroying || generation!=revision || !count()) return;
        int focused=next(-1,1);
        if (key==13) {
            notify(h,-4,-1,0); // NM_RETURN
            if (h.destroying || generation!=revision || !valid(focused) ||
                next(-1,1)!=focused) return;
            action(h,-114,focused,0,0,0); // LVN_ITEMACTIVATE
            return;
        }
        if (key==32 && valid(focused)) {
            if ((extended&4) && !owner) {
                Word check=(state(focused)&0xf000)==0x2000 ? 0x1000 : 0x2000;
                change_state(h,focused,check,0xf000);
            } else change_state(h,focused,state(focused)^2,2);
            return;
        }
        int target=focused;
        switch (key) {
        case 0x26: --target; break; // Up
        case 0x28: ++target; break; // Down
        case 0x21: target-=std::max(1,page(h)-1); break;
        case 0x22: target+=std::max(1,page(h)-1); break;
        case 0x24: target=0; break; // Home
        case 0x23: target=count()-1; break; // End
        default: return;
        }
        target=std::clamp(target,0,count()-1);
        navigate(h,target,false);
    }

    std::optional<Va> message(Host& h, Word id, Va first, Va second) {
        auto& c=h.call;
        auto& m=c.memory;
        auto i=int(first);
        if (id==0x2005) return std::exchange(unicode,first!=0);
        if (id==0x2006) return unicode;
        if (id==0x100) { key_down(h,Word(first)); return 0; }
        if (id>=0x201 && id<=0x206) { mouse(h,id,first,second); return 0; }
        if (id==0x1f || id==0x215) { pressed.reset(); return 0; }
        if (id==0x87) return 0x81; // DLGC_WANTARROWS | DLGC_WANTCHARS
        if (id<0x1000 || id>=0x1100) return {};
        auto op=id-0x1000;
        switch (op) {
        case 0: return background;
        case 1: background=Word(second); dirty=true; return 1;
        case 2: return i>=0 && i<3 ? images[i] : 0;
        case 3:
            if (i<0 || i>=3) return 0;
            dirty=true;
            return std::exchange(images[i],second);
        case 4: return count();
        case 5: case 75: case 45: case 115: { // GETITEM, GETITEMTEXT A/W
            bool text=op==45 || op==115;
            unsigned copied{};
            bool ok=second && get(h,second,op==75 || op==115,
                                  text ? i : m.read<int>(second+4),text,copied);
            return text ? copied : unsigned(ok);
        }
        case 6: case 7: case 76: case 77: case 46: case 116: {
            bool insert=op==7 || op==77, text=op==46 || op==116;
            if (!second) return insert ? Va(-1) : 0;
            return set(h,second,op==76 || op==77 || op==116,
                       text ? i : m.read<int>(second+4),insert,text);
        }
        case 8: return erase(h,i);
        case 9: return clear(h);
        case 10: return callback_mask;
        case 11: callback_mask=Word(first); return 1;
        case 12: return next(i,Word(second));
        case 13: case 83: return find(h,i,second,op==83);
        case 14: case 56: {
            if (!second || !valid(i)) return 0;
            int sub=op==56 ? m.read<int>(second+4) : -1;
            int which=m.read<int>(second);
            if ((op==56 && !header->valid(sub)) || which<0 || which>3) return 0;
            m.write(second,part(h,i,sub,which));
            return 1;
        }
        case 16: case 41: {
            if (!second || (op==16 && !valid(i))) return 0;
            auto r=bounds(h,op==16 ? i : 0);
            m.write(second,r.left);
            m.write(second+4,r.top);
            return 1;
        }
        case 17: case 87: return h.canvas.measure(read_text(c,second,op==87),h.font).width;
        case 18: case 57: {
            if (!second) return Va(-1);
            int sub{};
            Word flags{};
            auto item=hit(h,m.read<int>(second),m.read<int>(second+4),sub,flags);
            m.write(second+8,flags);
            m.write(second+12,item);
            if (op==57) m.write(second+16,sub);
            return item;
        }
        case 19: return ensure(h,i);
        case 20:
            scroll=int(std::clamp<std::int64_t>(std::int64_t(scroll)+i,0,std::max(0,width(h)-h.area.right)));
            top=std::clamp(top+int(second)/height(h),0,std::max(0,count()-page(h)));
            dirty=true;
            return 1;
        case 21: case 42:
            if (!valid(i) || (op==21 && (!valid(int(second)) || int(second)<i))) return 0;
            dirty=true;
            return 1;
        case 25: case 26: case 27: case 95: case 96: case 97:
            return header->item(c,i,second,true,op>=95,op==27 || op==97,op==25 || op==95);
        case 28: return header->erase(i);
        case 29: return header->valid(i) ? header->columns[i].width : 0;
        case 30: return column_width(h,i,int(std::int16_t(second)));
        case 31: return header->hwnd;
        case 34: {
            if (!second) return 0;
            auto r=bounds(h,0);
            r.bottom=count() ? bounds(h,count()-1).bottom : r.top;
            m.write(second,r);
            return 1;
        }
        case 35: return ink;
        case 36: ink=Word(second); dirty=true; return 1;
        case 37: return text_background;
        case 38: text_background=Word(second); dirty=true; return 1;
        case 39: return top;
        case 40: return page(h);
        case 43:
            if (!second) return 0;
            return states(h,i,m.read<Word>(second+12),m.read<Word>(second+16));
        case 44: return requested_state(h,i,Word(second));
        case 47: return count(i);
        case 48: case 81: return sort(h,second,first,op==81);
        case 50: return selected_count();
        case 54: {
            Word mask=first ? Word(first) : ~Word{};
            auto prior=std::exchange(extended,(extended&~mask)|(Word(second)&mask));
            if ((extended & 4) && !(prior & 4)) {
                for (auto& row : rows) row->state=(row->state&~0xf000u)|0x1000;
            }
            dirty=true;
            return prior;
        }
        case 55: return extended;
        case 58: case 59: return header->ordering(c,i,second,op==58);
        case 60: return std::exchange(hot,i);
        case 61: return hot;
        case 66: return mark;
        case 67: return std::exchange(mark,int(second));
        case 140: selected_column=i; dirty=true; return 0;
        case 143: return view;
        case 174: return selected_column;
        default: return {};
        }
    }
};
} // namespace transmute::win64::lists
