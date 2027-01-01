#pragma once

#include "win64/gui/list_items.hpp"

#include <unordered_map>

namespace transmute::win64::controls {

// Guest HTREEITEMs are unique within a window lifetime. Neither the tree
// nor notifications expose host Node addresses, even during nested sends.
struct Tree {
    using Word = std::uint32_t;
    using Text = std::u16string;
    using Rect = offscreen::Rect;
    using Host = lists::Host;
    using Notification = lists::Notification;
    static constexpr Va root=Va(-65536), first=root+1, last=root+2, sorted=root+3;
    struct Item {
        Word mask,pad;
        Va id;
        Word state,state_mask;
        Va text;
        int capacity,image,selected,children;
        Va data;
    };
    struct Display { Notification hdr; Item item; };
    struct Event {
        Notification hdr;
        Word action,pad;
        Item old,next;
        int x,y;
    };
    static_assert(sizeof(Item)==56 && sizeof(Display)==80 && sizeof(Event)==152);
    struct Fields {
        Text text;
        bool callback{};
        int image{-2},selected{-2},children{};
    };
    struct Node {
        Va id{},parent{},data{};
        Fields value;
        Word bits{};
        std::vector<Va> children;
        int line{-1},depth{};
        bool expanding{},removing{};
    };
    using Ref=std::shared_ptr<Node>;
    std::unordered_map<Va,Ref> nodes;
    std::vector<Va> roots,visible;
    Va caret{},drop{},serial{},revision{},normal_images{},state_images{},tips{};
    Word style,extended{},paper{0xffffffff},ink{0xffffffff},line_color{0xffffffff};
    int height{20},indent{18},top{};
    bool dirty{},stale{true},unicode{true},sorting{};

    explicit Tree(Word flags) : style(flags) {}
    static Va special(Va id) {
        return id>=0xffff0000 && id<=0xffff0003 ? Va(std::int32_t(id)) : id;
    }
    Ref lookup(Va id) const {
        auto it=nodes.find(id);
        return it==nodes.end() || it->second->removing ? nullptr : it->second;
    }
    Word state(const Ref& n) const {
        return (n->bits&~10u) | (n->id==caret ? 2u : 0u) | (n->id==drop ? 8u : 0u);
    }
    Item record(const Ref& node) const {
        Item out{};
        if (node) {
            out.mask=0x1c;
            out.id=node->id;
            out.state=state(node);
            out.state_mask=~Word{};
            out.data=node->data;
        }
        return out;
    }
    Va notice(Host& h,int code,Word action,const Ref& old,const Ref& next,int x=0,int y=0) {
        auto p=h.scratch(sizeof(Event));
        h.call.memory.write(p,Event{{h.hwnd,h.id,code,0},action,0,record(old),record(next),x,y});
        return h.notify(p);
    }
    void changed() { ++revision; dirty=stale=true; }
    void layout() {
        if (!stale) return;
        // A guest can construct a deeply nested tree. Traverse iteratively
        // so neither layout nor deletion consumes a host frame per level.
        visible.clear();
        std::vector<std::pair<Va,int>> todo;
        auto push=[&](const std::vector<Va>& ids,int depth) {
            for (auto it=ids.rbegin();it!=ids.rend();++it) todo.emplace_back(*it,depth);
        };
        push(roots,0);
        while (!todo.empty()) {
            auto [id,depth]=todo.back();
            todo.pop_back();
            auto n=lookup(id);
            if (!n) continue;
            n->line=int(visible.size());
            n->depth=depth;
            visible.push_back(id);
            if (n->bits&0x20) push(n->children,depth+1);
        }
        top=std::min(top,std::max(0,int(visible.size())-1));
        stale=false;
    }
    int position(const Ref& n) {
        layout();
        return n && n->line>=0 && n->line<int(visible.size()) && visible[n->line]==n->id ? n->line : -1;
    }
    Va at(int line) const {
        return line>=0 && line<int(visible.size()) ? visible[line] : 0;
    }
    Va next(Word kind,Va id) {
        if (kind==0 || (kind==4 && (!id || special(id)==root))) return roots.empty() ? 0 : roots.front();
        if (kind==9) return caret;
        if (kind==8) return drop;
        if (kind==5 || kind==10) {
            layout();
            return kind==5 ? at(top) : at(int(visible.size())-1);
        }
        auto n=lookup(id);
        if (!n) return 0;
        if (kind==4) return n->children.empty() ? 0 : n->children.front();
        if (kind==3) return n->parent;
        if (kind==6 || kind==7) {
            int k=position(n);
            return k<0 ? 0 : at(k+(kind==6 ? 1 : -1));
        }
        if (kind!=1 && kind!=2) return 0;
        auto& peers=n->parent ? nodes.at(n->parent)->children : roots;
        auto it=std::find(peers.begin(),peers.end(),id);
        if (it==peers.end()) return 0;
        if (kind==1) return ++it==peers.end() ? 0 : *it;
        return it==peers.begin() ? 0 : *--it;
    }

    bool fields(Host& h,const Ref& n,Word mask,Fields& value,int room=260) {
        value=n->value;
        Word ask=(value.callback ? 1 : 0) | (value.image==-1 ? 2 : 0) |
                 (value.selected==-1 ? 32 : 0) | (value.children==-1 ? 64 : 0);
        ask&=mask;
        if (!ask) return true;
        room=std::clamp(room,1,32768);
        auto p=h.scratch(sizeof(Display)+2*room);
        bool wide=unicode;
        Display d{{h.hwnd,h.id,wide ? -452 : -403,0},record(n)};
        d.item.mask=ask;
        if (ask&1) {
            d.item.text=p+sizeof(d);
            d.item.capacity=room;
            h.call.memory.write(d.item.text,char16_t{});
        }
        h.call.memory.write(p,d);
        h.notify(p);
        if (h.destroying || !lookup(n->id)) return false;
        d=h.call.memory.read<Display>(p);
        if (ask&1) {
            value.callback=false;
            value.text.clear();
            if (d.item.text && d.item.text!=Va(-1)) {
                if (d.item.text==p+sizeof(d)) {
                    Va end=d.item.text+(room-1)*(wide ? 2 : 1);
                    if (wide) h.call.memory.write(end,char16_t{});
                    else h.call.memory.write(end,std::uint8_t{});
                }
                value.text=lists::read_text(h.call,d.item.text,wide);
            }
        }
        if (ask&2) value.image=d.item.image;
        if (ask&32) value.selected=d.item.selected;
        if (ask&64) value.children=d.item.children;
        if (d.item.mask&0x1000) {
            if (ask&1) { n->value.callback=false; n->value.text=value.text; }
            if (ask&2) n->value.image=value.image;
            if (ask&32) n->value.selected=value.selected;
            if (ask&64) n->value.children=value.children;
        }
        return true;
    }

    bool get(Host& h,Va address,bool wide) {
        if (!address) return false;
        auto& m=h.call.memory;
        auto n=lookup(m.read<Va>(address+8));
        if (!n) return false;
        Word mask=m.read<Word>(address);
        auto room=mask&1 ? m.read<int>(address+32) : 0;
        auto text=mask&1 ? m.read<Va>(address+24) : 0;
        Fields value;
        if (!fields(h,n,mask,value,room)) return false;
        if (mask&1) lists::copy_text(h.call,text,room,value.text,wide);
        if (mask&2) m.write(address+36,value.image);
        if (mask&4) m.write(address+48,n->data);
        if (mask&8) m.write(address+16,state(n));
        if (mask&32) m.write(address+40,value.selected);
        if (mask&64) m.write(address+44,n->children.empty() ? value.children : 1);
        return true;
    }

    void update(Host& h,const Ref& n,Va address,bool wide) {
        auto& m=h.call.memory;
        auto mask=m.read<Word>(address);
        if (mask&1) {
            auto p=m.read<Va>(address+24);
            n->value.callback=p==Va(-1);
            n->value.text=n->value.callback ? Text{} : lists::read_text(h.call,p,wide);
        }
        if (mask&2) n->value.image=m.read<int>(address+36);
        if (mask&4) n->data=m.read<Va>(address+48);
        if (mask&32) n->value.selected=m.read<int>(address+40);
        if (mask&64) n->value.children=m.read<int>(address+44);
        if (mask&8) {
            auto bits=m.read<Word>(address+16), change=m.read<Word>(address+20);
            n->bits=(n->bits&~change)|(bits&change);
            if ((change&2) && ((bits&2) || caret==n->id)) caret=bits&2 ? n->id : 0;
            if ((change&8) && ((bits&8) || drop==n->id)) drop=bits&8 ? n->id : 0;
        }
        changed();
    }

    Va insert(Host& h,Va address,bool wide) {
        if (!address || h.destroying || serial==0x0fffffff) return 0;
        auto& m=h.call.memory;
        auto parent=special(m.read<Va>(address));
        auto after=special(m.read<Va>(address+8));
        if (parent==root) parent=0;
        auto container=lookup(parent);
        if (parent && !container) return 0;
        auto& siblings=container ? container->children : roots;
        auto pos=siblings.begin();
        if (after==last) pos=siblings.end();
        else if (after!=sorted && after && after!=first) {
            pos=std::find(siblings.begin(),siblings.end(),after);
            if (pos==siblings.end()) return 0;
            ++pos;
        }
        auto n=std::make_shared<Node>();
        n->id=0x200000000000ull | ((h.hwnd&0xffff)<<28) | ++serial;
        n->parent=parent;
        if (style&0x100) n->bits=0x1000;
        update(h,n,address+16,wide);
        if (after==sorted) {
            auto key=fold_case(n->value.text);
            while (pos!=siblings.end() && fold_case(nodes.at(*pos)->value.text)<=key) ++pos;
        }
        nodes.emplace(n->id,n);
        siblings.insert(pos,n->id);
        return n->id;
    }

    bool erase(Host& h,Va id) {
        std::vector<Ref> removed;
        if (!id || special(id)==root) {
            for (auto child : roots) removed.push_back(nodes.at(child));
            roots.clear();
        } else {
            auto n=lookup(id);
            if (!n) return false;
            std::erase(n->parent ? nodes.at(n->parent)->children : roots,id);
            removed.push_back(n);
        }
        for (std::size_t i=0;i<removed.size();++i) {
            auto n=removed[i];
            n->removing=true;
            if (caret==n->id) caret=0;
            if (drop==n->id) drop=0;
            for (auto child : n->children) removed.push_back(nodes.at(child));
        }
        for (auto& n : removed) nodes.erase(n->id);
        if (nodes.empty()) {
            if (nodes.bucket_count() > 64) std::unordered_map<Va,Ref>().swap(nodes);
            if (roots.capacity() > 64) std::vector<Va>().swap(roots);
            if (visible.capacity() > 64) std::vector<Va>().swap(visible);
        }
        changed();
        for (auto it=removed.rbegin();it!=removed.rend();++it)
            notice(h,unicode ? -458 : -409,0,*it,nullptr);
        return true;
    }

    bool expand(Host& h,const Ref& n,Word flags,bool user=false) {
        if (!n || n->expanding || !(flags&3)) return false;
        auto open=bool(n->bits&0x20);
        bool desired=(flags&3)==3 ? !open : (flags&3)==2;
        bool reset=(flags&0x8000) && !desired;
        if (desired==open && !reset) return true;
        if (desired && n->children.empty() && !n->value.children) return false;
        struct Guard { bool& active; ~Guard(){active=false;} } guard{n->expanding};
        n->expanding=true;
        Word action=desired ? 2 : 1;
        bool signal=user || !(n->bits&0x40);
        if (signal && notice(h,unicode ? -454 : -405,action,nullptr,n)) return false;
        // A lazy owner can add children synchronously in TVN_ITEMEXPANDING.
        if (h.destroying || !lookup(n->id) || (desired && n->children.empty())) return false;
        if (desired) {
            n->bits|=0x60; // TVIS_EXPANDED | TVIS_EXPANDEDONCE
            if (flags&0x4000) n->bits|=0x80;
        } else {
            n->bits&=~0xa0u;
            if (reset) {
                n->bits&=~0x40u;
                auto children=n->children;
                for (auto child : children) {
                    erase(h,child);
                    if (h.destroying || !lookup(n->id)) return false;
                }
            }
        }
        changed();
        if (signal) notice(h,unicode ? -455 : -406,action,nullptr,n);
        return !h.destroying && lookup(n->id);
    }

    bool reveal(Host& h,const Ref& n,bool first_row,bool& scrolled) {
        if (!n) return false;
        std::vector<Ref> ancestors;
        for (auto p=lookup(n->parent);p;p=lookup(p->parent))
            if (!(p->bits&0x20)) ancestors.push_back(p);
        for (auto it=ancestors.rbegin();it!=ancestors.rend();++it)
            if (!expand(h,*it,2) || !lookup(n->id)) return false;
        int line=position(n);
        if (line<0) return false;
        int old=top;
        int page=std::max(1,h.area.bottom/height);
        if (first_row) top=std::min(line,std::max(0,int(visible.size())-page));
        else if (line<top) top=line;
        else if (line>=top+page) top=line-page+1;
        if (top!=old) dirty=true;
        scrolled=top!=old && ancestors.empty();
        return true;
    }

    bool select(Host& h,Word kind,Va id,Word action=0,int x=0,int y=0) {
        auto n=lookup(id);
        if (id && !n) return false;
        bool scrolled{};
        if (kind==5) return reveal(h,n,true,scrolled);
        if (kind==8) { drop=id; dirty=true; return true; }
        if (kind!=9) return false;
        if (caret==id) return true;
        auto old=lookup(caret);
        if (notice(h,unicode ? -450 : -401,action,old,n,x,y)) return false;
        if (h.destroying || caret!=(old ? old->id : 0) || (id && !lookup(id))) return false;
        if (id && !reveal(h,n,false,scrolled)) return false;
        caret=id;
        dirty=true;
        notice(h,unicode ? -451 : -402,action,old,n,x,y);
        return !h.destroying;
    }

    bool sort(Host& h,Va parent,Va callback=0,Va argument=0) {
        if (sorting) return false;
        if (special(parent)==root) parent=0;
        auto n=lookup(parent);
        if (parent && !n) return false;
        auto& children=n ? n->children : roots;
        struct Reset { bool& sorting; ~Reset(){sorting=false;} } reset{sorting};
        sorting=true;
        auto generation=revision;
        auto order=children;
        auto temp=order;
        std::unordered_map<Va,Text> keys;
        if (!callback) for (auto id : order) {
            Fields value;
            if (!fields(h,lookup(id),1,value) || revision!=generation) return false;
            keys.emplace(id,fold_case(value.text));
        }
        // Never pass a guest comparator to a host sorting algorithm. A
        // bounded merge tolerates inconsistent results and nested mutation.
        for (std::size_t width=1;width<order.size();width*=2) {
            for (std::size_t begin=0;begin<order.size();begin+=2*width) {
                auto mid=std::min(begin+width,order.size()), end=std::min(begin+width*2,order.size());
                auto i=begin,j=mid;
                for (auto k=begin;k<end;++k) {
                    bool left=j==end;
                    if (i<mid && j<end) {
                        auto a=order[i],b=order[j];
                        if (callback) {
                            std::array<Va,3> args{nodes.at(a)->data,nodes.at(b)->data,argument};
                            left=int(h.call.callback(callback,args))<=0;
                            if (h.destroying || revision!=generation) return false;
                        } else left=keys.at(a)<=keys.at(b);
                    }
                    temp[k]=left ? order[i++] : order[j++];
                }
            }
            temp.swap(order);
        }
        children.swap(order);
        changed();
        return true;
    }

    int left(const Ref& n) const {
        auto level=n->depth+int((style&4)!=0);
        return int(std::min(std::int64_t(level)*indent,std::int64_t(0x70000000)));
    }
    int icon_width(Host& h,Va list) const {
        if (auto size=h.bitmaps.item_size(list,0)) return size->width+2;
        return 0;
    }
    Rect label(Host& h,const Ref& n,const Fields& value) const {
        auto x=left(n)+icon_width(h,normal_images);
        if ((style&0x100) || (n->bits&0xf000))
            x+=std::max(16,icon_width(h,state_images));
        int y=(n->line-top)*height;
        int width=std::min(0x1000000,h.canvas.measure(value.text,h.font).width);
        return {x,y,x+width+4,y+height};
    }
    bool rect(Host& h,Va p,bool text) {
        if (!p) return false;
        auto n=lookup(h.call.memory.read<Va>(p));
        auto i=position(n);
        if (i<top || i-top>(h.area.bottom-1)/height) return false;
        int y=(i-top)*height;
        Rect r{0,y,h.area.right,y+height};
        if (text) {
            auto generation=revision;
            Fields value;
            if (!fields(h,n,1,value) || generation!=revision) return false;
            r=label(h,n,value);
        }
        h.call.memory.write(p,r);
        return true;
    }
    Va hit(Host& h,int x,int y,Word& flags) {
        flags=1;
        if (!h.area.contains(x,y)) return 0;
        layout();
        auto n=lookup(at(top+y/height));
        if (!n) return 0;
        Fields value;
        auto generation=revision;
        if (!fields(h,n,1,value) || generation!=revision) return 0;
        auto r=label(h,n,value);
        if (x<left(n)) flags=(style&1) && x>=left(n)-indent &&
            (!n->children.empty() || value.children) ? 0x10 : 8;
        else if (x<r.left-icon_width(h,normal_images)) flags=0x40;
        else if (x<r.left) flags=2;
        else if (x<r.right) flags=4;
        else flags=0x20;
        return n->id;
    }
    void draw(Host& h) {
        layout();
        auto bg=paper==0xffffffff ? 0xffffff : paper;
        auto fg=ink==0xffffffff ? 0u : ink;
        h.canvas.fill(h.area,bg);
        const auto generation=revision;
        int y=0;
        for (int i=top;i<int(visible.size()) && y<h.area.bottom;++i,y+=height) {
            auto n=lookup(visible[i]);
            Fields value;
            if (!fields(h,n,1|64|(caret==n->id ? 32 : 2),value) || generation!=revision) return;
            int x=left(n),mid=y+height/2;
            if ((style&1) && (value.children || !n->children.empty()) && x>=indent) {
                auto pen=line_color==0xffffffff ? 0x606060 : line_color;
                int at=x-indent/2;
                h.canvas.fill({at-4,mid-4,at+5,mid+5},pen);
                h.canvas.fill({at-3,mid-3,at+4,mid+4},bg);
                h.canvas.fill({at-2,mid,at+3,mid+1},pen);
                if (!(n->bits&0x20)) h.canvas.fill({at,mid-2,at+1,mid+3},pen);
            }
            auto r=label(h,n,value);
            if ((style&0x100) || (n->bits&0xf000)) {
                int state_img=int((n->bits>>12)&15)-1;
                if (state_img>=0 && state_images)
                    h.bitmaps.draw_item(state_images,state_img,h.canvas,x,y);
                else {
                    h.canvas.fill({x+1,mid-6,x+13,mid+6},0x606060);
                    h.canvas.fill({x+2,mid-5,x+12,mid+5},bg);
                    if (state_img==1) h.canvas.fill({x+4,mid-3,x+10,mid+3},0x804000);
                }
                x+=std::max(16,icon_width(h,state_images));
            }
            auto image=caret==n->id && value.selected>=0 ? value.selected : value.image;
            if (image>=0) h.bitmaps.draw_item(normal_images,image,h.canvas,x,y);
            bool selected=caret==n->id || drop==n->id;
            if (selected) h.canvas.fill(r,0xd77800);
            if (!value.text.empty())
                h.canvas.text(std::array{r},r.left+2,y+2,value.text,selected ? 0xffffff : fg,
                              selected ? 0xd77800 : bg,false,h.font);
        }
        h.canvas.present();
    }

    void input(Host& h,Word id,Va first_key,Va second) {
        if (id==0x100) {
            struct Key { Notification hdr; std::uint16_t key,pad; Word flags; };
            auto p=h.scratch(sizeof(Key));
            h.call.memory.write(p,Key{{h.hwnd,h.id,-412,0},std::uint16_t(first_key),0,0});
            h.notify(p);
            if (h.destroying) return;
            layout();
            auto n=lookup(caret);
            Va target{};
            int line=position(n);
            switch (first_key) {
            case 0x24: target=at(0); break;
            case 0x23: target=at(int(visible.size())-1); break;
            case 0x26: target=at(std::max(0,line-1)); break;
            case 0x28: target=at(line+1); break;
            case 0x21: target=at(std::max(0,line-std::max(1,h.area.bottom/height))); break;
            case 0x22: target=at(std::min(int(visible.size())-1,line+std::max(1,h.area.bottom/height))); break;
            case 0x25:
                if (n && (n->bits&0x20)) expand(h,n,1,true);
                else target=next(3,caret);
                break;
            case 0x27:
                if (n && !(n->bits&0x20)) expand(h,n,2,true);
                else target=next(4,caret);
                break;
            case 0x20:
                if (n && (style&0x100)) { n->bits^=0x3000; dirty=true; }
                break;
            case 13: notice(h,-4,0,nullptr,n); break;
            default: break;
            }
            if (target) select(h,9,target,2);
            return;
        }
        Word flags{};
        int x=std::int16_t(second),y=std::int16_t(second>>16);
        auto n=lookup(hit(h,x,y,flags));
        if (h.destroying) return;
        if (id==0x202 || id==0x203) {
            if (notice(h,id==0x203 ? -3 : -2,0,nullptr,n,x,y) || h.destroying || !n ||
                !lookup(n->id)) return;
            if (id==0x203 && (flags&6)) expand(h,n,3,true);
        } else if (n) {
            if (flags==0x10) expand(h,n,3,true);
            else if (flags==0x40 && (style&0x100)) { n->bits^=0x3000; dirty=true; }
            else if ((flags&6) || (style&0x1000)) select(h,9,n->id,1,x,y);
        }
    }

    std::optional<Va> message(Host& h,Word id,Va w,Va l) {
        auto& m=h.call.memory;
        if (id==2) { erase(h,0); return 0; }
        if (id==0x87) return 0x81;
        if (id==0x100 || (id>=0x201 && id<=0x203)) { input(h,id,w,l); return 0; }
        if (id==0x2005) return std::exchange(unicode,w!=0);
        if (id==0x2006) return unicode;
        if (id<0x1100 || id>=0x1200) return {};
        switch (id-0x1100) {
        case 0: case 50: return insert(h,l,id==0x1132);
        case 1: return erase(h,l);
        case 2: return expand(h,lookup(l),Word(w));
        case 4: return rect(h,l,w!=0);
        case 5: return nodes.size();
        case 6: return indent;
        case 7: indent=std::clamp(int(w),5,32767); dirty=true; return 0;
        case 8: return w==0 ? normal_images : w==2 ? state_images : 0;
        case 9:
            if (w!=0 && w!=2) return 0;
            dirty=true;
            return std::exchange(w ? state_images : normal_images,l);
        case 10: return next(Word(w),l);
        case 11: return select(h,Word(w),l);
        case 12: case 62: return get(h,l,id==0x113e);
        case 13: case 63: {
            if (!l) return 0;
            auto n=lookup(m.read<Va>(l+8));
            if (!n) return 0;
            update(h,n,l,id==0x113f);
            return 1;
        }
        case 16: return h.area.bottom/height;
        case 17: {
            if (!l) return 0;
            Word flags{};
            auto item=hit(h,m.read<int>(l),m.read<int>(l+4),flags);
            m.write(l+8,flags);
            m.write(l+16,item);
            return item;
        }
        case 19: return sort(h,l);
        case 20: {
            bool scrolled{};
            return reveal(h,lookup(l),false,scrolled) && scrolled;
        }
        case 21:
            if (!l || !m.read<Va>(l+8)) return 0;
            return sort(h,m.read<Va>(l),m.read<Va>(l+8),m.read<Va>(l+16));
        case 24: return std::exchange(tips,w);
        case 25: return tips;
        case 27: {
            int value=int(w)==-1 ? 20 : std::clamp(int(w),2,32767);
            if (!(style&0x4000)) value&=~1;
            dirty=true;
            return std::exchange(height,value);
        }
        case 28: return height;
        case 29: dirty=true; return std::exchange(paper,Word(l));
        case 30: dirty=true; return std::exchange(ink,Word(l));
        case 31: return paper;
        case 32: return ink;
        case 39: {
            auto n=lookup(w);
            return n ? state(n)&Word(l) : 0;
        }
        case 40: dirty=true; return std::exchange(line_color,Word(l));
        case 41: return line_color;
        case 44: {
            Word mask=w ? Word(w) : ~Word{};
            extended=(extended&~mask)|(Word(l)&mask);
            dirty=true;
            return 0;
        }
        case 45: return extended;
        default: return {};
        }
    }
};
} // namespace transmute::win64::controls
