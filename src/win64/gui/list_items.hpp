#pragma once

#include "win64/gui/list_header.hpp"

#include <map>
#include <memory>

namespace transmute::win64::lists {

// Only guest addresses cross WM_NOTIFY. Scratch is scoped to the current
// message so a callback can make a nested request without clobbering its own.
struct Host {
    Call& call;
    Va hwnd, id;
    const bool& destroying;
    std::function<Va(Va)> scratch;
    std::function<Va(Va)> notify;
    offscreen::Surface& canvas;
    gdi::Bitmaps& bitmaps;
    Rect area;
    offscreen::Style font;
    Word modifiers{}; // LVKF_ALT, LVKF_CONTROL, LVKF_SHIFT
};

struct Notification { Va from, id; int code; Word pad; };
struct Change {
    Notification hdr;
    int index, sub;
    Word state, old, changed;
    int x, y;
    Word pad;
    Va data;
};
struct Item {
    Word mask;
    int index, sub;
    Word state, state_mask, pad;
    Va text;
    int capacity, image;
    Va data;
    int indent, group;
    Word count, reserved;
    Va columns, formats;
    int group_index, tail;
};
struct Display { Notification hdr; Item item; };
static_assert(sizeof(Change) == 64 && offsetof(Change,data) == 56 && sizeof(Display) == 112);

struct Items {
    static constexpr int limit = 100000000;
    struct Cell {
        Text text;
        int image{-2};
        bool callback{};
    };
    struct Cells {
        using Entry = std::pair<int, Cell>;
        std::vector<Entry> items;
        auto end() const noexcept { return items.end(); }
        auto find(int key) const {
            if (key >= 0 && std::size_t(key) < items.size() && items[std::size_t(key)].first == key)
                return items.begin() + key;
            if (items.size() <= 8) {
                for (auto it = items.begin(); it != items.end(); ++it)
                    if (it->first == key) return it;
                return items.end();
            }
            auto it = std::lower_bound(items.begin(), items.end(), key,
                                       [](const Entry& e, int k) { return e.first < k; });
            return (it != items.end() && it->first == key) ? it : items.end();
        }
        Cell& operator[](int key) {
            if (items.empty() || key > items.back().first) return items.emplace_back(key, Cell{}).second;
            if (key == items.back().first) return items.back().second;
            if (key >= 0 && std::size_t(key) < items.size() && items[std::size_t(key)].first == key)
                return items[std::size_t(key)].second;
            auto it = std::lower_bound(items.begin(), items.end(), key,
                                       [](const Entry& e, int k) { return e.first < k; });
            if (it != items.end() && it->first == key) return it->second;
            return items.emplace(it, key, Cell{})->second;
        }
    };
    struct Row {
        Va data{};
        Word state{};
        int indent{};
        Cells cells;
        bool deleting{};
    };
    using Ref = std::shared_ptr<Row>;
    std::vector<Ref> rows;
    // Selection boundaries alternate on/off at the start and exclusive
    // end of each run. Shift+End can select 100 million virtual items
    // without materializing a per-row state or issuing that many callbacks.
    std::map<int,bool> selection;
    int virtual_count{}, virtual_focus{-1};
    bool owner{}, unicode{true}, dirty{}, sorting{}, clearing{};
    Word extended{}, style{}, callback_mask{};
    int mark{-1}, hot{-1};
    Va revision{};

    int count() const { return owner ? virtual_count : int(rows.size()); }
    bool valid(int i) const { return i >= 0 && i < count(); }
    int locate(int hint, const Ref& row) const {
        if (owner || (valid(hint) && rows[hint] == row)) return valid(hint) ? hint : -1;
        auto found = std::find(rows.begin(),rows.end(),row);
        return found == rows.end() ? -1 : int(found-rows.begin());
    }
    Va data(int i) const { return owner ? 0 : rows[i]->data; }
    bool selected(int i) const {
        auto after=selection.upper_bound(i);
        return after!=selection.begin() && std::prev(after)->second;
    }
    void select(int first,int end,bool on) {
        if (first>=end) return;
        bool before=selected(first-1), after=selected(end);
        selection.erase(selection.lower_bound(first),selection.upper_bound(end));
        if (before!=on) selection[first]=on;
        if (after!=on) selection[end]=after;
    }
    Word state(int i) const {
        if (!owner) return rows[i]->state;
        return (i==virtual_focus ? 1u : 0u) | (selected(i) ? 2u : 0u);
    }
    int selected_count() const {
        if (!owner)
            return int(std::count_if(rows.begin(),rows.end(),[](auto& row){return row->state & 2;}));
        int n=0;
        for (auto [i,on] : selection) n+=on ? -i : i;
        return n;
    }
    int next(int start, Word flags) const {
        if (start < -1 || start >= count()) return -1;
        const Word mask = flags & 15;
        if (owner) {
            if (mask & ~3u) return -1;
            if (mask & 1)
                return virtual_focus>start && (!(mask & 2) || selected(virtual_focus)) ? virtual_focus : -1;
            if (!valid(start+1)) return -1;
            if (!mask || selected(start+1)) return start+1;
            auto next=selection.upper_bound(start+1);
            return next==selection.end() ? -1 : next->first;
        }
        for (int i = start+1; i < count(); ++i) if ((state(i) & mask) == mask) return i;
        return -1;
    }

    bool select_range(Host& h,int first,int end,bool on) {
        struct Range { Notification hdr; int first,last; Word state,old; };
        static_assert(sizeof(Range)==40);
        auto generation=revision;
        while (first<end) {
            auto next=selection.upper_bound(first);
            int stop=next==selection.end() ? end : std::min(next->first,end);
            if (selected(first)!=on) {
                select(first,stop,on);
                dirty=true;
                auto p=h.scratch(sizeof(Range));
                h.call.memory.write(p,Range{{h.hwnd,h.id,-115,0},first,stop-1,
                                            on ? 2u : 0u,on ? 0u : 2u}); // LVN_ODSTATECHANGED
                h.notify(p);
                if (h.destroying || generation!=revision) return false;
            }
            first=stop;
        }
        return true;
    }
    Va notify(Host& h, int code, int i, Va param, Word value=0, Word old=0,
              Word mask=0, int sub=0, int x=0, int y=0) {
        auto p = h.scratch(sizeof(Change));
        h.call.memory.write(p, Change{{h.hwnd,h.id,code,0},i,sub,value,old,mask,x,y,0,param});
        return h.notify(p);
    }

    bool cell(Host& h, int i, int sub, Word mask, Cell& result, int room=260) {
        if (!valid(i) || sub < 0 || sub >= Header::column_limit) return false;
        const auto row = owner ? Ref{} : rows[i];
        if (row) {
            auto pos = row->cells.find(sub);
            if (pos != row->cells.end()) result = pos->second;
        } else {
            result.callback = true;
            result.image = -1;
        }
        Word ask = 0;
        if (result.callback && (mask & 1) && !(mask & 0x800)) ask |= 1;
        if (result.image == -1 && (mask & 2)) ask |= 2;
        if (!ask) return true;
        room = std::clamp(room,1,32768);
        const auto p = h.scratch(sizeof(Display)+2*room);
        Display d{{h.hwnd,h.id,unicode ? -177 : -150,0},{}};
        d.item.mask = ask;
        d.item.index = i;
        d.item.sub = sub;
        d.item.data = data(i);
        if (ask & 1) {
            d.item.text = p+sizeof(Display);
            d.item.capacity = room;
            h.call.memory.write(d.item.text,char16_t{});
        }
        h.call.memory.write(p,d);
        h.notify(p);
        if (h.destroying || locate(i,row) != i) return false;
        d = h.call.memory.read<Display>(p);
        if (ask & 1) {
            result.callback = false;
            result.text.clear();
            if (d.item.text && d.item.text != Va(-1)) {
                if (d.item.text == p+sizeof(Display)) {
                    // The callback may have filled the entire writable extent.
                    auto end = d.item.text + Va(room-1)*(unicode ? 2 : 1);
                    if (unicode) h.call.memory.write(end,char16_t{});
                    else h.call.memory.write(end,std::uint8_t{});
                }
                result.text = read_text(h.call,d.item.text,unicode);
            }
        }
        if (ask & 2) result.image = d.item.image;
        if (row && (d.item.mask & 0x1000)) {
            auto& cache = row->cells[sub];
            if (ask & 1) { cache.text = result.text; cache.callback = false; }
            if (ask & 2) cache.image = result.image;
        }
        return true;
    }

    Word requested_state(Host& h,int i,Word mask) {
        if (!valid(i)) return 0;
        auto requested = mask & callback_mask;
        if (!requested) return state(i) & mask;
        auto row = owner ? Ref{} : rows[i];
        Display d{{h.hwnd,h.id,unicode ? -177 : -150,0},{}};
        d.item.mask = 8;
        d.item.state_mask = requested;
        d.item.index = i;
        d.item.data = data(i);
        auto p = h.scratch(sizeof(Display));
        h.call.memory.write(p,d);
        h.notify(p);
        if (h.destroying || locate(i,row)!=i) return 0;
        auto result = h.call.memory.read<Display>(p);
        return (state(i) & mask & ~requested) | (result.item.state & requested);
    }

    int find(Host& h, int after, Va address, bool wide) {
        if (!address || after < -1 || after >= count()) return -1;
        auto& m = h.call.memory;
        auto flags = m.read<Word>(address);
        if (owner) {
            struct Find {
                Notification hdr;
                int start;
                Word pad, flags, reserved;
                Va text, data;
                int x, y;
                Word key, tail;
            };
            static_assert(sizeof(Find)==72 && offsetof(Find,flags)==32);
            Find request{{h.hwnd,h.id,unicode ? -179 : -152,0},after+1,0,flags,0,0,0,0,0,0,0};
            auto p = h.scratch(sizeof(Find)+(wide!=unicode ? 0x20000 : 0));
            if (flags & 14) {
                request.text = m.read<Va>(address+8);
                if (wide!=unicode && request.text) {
                    auto value = read_text(h.call,request.text,wide);
                    request.text = p+sizeof(Find);
                    copy_text(h.call,request.text,0x10000,value,unicode);
                }
            }
            if (flags & 1) request.data = m.read<Va>(address+16);
            if (flags & 0x40) {
                request.x = m.read<int>(address+24);
                request.y = m.read<int>(address+28);
                request.key = m.read<Word>(address+32);
            }
            m.write(p,request);
            auto result = int(h.notify(p));
            return !h.destroying && valid(result) ? result : -1;
        }
        if (!(flags & 15) || (flags & 0x40)) return -1;
        auto key = flags & 1 ? m.read<Va>(address+16) : 0;
        auto term = flags & 14 ? fold_case(read_text(h.call,m.read<Va>(address+8),wide)) : Text{};
        int n = count(), attempts = flags & 0x20 ? n : n-after-1;
        for (int j=0; j<attempts; ++j) {
            int i = (after+j+1)%n;
            if ((flags & 1) && data(i)!=key) continue;
            if (flags & 14) {
                Cell value;
                if (!cell(h,i,0,1,value) || count()!=n) return -1;
                auto label = fold_case(value.text);
                if ((flags & 12) ? !label.starts_with(term) : label!=term) continue;
            }
            return i;
        }
        return -1;
    }

    bool get(Host& h, Va p, bool wide, int i, bool text_only, unsigned& length) {
        if (!p || !valid(i) || (text_only && owner)) return false;
        auto& m = h.call.memory;
        auto sub = m.read<int>(p+8);
        const auto mask = text_only ? 1u : m.read<Word>(p);
        auto capacity = mask & 1 ? m.read<int>(p+32) : 0;
        auto dest = mask & 1 ? m.read<Va>(p+24) : 0;
        Cell value;
        if (!cell(h,i,sub,mask,value,capacity)) return false;
        if (mask & 1) {
            if (value.callback) m.write(p+24,Va(-1));
            else length = copy_text(h.call,dest,capacity,value.text,wide);
        }
        if (mask & 2) m.write(p+36,value.image);
        if (mask & 4) m.write(p+40,data(i));
        if (mask & 8) {
            const auto row = owner ? Ref{} : rows[i];
            auto value = requested_state(h,i,m.read<Word>(p+16));
            if (h.destroying || locate(i,row)!=i) return false;
            m.write(p+12,value);
        }
        if (mask & 16) m.write(p+48,owner ? 0 : rows[i]->indent);
        return true;
    }

    // Never hold a reference to a vector element over guest code. The row
    // object stays alive, but its position may change or it may no longer
    // belong to this control when a notification returns.
    bool change_state(Host& h, int i, Word bits, Word mask) {
        if (!valid(i)) return false;
        const auto row = owner ? Ref{} : rows[i];
        const auto old = state(i);
        const auto value = (old & ~mask) | (bits & mask);
        if (old == value) return true;
        if (!owner && notify(h,-100,i,data(i),value,old,8)) return false;
        if (h.destroying || (i=locate(i,row))<0 || state(i)!=old) return false;
        const Word exclusive = (style & 4) ? 3 : 1;
        for (Word bit : {1u,2u}) if (bit & exclusive & value & mask) {
            auto prior = next(-1,bit);
            if (prior >= 0 && prior != i) {
                if (!change_state(h,prior,0,bit)) return false;
                if (h.destroying || (i=locate(i,row))<0 || state(i)!=old) return false;
                if (next(-1,bit)>=0) return false;
            }
        }
        if (!owner) row->state = value;
        else {
            if ((old^value)&2) select(i,i+1,value&2);
            if ((old^value)&1) virtual_focus=value&1 ? i : -1;
        }
        dirty = true;
        notify(h,-101,i,data(i),value,old,8);
        return !h.destroying;
    }

    bool states(Host& h, int i, Word bits, Word mask) {
        if (owner) mask &= 3; // Only selection and focus are stored for virtual items.
        if (i != -1) return change_state(h,i,bits,mask);
        if (bits & mask & ((style & 4) ? 3 : 1)) return false;
        if (owner) {
            Word old=(virtual_focus>=0 ? 1u : 0u) | (selection.empty() ? 0u : 2u);
            Word value=(old & ~mask) | (bits & mask);
            if (mask&1) virtual_focus=-1;
            if (mask&2) select(0,count(),bits&2);
            dirty = true;
            notify(h,-101,-1,0,value,old,8);
            return !h.destroying;
        }
        const auto snapshot = rows;
        bool success = true;
        for (int j=0; j<int(snapshot.size()) && !h.destroying; ++j) {
            auto k = locate(j,snapshot[j]);
            if (k >= 0 && !change_state(h,k,bits,mask)) success = false;
        }
        return success;
    }

    Va set(Host& h, Va p, bool wide, int i, bool insert, bool text_only) {
        const auto failure = insert ? Va(-1) : 0;
        if (owner || !p || (insert ? (i<0 || count()>=limit) : !valid(i))) return failure;
        auto& m = h.call.memory;
        const auto sub = m.read<int>(p+8);
        if (sub < 0 || sub >= Header::column_limit || (insert && sub)) return failure;
        const auto mask = text_only ? 1u : m.read<Word>(p);
        if (sub && (mask & ~(1u|2u|0x1000u))) return failure;
        if (insert) i = std::min(i,count());
        auto row = insert ? std::make_shared<Row>() : rows[i];
        Cell value;
        if (mask & 1) {
            auto text = m.read<Va>(p+24);
            value.callback = text == Va(-1);
            if (!value.callback) value.text = read_text(h.call,text,wide);
        }
        if (mask & 2) value.image = m.read<int>(p+36);
        const auto param = mask & 4 ? m.read<Va>(p+40) : row->data;
        const auto bits = mask & 8 ? m.read<Word>(p+12) : 0;
        const auto state_mask = mask & 8 ? m.read<Word>(p+16) : 0;
        const auto indent = mask & 16 ? m.read<int>(p+48) : row->indent;
        if (!insert && (mask & 8)) {
            if (!change_state(h,i,bits,state_mask) || (i=locate(i,row))<0) return failure;
        }
        const auto fields = mask & 23;
        if (!insert && fields) {
            if (notify(h,-100,i,row->data,0,0,fields,sub) ||
                h.destroying || (i=locate(i,row))<0) return failure;
        }
        if (mask & 1) {
            auto& target = row->cells[sub];
            target.text = std::move(value.text);
            target.callback = value.callback;
        }
        if (mask & 2) row->cells[sub].image = value.image;
        if (mask & 4) row->data = param;
        if (mask & 16) row->indent = indent;
        dirty = true;
        if (insert) {
            if (extended & 4) row->state = 0x1000;
            rows.insert(rows.begin()+i,row);
            ++revision;
            if (mark >= i) ++mark;
            if (hot >= i) ++hot;
            if ((mask & 8) && !change_state(h,i,bits,state_mask & ((extended & 4) ? ~0xf000u : ~0u)))
                return locate(i,row);
            if ((i=locate(i,row))<0) return failure;
            notify(h,-102,i,row->data);
            return locate(i,row);
        }
        if (fields) notify(h,-101,i,row->data,0,0,fields,sub);
        return 1;
    }

    bool erase(Host& h,int i,bool signal=true) {
        if (owner || !valid(i) || rows[i]->deleting) return false;
        auto row = rows[i];
        if (signal) {
            row->deleting = true;
            notify(h,-103,i,row->data);
            row->deleting = false;
            if (h.destroying || (i=locate(i,row))<0) return false;
        }
        rows.erase(rows.begin()+i);
        ++revision;
        for (auto ptr : {&mark,&hot}) {
            if (*ptr == i) *ptr = -1;
            else if (*ptr > i) --*ptr;
        }
        dirty = true;
        return true;
    }

    bool clear(Host& h) {
        if (clearing) return false;
        clearing = true;
        auto snapshot = rows;
        auto suppress = notify(h,-104,-1,0);
        if (!h.destroying) {
            if (owner) { virtual_count=0; virtual_focus=-1; selection.clear(); ++revision; }
            for (int j=int(snapshot.size())-1; j>=0 && !h.destroying; --j) {
                int i = locate(j,snapshot[j]);
                if (i>=0) erase(h,i,!suppress);
            }
            if (rows.empty() && rows.capacity() > 64) std::vector<Ref>().swap(rows);
            mark = hot = -1;
            dirty = true;
        }
        clearing = false;
        return !h.destroying;
    }

    bool count(int n) {
        if (n < 0 || n > limit) return false;
        if (!owner) return true; // allocation hint
        if (n != virtual_count) ++revision;
        if (n<virtual_count) select(n,virtual_count,false);
        if (virtual_focus>=n) virtual_focus=-1;
        virtual_count = n;
        if (mark>=n) mark = -1;
        if (hot>=n) hot = -1;
        dirty = true;
        return true;
    }

    bool sort(Host& h, Va compare, Va param, bool by_index) {
        if (!compare || owner || sorting) return false;
        sorting = true;
        struct Reset { bool& flag; ~Reset(){flag=false;} } reset{sorting};
        const auto generation = revision;
        const auto n = count();
        auto snapshot = rows;
        std::vector<int> order(n), temp(n);
        std::iota(order.begin(),order.end(),0);
        // A guest comparator need not implement a strict weak ordering. A
        // bounded merge still terminates, and never gives it host pointers.
        for (int width=1; width<n; width*=2) {
            for (int first=0; first<n; first+=2*width) {
                const int mid=std::min(first+width,n), end=std::min(mid+width,n);
                int a=first, b=mid;
                for (int j=first; j<end; ++j) {
                    bool left = b==end;
                    if (a<mid && b<end) {
                        auto x=order[a], y=order[b];
                        std::array<Va,3> args{by_index ? Va(x) : snapshot[x]->data,
                                             by_index ? Va(y) : snapshot[y]->data,param};
                        left = int(h.call.callback(compare,args))<=0;
                        if (h.destroying || revision!=generation) return false;
                    }
                    temp[j] = left ? order[a++] : order[b++];
                }
            }
            temp.swap(order);
        }
        for (int i=0; i<n; ++i) rows[i]=snapshot[order[i]];
        for (auto ptr : {&mark,&hot}) if (valid(*ptr)) *ptr=locate(*ptr,snapshot[*ptr]);
        ++revision;
        dirty = true;
        return true;
    }
};
} // namespace transmute::win64::lists
