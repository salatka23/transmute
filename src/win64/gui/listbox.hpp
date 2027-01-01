#pragma once

#include "win64/gui/list_header.hpp"

#include <functional>
#include <memory>

namespace transmute::win64::controls {

struct ListBox {
    using Word = std::uint32_t;
    using Rect = offscreen::Rect;
    using Text = std::u16string;
    static constexpr Va error=Va(-1), no_space=Va(-2);
    struct Host {
        Call& call;
        Va hwnd;
        Word id;
        const bool& destroying;
        Rect area;
        bool focused;
        unsigned modifiers;
        std::function<void(Word)> command;
        std::function<Va(Word,void*,std::size_t)> owner;
    };
    struct Measure { Word type,id,index,width,height,pad; Va data; };
    struct Draw { Word type,id,index,action,state,pad; Va window,dc; Rect area; Va data; };
    struct Delete { Word type,id,index,pad; Va window,data; };
    struct Compare { Word type,id; Va window; Word i,pad; Va a; Word j,reserved; Va b; Word locale,tail; };
    static_assert(sizeof(Measure)==32 && sizeof(Draw)==64 && sizeof(Delete)==32 && sizeof(Compare)==56);

    struct Row { Text text; Va data{}; int height{}; bool deleting{}; };
    using Ref=std::shared_ptr<Row>;
    std::vector<Ref> items;
    // LBS_NODATA never materializes the strings or item-data slots. Only
    // a multiple-selection box needs the packed vector of selection bits.
    std::vector<bool> selected;
    Word style,locale{0x409},extent{};
    int count{},current{-1},anchor{},caret{},top{},height{18};
    Va revision{};
    bool dirty{},clearing{};

    explicit ListBox(Word flags) : style(flags) {}
    bool owner_draw() const { return style&0x30; }
    bool variable() const { return style&0x20; }
    bool no_data() const { return (style&0x2070)==0x2010; }
    bool strings() const { return !owner_draw() || (style&0x40); }
    bool multi() const { return style&0x808; }
    bool valid(int i) const { return i>=0 && i<count; }
    bool chosen(int i) const { return multi() ? selected[i] : current==i; }
    int row_height(int i) const { return variable() ? items[i]->height : height; }
    int page(const Host& h) const { return std::max(1,h.area.bottom/height); }

    Rect rect(const Host& h,int i) const {
        std::int64_t y=std::int64_t(i-top)*height;
        if (variable()) {
            y=0;
            for (int j=std::min(top,i);j<std::max(top,i);++j) y+=items[j]->height;
            if (i<top) y=-y;
        }
        int start=int(std::clamp<std::int64_t>(y,-0x70000000,0x70000000));
        return {0,start,h.area.right,start+row_height(i)};
    }
    int hit(int y) const {
        if (!count) return -1;
        if (y<0) return top;
        if (!variable()) return std::min(count-1,top+y/height);
        for (int i=top;i<count;++i) {
            if (y<items[i]->height) return i;
            y-=items[i]->height;
        }
        return count-1;
    }
    void ensure(const Host& h,int i) {
        if (i<top) top=i;
        else if (!variable()) top=std::max(top,i-page(h)+1);
        else if (rect(h,i).bottom>h.area.bottom) {
            top=i;
            int room=h.area.bottom-row_height(i);
            while (top>0 && room>=row_height(top-1)) room-=row_height(--top);
        }
        dirty=true;
    }
    int measure(Host& h,int index,Va data) {
        Measure n{2,h.id,Word(index),0,Word(height),0,data};
        h.owner(0x2c,&n,sizeof(n));
        return std::clamp(int(n.height),1,0x7fff);
    }
    void removed(Host& h,int i,const Ref& row) {
        if (!owner_draw() || row->deleting) return;
        row->deleting=true;
        Delete n{2,h.id,Word(i),0,h.hwnd,row->data};
        h.owner(0x2d,&n,sizeof(n));
    }
    void reset(Host& h) {
        if (clearing) return;
        clearing=true;
        auto old=std::move(items);
        std::vector<Ref>().swap(items);
        std::vector<bool>().swap(selected);
        count=anchor=caret=top=0;
        current=-1;
        dirty=true;
        ++revision;
        if (owner_draw()) for (int i=0;i<int(old.size());++i) removed(h,i,old[i]);
        clearing=false;
    }
    Va erase(Host& h,int i) {
        if (!valid(i) || no_data() || items[i]->deleting) return error;
        auto row=items[i];
        removed(h,i,row);
        if (h.destroying) return error;
        if (!valid(i) || items[i]!=row) {
            auto pos=std::find(items.begin(),items.end(),row);
            if (pos==items.end()) return count;
            i=int(pos-items.begin());
        }
        items.erase(items.begin()+i);
        if (multi()) selected.erase(selected.begin()+i);
        --count;
        if (current==i) current=-1;
        else if (current>i) --current;
        for (auto k : {&top,&anchor,&caret}) {
            if (*k>i) --*k;
            *k=std::min(*k,std::max(0,count-1));
        }
        ++revision;
        dirty=true;
        return count;
    }
    Va insert(Host& h,int i,Va param,bool sort) {
        if (no_data() || h.destroying || i< -1 || i>count || (!param && strings())) return error;
        if (count>=10000000) return no_space;
        auto row=std::make_shared<Row>();
        if (strings()) row->text=h.call.wide(param);
        else row->data=param;
        auto generation=revision;
        if (sort) {
            auto key=fold_case(row->text);
            int hi=count;
            i=0;
            while (i<hi) {
                auto k=i+(hi-i)/2;
                bool before;
                if (strings()) before=key<fold_case(items[k]->text);
                else {
                    Compare r{2,h.id,h.hwnd,Word(k),0,items[k]->data,Word(-1),0,param,locale,0};
                    before=int(h.owner(0x39,&r,sizeof(r)))>0;
                    if (h.destroying || revision!=generation) return error;
                }
                if (before) hi=k; else i=k+1;
            }
        } else if (i==-1) i=count;
        row->height=variable() ? measure(h,i,row->data) : height;
        if (h.destroying || revision!=generation) return error;
        items.insert(items.begin()+i,std::move(row));
        if (multi()) selected.insert(selected.begin()+i,false);
        if (current>=i) ++current;
        if (count && anchor>=i) ++anchor;
        if (count && caret>=i) ++caret;
        if (top && top>=i) ++top;
        ++count;
        ++revision;
        dirty=true;
        return i;
    }
    int find(Host& h,int after,Va param,bool exact) const {
        if (no_data() || !count || after< -1 || after>=count) return -1;
        Text key;
        if (strings()) {
            if (!param) return -1;
            key=fold_case(h.call.wide(param));
        }
        for (int j=1;j<=count;++j) {
            int k=(after+j)%count;
            if (strings()) {
                auto value=fold_case(items[k]->text);
                if (exact ? value==key : value.starts_with(key)) return k;
            } else if (items[k]->data==param) return k;
        }
        return -1;
    }
    void range(int first,int last,bool on) {
        std::fill(selected.begin()+std::min(first,last),selected.begin()+std::max(first,last)+1,on);
        dirty=true;
    }
    void user_select(Host& h,int i,unsigned mods,bool toggle) {
        if (!valid(i) || (style&0x4000)) return;
        bool changed=current!=i;
        if (multi()) {
            changed=true;
            if (style&8) {
                if (toggle) selected[i]=!selected[i];
            } else if (mods&4) {
                if (!(mods&8)) range(0,count-1,false);
                range(anchor,i,true);
            } else if (mods&8) {
                if (toggle) { selected[i]=!selected[i]; anchor=i; }
            } else {
                range(0,count-1,false);
                selected[i]=true;
                anchor=i;
            }
        } else current=i;
        caret=i;
        ensure(h,i);
        if ((style&1) && changed) h.command(1);
    }
    void key(Host& h,Word vk) {
        if (!count) return;
        auto i=multi() ? caret : current;
        switch (vk) {
        case 0x25: case 0x26: --i; break;
        case 0x27: case 0x28: ++i; break;
        case 0x24: i=0; break;
        case 0x23: i=count-1; break;
        case 0x21: i-=page(h); break;
        case 0x22: i+=page(h); break;
        case 0x20: i=caret; break;
        default: return;
        }
        user_select(h,std::clamp(i,0,count-1),h.modifiers,vk==0x20);
    }
    void draw(Host& h,offscreen::Surface& canvas,offscreen::Style font,
              offscreen::Color ink,offscreen::Color paper,offscreen::Color ground) {
        canvas.fill(h.area,ground);
        auto generation=revision;
        int y=0;
        for (int i=top;i<count && y<h.area.bottom;++i) {
            Rect r{0,y,h.area.right,y+row_height(i)};
            y=r.bottom;
            bool on=chosen(i);
            if (owner_draw()) {
                Word state=(on ? 1u : 0u) | (h.focused && caret==i ? 16u : 0u);
                Draw n{2,h.id,Word(i),1,state,0,h.hwnd,0,r,no_data() ? 0 : items[i]->data};
                h.owner(0x2b,&n,sizeof(n));
                if (h.destroying || generation!=revision) return;
            } else {
                if (on) canvas.fill(r,0xd77800);
                canvas.text(std::array{r},2,r.top,items[i]->text,on ? 0xffffff : ink,
                            on ? 0xd77800 : paper,false,font);
            }
        }
        canvas.present();
    }

    std::optional<Va> message(Host& h,Word id,Va first,Va second) {
        auto& m=h.call.memory;
        int i=int(first),j=int(second);
        switch (id) {
        case 1:
            if (owner_draw() && !variable()) height=measure(h,0,0);
            return 0;
        case 2: reset(h); return 0;
        case 7: case 8:
            dirty=true;
            if (style&1) h.command(id==7 ? 4 : 5);
            return 0;
        case 0x87: return 0x81;
        case 0x100: key(h,Word(first)); return 0;
        case 0x102: {
            if (!strings() || !count || first<32 || first==127) return 0;
            auto prefix=fold_case(Text(1,char16_t(first)));
            for (int n=1;n<=count;++n) {
                int k=((multi() ? caret : current)+n)%count;
                if (fold_case(items[k]->text).starts_with(prefix)) {
                    user_select(h,k,0,false);
                    break;
                }
            }
            return 0;
        }
        case 0x201: case 0x203: {
            int x=std::int16_t(second),y=std::int16_t(second>>16);
            int k=hit(y);
            if (!valid(k) || !h.area.contains(x,y) || !rect(h,k).contains(x,y)) return 0;
            if (id==0x203) { if (style&1) h.command(2); }
            else user_select(h,k,Word(first),true);
            return 0;
        }
        case 0x180: return insert(h,-1,second,style&2);
        case 0x181: return insert(h,i,second,false);
        case 0x182: return erase(h,i);
        case 0x183: case 0x19b: {
            if (!multi() || !count) return error;
            bool on=id==0x183 ? i<=j : i!=0;
            if (id==0x19b) { i=std::uint16_t(second); j=std::uint16_t(second>>16); }
            if (!valid(i) || !valid(j)) return error;
            range(i,j,on);
            return 0;
        }
        case 0x184: reset(h); return 0;
        case 0x185:
            if (!multi() || (j!=-1 && !valid(j))) return error;
            if (j==-1) {
                if (count) range(0,count-1,first!=0);
            } else {
                selected[j]=first!=0;
                ensure(h,j);
            }
            return 0;
        case 0x186:
            if (multi() || (i!=-1 && !valid(i))) return error;
            current=i;
            dirty=true;
            if (i>=0) { caret=anchor=i; ensure(h,i); }
            return current;
        case 0x187: return valid(i) ? Va(chosen(i)) : error;
        case 0x188: return multi() ? caret : current;
        case 0x189: case 0x18a: {
            if (!valid(i) || no_data() || (id==0x189 && !second)) return error;
            auto& row=*items[i];
            if (!strings()) {
                if (id==0x189) m.write(second,row.data);
                return sizeof(row.data);
            }
            if (id==0x189) m.write(second,row.text.c_str(),(row.text.size()+1)*2);
            return row.text.size();
        }
        case 0x18b: return count;
        case 0x18c: case 0x18f: case 0x1a2: {
            auto k=find(h,i,second,id==0x1a2);
            if (id==0x18c) {
                if (multi() || !valid(k)) return error;
                current=caret=anchor=k;
                ensure(h,k);
            }
            return k;
        }
        case 0x18e: return top;
        case 0x190: return multi() ? Va(std::count(selected.begin(),selected.end(),true)) : error;
        case 0x191: {
            if (!multi() || i<0 || (i && !second)) return error;
            int n=0;
            for (int k=0;k<count && n<i;++k)
                if (selected[k]) m.write(second+sizeof(int)*n++,k);
            return n;
        }
        case 0x193: return extent;
        case 0x194: extent=Word(first); return 0;
        case 0x197:
            if (i<0 || (!valid(i) && i!=0)) return error;
            top=variable() ? i : std::min(i,std::max(0,count-page(h)));
            dirty=true;
            return 0;
        case 0x198:
            if (!valid(i) || !second) return error;
            m.write(second,rect(h,i));
            return 0;
        case 0x199: return valid(i) && !no_data() ? items[i]->data : error;
        case 0x19a:
            if (no_data() || (i!=-1 && !valid(i))) return error;
            if (i==-1) for (auto& row : items) row->data=second;
            else items[i]->data=second;
            dirty=true;
            return 0;
        case 0x19c:
            if (!valid(i)) return error;
            anchor=i;
            return 0;
        case 0x19d: return anchor;
        case 0x19e:
            if (!valid(i) || !multi()) return error;
            caret=i;
            ensure(h,i);
            return 0;
        case 0x19f: return caret;
        case 0x1a0:
            if (!(second&0xffff) || (second&0xffff)>255 || (variable() && !valid(i))) return error;
            if (variable()) items[i]->height=second&0xffff;
            else height=second&0xffff;
            dirty=true;
            return 0;
        case 0x1a1: return variable() && !valid(i) ? error : Va(row_height(i));
        case 0x1a5: return std::exchange(locale,Word(first));
        case 0x1a6: return locale;
        case 0x1a7:
            if (!no_data() || i<0) return error;
            if (i>100000000) return no_space;
            if (multi()) selected.resize(i);
            count=i;
            if (current>=i) current=-1;
            for (auto k : {&top,&anchor,&caret}) *k=std::min(*k,std::max(0,i-1));
            ++revision;
            dirty=true;
            return 0;
        case 0x1a8:
            if (i<0 || i>10000000-count) return no_space;
            if (!no_data()) items.reserve(std::min(count+i,65536));
            return count+i;
        case 0x1a9: {
            int x=std::int16_t(second), y=std::int16_t(second>>16);
            return std::uint16_t(hit(y)) | (h.area.contains(x,y) ? 0u : 0x10000u);
        }
        case 0x1b2: return page(h);
        default: return {};
        }
    }
};
} // namespace transmute::win64::controls
