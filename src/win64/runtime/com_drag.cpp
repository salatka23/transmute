#include "win64/runtime/com.hpp"
#include "win64/abi/call.hpp"
#include "win64/gui/gui.hpp"
#include "win64/runtime/clipboard.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {
using Word=std::uint32_t;
constexpr Word bad_pointer=0x80004003,no_memory=0x8007000e,invalid=0x80070057;
constexpr Word missing=0x80040100,duplicate=0x80040101,invalid_window=0x80040102;
constexpr Word drop=0x40100,cancel=0x40101,use_defaults=0x40102,wrong_thread=0x8001010e;
constexpr Word effect_bits=7,scroll=0x80000000;
struct Message {
    Va hwnd;
    Word id,pad;
    Va w,l;
    Word time;
    int x,y;
    Word reserved;
};
struct DropFiles {
    Word offset;
    int x,y,nonclient,wide;
};
static_assert(sizeof(Message)==48 && sizeof(DropFiles)==20);

template<class... Args> Va window(Gui& gui,Call& c,std::string_view name,Args... args) {
    const std::array<Va,sizeof...(Args)> values{Va(args)...};
    Call nested(c.memory,values);
    return gui.dispatch(name,nested).value_or(0);
}

template<class... Args> Word invoke(Call& c,Va self,unsigned slot,Args... args) {
    const auto table=c.memory.read<Va>(self);
    if (!table || table>UINT64_MAX-slot*8) return bad_pointer;
    const auto target=c.memory.read<Va>(table+slot*8);
    if (!target) return bad_pointer;
    return Word(c.callback(target,std::array<Va,1+sizeof...(Args)>{self,Va(args)...}));
}

template<class Run,class Cleanup> Word balanced(Run action,Cleanup cleanup) {
    Word status;
    try { status=action(); }
    catch (...) {
        cleanup();
        throw;
    }
    cleanup();
    return status;
}

// https://learn.microsoft.com/windows/win32/api/shlobj_core/ns-shlobj_core-dropfiles
// Read only the copied guest bytes. A file list is data, never permission to
// open a file. Validate the second trailing NUL before returning any result.
Word query_files(Call& c,const Clipboard::Bytes& bytes,const DropFiles& files,bool wide) {
    const auto index=Word(c.arg(1));
    const auto unit=files.wide ? 2u : 1u;
    std::size_t offset=files.offset,selected{},length{};
    if (offset<sizeof(DropFiles) || offset>bytes.size()) return 0;
    Word count{};
    for (;;) {
        const auto start=offset;
        while (offset+unit<=bytes.size() && (bytes[offset] || (unit==2 && bytes[offset+1]))) offset+=unit;
        if (offset+unit>bytes.size()) return 0;
        if (offset==start) break;
        if (count++==index) { selected=start; length=offset-start; }
        offset+=unit;
    }
    if (index==UINT32_MAX) return count;
    if (!length) return 0;
    const auto output=c.arg(2);
    const auto capacity=Word(c.arg(3));
    auto copy=[&](auto value) -> Word {
        if (!output) return Word(value.size());
        if (!capacity) return 0;
        if (value.size()>=capacity) value.resize(capacity-1);
        c.memory.write(output,value.c_str(),(value.size()+1)*sizeof(value[0]));
        return Word(value.size());
    };
    if (files.wide) {
        std::u16string value(length/2,0);
        std::memcpy(value.data(),bytes.data()+selected,length);
        return wide ? copy(std::move(value)) : copy(utf8(value));
    }
    std::string value(reinterpret_cast<const char*>(bytes.data()+selected),length);
    return wide ? copy(utf16(value)) : copy(std::move(value));
}
} // namespace

Va Com::drop_files(std::string_view name,Call& c) {
    try {
        const auto handle=c.arg(0);
        if (name=="DragAcceptFiles") {
            if (!drag_api_[2] || !window(gui_,c,"IsWindow",handle)) return 0;
            const auto flags=Word(window(gui_,c,"GetWindowLongPtrW",handle,-20));
            const auto changed=c.arg(1) ? flags|0x10 : flags&~Word(0x10);
            if (flags!=changed) c.callback(drag_api_[2],std::array<Va,3>{handle,Va(-20),changed});
            return 0;
        }
        if (name=="DragFinish") {
            const std::array args{handle};
            Call nested(c.memory,args);
            vm_.dispatch("GlobalFree",nested);
            return 0;
        }
        Clipboard::Bytes bytes;
        DropFiles files;
        if (!clipboard_ || !clipboard_->load_global(c.memory,handle,bytes) || bytes.size()<sizeof(files))
            return 0;
        std::memcpy(&files,bytes.data(),sizeof(files));
        if (name=="DragQueryPoint") {
            if (!c.arg(1)) return 0;
            c.memory.write(c.arg(1),std::array{files.x,files.y});
            return !files.nonclient;
        }
        return query_files(c,bytes,files,name.ends_with('W'));
    } catch (const MemoryFault&) { c.error(998); }
      catch (const FileError& e) { c.error(e.code); }
      catch (const std::bad_alloc&) { c.error(8); }
    return 0;
}

// https://learn.microsoft.com/windows/win32/api/ole2/nf-ole2-registerdragdrop
// A registration owns a single reference. Revoke removes it immediately
// from hit testing. Its final Release waits for AddRef or DragLeave/Drop
// already in progress, all of which may recursively call into OLE.
struct Com::Drag {
    Com& owner;
    Call& c;
    Va thread;
    using Target=std::shared_ptr<DropTarget>;
    Target current;
    bool entered{};
    Va data{},source{},output{},scratch{},point{};
    Word allowed{},chosen{},keys{};

    Drag(Com& com,Call& args,Va thread) : owner(com),c(args),thread(thread) {}
    ~Drag() { if (scratch) owner.vm_.release(scratch); }

    bool valid(Va hwnd) { return window(owner.gui_,c,"IsWindow",hwnd)!=0; }

    void unpin(const Target& target) {
        std::unique_lock lock(owner.mutex_);
        if (--target->users || !target->revoked) return;
        lock.unlock();
        invoke(c,target->object,2);
    }

    Word registration(bool add) {
        const auto hwnd=c.arg(0);
        const auto live=valid(hwnd);
        std::unique_lock lock(owner.mutex_);
        auto& table=owner.drops_;
        if (!add) {
            const auto it=table.find(hwnd);
            if (it==table.end()) return live ? missing : invalid_window;
            auto target=it->second;
            if (target->thread!=thread) return wrong_thread;
            table.erase(it);
            target->revoked=true;
            if (!target->users) {
                lock.unlock();
                invoke(c,target->object,2);
            }
            return live ? 0u : invalid_window;
        }
        if (!live) return invalid_window;
        const auto apt=owner.apartments_.find(thread);
        if (apt==owner.apartments_.end() || !apt->second.ole) return no_memory;
        const auto object=c.arg(1);
        if (!object) return invalid;
        auto target=std::make_shared<DropTarget>();
        target->object=object;
        target->hwnd=hwnd;
        target->thread=thread;
        target->users=1;
        if (!table.emplace(hwnd,target).second) return duplicate;
        lock.unlock();
        try {
            if (invoke(c,object,1)==bad_pointer) {
                lock.lock();
                if (!target->revoked) table.erase(hwnd);
                return bad_pointer;
            }
        } catch (...) {
            lock.lock();
            if (!target->revoked) table.erase(hwnd);
            throw;
        }
        const bool still_live=valid(hwnd);
        lock.lock();
        if (!still_live && !target->revoked) {
            target->revoked=true;
            table.erase(hwnd);
        }
        target->ready=true;
        lock.unlock();
        unpin(target);
        return still_live ? 0u : invalid_window;
    }

    Target hit() {
        auto hwnd=window(owner.gui_,c,"WindowFromPoint",point);
        for (unsigned depth=0;hwnd && depth<128;++depth) {
            {
                std::lock_guard lock(owner.mutex_);
                auto it=owner.drops_.find(hwnd);
                if (it!=owner.drops_.end() && it->second->ready && it->second->thread==thread) return it->second;
            }
            hwnd=window(owner.gui_,c,"GetParent",hwnd);
        }
        return {};
    }

    bool active() {
        if (!current || !valid(current->hwnd)) return false;
        std::lock_guard lock(owner.mutex_);
        return !current->revoked;
    }

    void leave() {
        auto last=std::move(current);
        if (!last) return;
        chosen=0;
        balanced([&]() -> Word {
            return std::exchange(entered,false) ? invoke(c,last->object,5) : 0u;
        },[&] { unpin(last); });
    }

    Word modifiers() {
        constexpr std::array<unsigned,6> vk{1,2,16,17,4,18};
        Word state{};
        for (unsigned i=0;i<vk.size();++i)
            if (window(owner.gui_,c,"GetKeyState",vk[i])&0x8000) state|=1u<<i;
        return state;
    }

    Word refresh() {
        if (hit()!=current) {
            leave();
            // The previous target may register a different object or move a
            // window from DragLeave. Never use a candidate across that call.
            auto next=hit();
            if (next) {
                std::lock_guard lock(owner.mutex_);
                if (!next->revoked) {
                    ++next->users;
                    current=std::move(next);
                }
            }
        }
        chosen=0;
        if (current) {
            c.memory.write(scratch+56,allowed);
            const auto code=entered ? invoke(c,current->object,4,keys,point,scratch+56)
                                    : invoke(c,current->object,3,data,keys,point,scratch+56);
            if (code) { leave(); }
            else {
                entered=true;
                if (!active()) leave();
                else chosen=c.memory.read<Word>(scratch+56)&(allowed|scroll);
            }
        }
        const auto hr=invoke(c,source,4,chosen);
        return hr==use_defaults ? 0u : hr;
    }

    Word perform_drop() {
        if (!active() || hit()!=current || !(chosen&effect_bits)) return cancel;
        // IDropTarget::Drop ends a successful DragEnter even if Drop itself
        // fails. Do not send DragLeave on this path.
        c.memory.write(scratch+56,allowed);
        entered=false;
        const auto result=invoke(c,current->object,6,data,keys,point,scratch+56);
        if (result) return result;
        const auto effect=c.memory.read<Word>(scratch+56)&allowed;
        c.memory.write(output,effect);
        return drop;
    }

    // https://learn.microsoft.com/windows/win32/api/ole2/nf-ole2-dodragdrop
    // Input stays inside this guest's queue. In unattended offscreen mode an
    // exhausted queue cancels the gesture without polling the host desktop.
    Word pump() {
        if (!window(owner.gui_,c,"GetCursorPos",scratch+48)) return cancel;
        point=c.memory.read<Va>(scratch+48);
        keys=modifiers();
        if (const auto hr=refresh()) return hr;
        for (unsigned step=0;step<4096;++step) {
            if (!c.callback(owner.drag_api_[0],std::array<Va,5>{scratch,0,0,0,1})) return cancel;
            const auto msg=c.memory.read<Message>(scratch);
            if (msg.id==0x12) {
                window(owner.gui_,c,"PostQuitMessage",msg.w);
                return cancel;
            }
            const auto previous=keys;
            const bool keyboard=msg.id==0x100 || msg.id==0x101 || msg.id==0x104 || msg.id==0x105;
            const bool mouse=msg.id>=0x200 && msg.id<=0x20d && msg.id!=0x20a;
            if (mouse) {
                const auto x=Word(std::int16_t(msg.l)),y=Word(std::int16_t(msg.l>>16));
                c.memory.write(scratch+48,Va(x)|(Va(y)<<32));
                if (!msg.hwnd || window(owner.gui_,c,"ClientToScreen",msg.hwnd,scratch+48))
                    point=c.memory.read<Va>(scratch+48);
                keys=Word(msg.w)&0x1f;
                keys|=modifiers()&0x20;
            } else if (keyboard) keys=modifiers();
            else {
                c.callback(owner.drag_api_[1],std::array{scratch});
                if (current && !active()) leave();
                continue;
            }

            if (keyboard || msg.id!=0x200 || previous!=keys) {
                const auto escape=(msg.id==0x100 || msg.id==0x104) && msg.w==27;
                const auto decision=invoke(c,source,3,escape,keys);
                if (decision==drop) return perform_drop();
                if (decision) return decision;
            }
            if (const auto hr=refresh()) return hr;
        }
        return cancel;
    }

    template<class Run> Word retained(Va object,Run action) {
        if (invoke(c,object,1)==bad_pointer) return bad_pointer;
        return balanced(action,[&] { invoke(c,object,2); });
    }

    Word run() {
        data=c.arg(0);
        source=c.arg(1);
        allowed=Word(c.arg(2))&effect_bits;
        output=c.arg(3);
        if (!output) return bad_pointer;
        // The output belongs to the caller until Drop succeeds. In
        // particular a canceled operation leaves its previous value alone.
        c.memory.check_write(output,sizeof(Word));
        if (!data || !source) return invalid;
        if (!owner.drag_api_[0] || !owner.drag_api_[1]) return 0x80004001;
        scratch=owner.vm_.allocate(64,true);
        if (!scratch) return no_memory;
        {
            std::lock_guard lock(owner.mutex_);
            auto it=owner.apartments_.find(thread);
            if (it==owner.apartments_.end() || !it->second.ole) return 0x800401f0;
            if (it->second.dragging) return 0x8000ffff;
            it->second.dragging=true;
        }
        return balanced([&] {
            return retained(data,[&] {
                return retained(source,[&] {
                    return balanced([&] { return pump(); },[&] { leave(); });
                });
            });
        },[&] {
            std::lock_guard lock(owner.mutex_);
            if (auto it=owner.apartments_.find(thread);it!=owner.apartments_.end())
                it->second.dragging=false;
        });
    }
};

Va Com::drag_call(std::string_view name,Call& c,Va thread) {
    try {
        Drag drag(*this,c,thread);
        return name=="DoDragDrop" ? drag.run() : drag.registration(name=="RegisterDragDrop");
    } catch (const MemoryFault&) { return bad_pointer; }
      catch (const std::bad_alloc&) { return no_memory; }
}

void Com::detach_drag(Call* cleanup,Va thread) {
    std::vector<Va> pending;
    {
        std::lock_guard lock(mutex_);
        std::erase_if(drops_,[&](const auto& pair) {
            const auto& target=pair.second;
            if (target->thread!=thread) return false;
            target->revoked=true;
            if (!target->users) pending.push_back(target->object);
            return true;
        });
    }
    if (cleanup) for (const auto object : pending) invoke(*cleanup,object,2);
}

} // namespace transmute::win64
