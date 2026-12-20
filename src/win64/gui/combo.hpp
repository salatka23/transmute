#pragma once

#include "win64/gui/list_header.hpp"

#include <memory>

namespace transmute::win64::controls {

// The ComboBoxEx HWND and its child ComboBox share the collection and current
// selection. The Edit HWND owns its text, caret and undo state.
struct Combo {
    using Word = std::uint32_t;
    using Text = std::u16string;
    using Rect = offscreen::Rect;
    struct Item {
        Word mask, pad;
        std::int64_t index;
        Va text;
        int capacity, image, selected, overlay, indent, reserved;
        Va data;
    };
    struct Event {
        Va hwnd, id;
        int code;
        Word pad;
        Item item;
    };
    static_assert(sizeof(Item)==56 && offsetof(Item,data)==48 && sizeof(Event)==80);
    struct Host {
        Call& c;
        Va id;
        const bool& destroying;
        std::function<Va(Va)> scratch;
        std::function<Va(Va)> notify;
        std::function<void(Word)> command;
        std::function<void(const Text&,bool)> display;
    };
    struct Row {
        Text text;
        int image{-2}, selected{-2}, overlay{}, indent{};
        Va data{};
        Word callback{};
    };
    using Ref = std::shared_ptr<Row>;
    std::vector<Ref> items;
    Ref field=std::make_shared<Row>();
    Va outer{}, inner{}, edit{}, images{};
    Word extended{}, style{};
    int selected{-1}, top{}, row_height{20}, field_height{22}, drop_width{}, extent{};
    bool enhanced{}, unicode{true}, modified{}, dropped{}, dirty{}, clearing{};
    bool editable() const { return (style&3)==2 || (!enhanced && (style&3)==1); }
    int count() const { return int(items.size()); }
    bool valid(int i) const { return i>=0 && i<count(); }
    int locate(int hint, const Ref& row) const {
        if (valid(hint) && items[hint]==row) return hint;
        auto found=std::find(items.begin(),items.end(),row);
        return found==items.end() ? -1 : int(found-items.begin());
    }

    bool signal(Host& h,int code,int i,const Ref& row,Word mask=32) {
        if (!enhanced) return true;
        const bool request=code==-807 || code==-800;
        const auto room=(mask&1) ? 32768 : 0;
        auto p=h.scratch(sizeof(Event)+room*2);
        Event event{outer,h.id,code,0,{mask,0,i,0,room,row->image,row->selected,
                                     row->overlay,row->indent,0,row->data}};
        if (room) {
            event.item.text=p+sizeof(Event);
            h.c.memory.write(event.item.text,char16_t{});
        }
        h.c.memory.write(p,event);
        h.notify(p);
        if (h.destroying) return false;
        if (!request) return true;
        if (i>=0 && locate(i,row)!=i) return false;
        event=h.c.memory.read<Event>(p);
        auto& reply=event.item;
        if (mask&1) {
            if (reply.text==p+sizeof(Event)) {
                if (unicode) h.c.memory.write(reply.text+2*(room-1),char16_t{});
                else h.c.memory.write(reply.text+(room-1),std::uint8_t{});
            }
            row->text=reply.text==Va(-1) ? Text{} : lists::read_text(h.c,reply.text,unicode);
        }
        if (mask&2) row->image=reply.image;
        if (mask&4) row->selected=reply.selected;
        if (mask&8) row->overlay=reply.overlay;
        if (mask&16) row->indent=reply.indent;
        if (reply.mask&0x10000000) row->callback&=~mask; // CBEIF_DI_SETITEM
        return true;
    }

    Ref resolve(Host& h,int i,Word mask) {
        if (!valid(i) && i!=-1) return {};
        auto row=i==-1 ? field : items[i];
        if (auto need=row->callback&mask)
            if (!signal(h,unicode ? -807 : -800,i,row,need)) return {};
        return row;
    }
    void display(Host& h,const Text& label,bool select) {
        modified=false;
        h.display(label,select);
        dirty=true;
    }
    Va choose(Host& h,int i,bool user) {
        if (i==-1) {
            selected=-1;
            *field={};
            display(h,{},false);
            return Va(-1);
        }
        if (!valid(i)) return Va(-1);
        auto row=resolve(h,i,7);
        if (!row) return Va(-1);
        bool changed=selected!=i;
        selected=i;
        *field=*row;
        display(h,row->text,true);
        // Programmatic CB_SETCURSEL does not generate CBN_SELCHANGE.
        if (user && changed && !h.destroying) h.command(1);
        return i;
    }
    Va insert(Host& h,int i,Ref row) {
        if (i==-1) i=count();
        if (i<0 || i>count() || count()>=1000000) return Va(-1);
        items.insert(items.begin()+i,row);
        if (selected>=i) ++selected;
        dirty=true;
        if (!signal(h,-801,i,row)) return Va(-1);
        return locate(i,row);
    }
    Va erase(Host& h,int i) {
        if (!valid(i)) return Va(-1);
        auto row=items[i];
        items.erase(items.begin()+i);
        if (selected==i) choose(h,-1,false);
        else if (selected>i) --selected;
        top=std::min(top,std::max(0,count()-1));
        dirty=true;
        if (!h.destroying) signal(h,-802,i,row);
        return count();
    }
    Va change(Host& h,Va p,bool wide,bool inserting,bool get) {
        Va failure=inserting ? Va(-1) : 0;
        if (!p) return failure;
        auto& m=h.c.memory;
        auto mask=m.read<Word>(p);
        auto index=m.read<std::int64_t>(p+8);
        if (index < -1 || index>=count()+int(inserting)) return failure;
        int i=int(index);
        auto row=inserting ? std::make_shared<Row>() :
                 get ? resolve(h,i,mask) : i<0 ? field : items[i];
        if (!row) return failure;
        if (mask&1) {
            auto ptr=m.read<Va>(p+16);
            if (get) lists::copy_text(h.c,ptr,m.read<int>(p+24),row->text,wide);
            else {
                if (ptr==Va(-1)) { row->callback|=1; row->text.clear(); }
                else { row->text=lists::read_text(h.c,ptr,wide); row->callback&=~1u; }
            }
        }
        auto number=[&](Word bit,unsigned offset,int& value) {
            if (!(mask&bit)) return;
            if (get) m.write(p+offset,value);
            else {
                value=m.read<int>(p+offset);
                if (value==-1) row->callback|=bit;
                else row->callback&=~bit;
            }
        };
        number(2,28,row->image);
        number(4,32,row->selected);
        number(8,36,row->overlay);
        number(16,40,row->indent);
        if (mask&32) {
            if (get) m.write(p+48,row->data);
            else row->data=m.read<Va>(p+48);
        }
        if (get) return 1;
        if (inserting) return insert(h,i,row);
        if (i==-1 || i==selected) {
            if (i>=0) *field=*row;
            if ((mask&1) && !(row->callback&1)) display(h,row->text,false);
            dirty=true;
        }
        return 1;
    }
    int find(Host& h,int start,Va text,bool exact) {
        if (!text || start < -1 || start>=count()) return -1;
        const bool sensitive=extended&0x10;
        auto key=h.c.wide(text);
        if (!sensitive) key=fold_case(key);
        const int n=count();
        for (int j=0; j<n; ++j) {
            int i=(start+j+1)%n;
            auto row=resolve(h,i,1);
            if (!row || count()!=n) return -1;
            auto value=sensitive ? row->text : fold_case(row->text);
            if (exact ? value==key : value.starts_with(key)) return i;
        }
        return -1;
    }

    void draw(offscreen::Surface& canvas,Rect area,gdi::Bitmaps& bitmaps) const {
        canvas.fill(area,0xffffff);
        int x=3;
        auto pic=field->selected>=0 ? field->selected : field->image;
        if (!(extended&1)) {
            if (auto size=bitmaps.item_size(images,pic)) {
                bitmaps.draw_item(images,pic,canvas,x,(area.bottom-size->height)/2);
                x+=size->width+4;
            }
        }
        int end=std::max(0,area.right-18);
        if (!edit && !field->text.empty())
            canvas.text(std::array{Rect{x,0,end,area.bottom}},x,std::max(0,(area.bottom-16)/2),
                        field->text,0,0xffffff,false);
        canvas.fill({end,0,area.right,area.bottom},0xe7e7e7);
        for (int i=0; i<4; ++i) {
            int y=area.bottom/2+i-2;
            canvas.fill({end+5+i,y,end+12-i,y+1},0x303030);
        }
        canvas.present();
    }

    std::optional<Va> message(Host& h,Word id,Va first,Va second) {
        int i=int(first);
        auto& m=h.c.memory;
        if (enhanced) switch (id) {
        case 0x401: case 0x40b: return change(h,second,id==0x40b,true,false);
        case 0x402: dirty=true; return std::exchange(images,second);
        case 0x403: return images;
        case 0x404: case 0x40d: return change(h,second,id==0x40d,false,true);
        case 0x405: case 0x40c: return change(h,second,id==0x40c,false,false);
        case 0x406: return inner;
        case 0x407: return edit;
        case 0x408: case 0x40e: {
            Word mask=id==0x408 || !first ? ~Word{} : Word(first);
            dirty=true;
            return std::exchange(extended,(extended&~mask)|(Word(second)&mask));
        }
        case 0x409: return extended;
        case 0x40a: return modified;
        case 0x2005: return std::exchange(unicode,first!=0);
        case 0x2006: return unicode;
        }
        switch (id) {
        case 0x100: // WM_KEYDOWN
            if (first==0x26 || first==0x28) {
                if (count()) choose(h,std::clamp(selected+(first==0x26 ? -1 : 1),0,count()-1),true);
                return 0;
            }
            return {};
        case 0x143: case 0x14a: {
            if (!second) return Va(-1);
            auto row=std::make_shared<Row>();
            row->text=h.c.wide(second);
            if (id==0x143 && (style&0x100)) {
                auto key=fold_case(row->text);
                i=0;
                while (i<count() && fold_case(items[i]->text)<key) ++i;
            } else if (id==0x143) i=-1;
            return insert(h,i,std::move(row));
        }
        case 0x144: return erase(h,i);
        case 0x146: return count();
        case 0x147: return selected;
        case 0x148: case 0x149: {
            if (!valid(i)) return Va(-1);
            auto row=resolve(h,i,1);
            if (!row) return Va(-1);
            if (id==0x148 && second) m.write(second,row->text.c_str(),2*(row->text.size()+1));
            return row->text.size();
        }
        case 0x14b: {
            if (clearing) return 0;
            clearing=true;
            auto snapshot=items;
            for (int j=int(snapshot.size())-1; j>=0 && !h.destroying; --j) {
                auto k=locate(j,snapshot[j]);
                if (k>=0) erase(h,k);
            }
            clearing=false;
            if (!h.destroying) choose(h,-1,false);
            return 0;
        }
        case 0x14c: case 0x158: return find(h,i,second,id==0x158);
        case 0x14d: {
            int at=find(h,i,second,false);
            return at<0 ? Va(-1) : choose(h,at,false);
        }
        case 0x14e: return choose(h,i,false);
        case 0x14f:
            if (bool(first)!=dropped) { dropped=first!=0; h.command(dropped ? 7 : 8); }
            return 1;
        case 0x150: return valid(i) ? items[i]->data : Va(-1);
        case 0x151: if (!valid(i)) return Va(-1); items[i]->data=second; return 0;
        case 0x153:
            if (i < -1 || int(second)<1 || int(second)>8192) return Va(-1);
            if (i<0) field_height=int(second);
            else row_height=int(second);
            return 0;
        case 0x154: return i<0 ? field_height : row_height;
        case 0x157: return dropped;
        case 0x15b: return top;
        case 0x15c: if (!valid(i)) return Va(-1); top=i; return 0;
        case 0x15d: return extent;
        case 0x15e: extent=std::max(i,0); return 0;
        case 0x15f: return drop_width;
        case 0x160: if (i<0) return Va(-1); drop_width=i; return i;
        default: return {};
        }
    }
};
} // namespace transmute::win64::controls
