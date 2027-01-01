#include "win64/runtime/clipboard.hpp"
#include "win64/abi/call.hpp"
#include "win64/gui/gui.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <exception>

namespace transmute::win64 {
namespace {
constexpr unsigned cant_open=0x800401d0,cant_set=0x800401d2,bad_data=0x800401d3;
constexpr unsigned unavailable=0x80040064,wrong_thread=0x8001010e,no_memory=0x8007000e;
constexpr Va data_limit=64u<<20;

// The system converts between CF_TEXT, CF_OEMTEXT and CF_UNICODETEXT, and
// adds CF_LOCALE to any of them. The process code page is UTF-8.
constexpr unsigned cf_text=1,cf_oem=7,cf_unicode=13,cf_locale=16;

struct Global {
    VirtualMemory& vm;
    Memory& memory;
    Va call(std::string_view op,Va a,Va b=0) const {
        const std::array args{a,b};
        Call nested(memory,args);
        return vm.dispatch(op,nested).value_or(0);
    }
    struct Access {
        const Global& global;
        Va handle,address;
        Access(const Global& global,Va handle) : global(global),handle(handle),address(global.call("GlobalLock",handle)) {}
        ~Access() { if (address && address!=handle) global.call("GlobalUnlock",handle); }
    };
    Va store_span(const void* data,std::size_t size,unsigned flags=2) const {
        if (!size || size>data_limit) return 0;
        const auto handle=call("GlobalAlloc",flags,size);
        if (!handle) return 0;
        try {
            Access locked(*this,handle);
            if (locked.address && call("GlobalSize",handle)>=size) {
                memory.write(locked.address,data,size);
                return handle;
            }
        } catch (...) {
            call("GlobalFree",handle);
            throw;
        }
        call("GlobalFree",handle);
        return 0;
    }
};
} // namespace

bool Clipboard::load_global(Memory& memory,Va handle,Bytes& bytes) {
    Global global{vm_,memory};
    Global::Access locked(global,handle);
    if (!locked.address) return false;
    const auto size=global.call("GlobalSize",handle);
    if (!size || size>data_limit) return false;
    if (bytes.capacity()>65536 && bytes.capacity()>size*4) Bytes{}.swap(bytes);
    bytes.resize(size);
    memory.read(locked.address,bytes.data(),bytes.size());
    return true;
}

bool Clipboard::write_global(Memory& memory,Va handle,const Bytes& bytes) {
    Global global{vm_,memory};
    Global::Access locked(global,handle);
    if (!locked.address || global.call("GlobalSize",handle)<bytes.size()) return false;
    memory.write(locked.address,bytes.data(),bytes.size());
    return true;
}

Va Clipboard::store_global(Memory& memory,const Bytes& bytes,unsigned flags) {
    if (bytes.empty() || bytes.size()>data_limit) return 0;
    Global global{vm_,memory};
    const auto handle=global.call("GlobalAlloc",flags,bytes.size());
    if (!handle) return 0;
    try {
        if (write_global(memory,handle,bytes)) return handle;
    } catch (...) {
        global.call("GlobalFree",handle);
        throw;
    }
    global.call("GlobalFree",handle);
    return 0;
}

void Clipboard::notify(Memory& memory) {
    auto post=[&](Va hwnd,Va message) {
        const std::array<Va,4> args{hwnd,message,0,0};
        Call send(memory,args);
        return gui_.dispatch("PostMessageW",send).value_or(0)!=0;
    };
    if (viewer_ && !post(viewer_,0x308)) viewer_=0;
    std::erase_if(listeners_,[&](auto hwnd) { return !post(hwnd,0x31d); });
}

Clipboard::Snapshot Clipboard::snapshot() {
    std::lock_guard lock(mutex_);
    Snapshot state;
    state.generation=generation_;
    state.open=thread_!=0;
    if (offer_) {
        state.object=offer_->object;
        state.owner=offer_->thread;
    }
    state.formats.reserve(contents_.size());
    for (const auto& entry : contents_) state.formats.push_back(entry.first);
    return state;
}

std::shared_ptr<Clipboard::Offer> Clipboard::retire() {
    auto old=std::move(offer_);
    if (!old) return {};
    old->retired=true;
    // The last in-flight renderer releases a removed source after returning
    // to the caller. A nested EmptyClipboard must not destroy its own stack.
    return old->busy.empty() ? old : nullptr;
}

unsigned Clipboard::publish(Call& c,Va thread,Va expected,std::shared_ptr<Offer> offer,std::vector<unsigned> formats) {
    std::vector<std::pair<unsigned,Va>> pending;
    pending.reserve(formats.size());
    for (auto id : formats) pending.emplace_back(id,0);
    std::unique_lock lock(mutex_);
    if (thread_) return cant_open;
    if (generation_!=expected) return cant_set;
    if (offer_ && offer_->thread!=thread) return wrong_thread;
    auto old=retire();
    contents_.swap(pending);
    converted_.clear();
    add_converted();
    offer_=std::move(offer);
    if (offer_) offer_->published=true;
    owner_=0;
    ++serial_;
    ++generation_;
    for (const auto& pair : pending) if (pair.second) vm_.release_global(pair.second);
    notify(c.memory);
    lock.unlock();
    if (old) old->release(c);
    return 0;
}

unsigned Clipboard::render(Call& c,Va thread,unsigned id,std::unique_lock<std::mutex>& lock) {
    auto find=[&] { return std::ranges::find(contents_,id,&std::pair<unsigned,Va>::first); };
    auto entry=find();
    if (entry==contents_.end()) return unavailable;
    if (entry->second) return 0;
    if (converted_.contains(id)) return convert(c,thread,id,lock);
    const auto offer=offer_;
    if (!offer || offer->thread!=thread) return wrong_thread;
    if (!offer->busy.insert(id).second) return bad_data;
    Bytes bytes;
    unsigned status{};
    std::exception_ptr failure;
    lock.unlock();
    try { status=offer->render(c,id,bytes); }
    catch (...) { failure=std::current_exception(); }
    lock.lock();
    offer->busy.erase(id);
    if (offer->retired && offer->busy.empty()) {
        lock.unlock();
        try { offer->release(c); }
        catch (...) { lock.lock(); throw; }
        lock.lock();
    }
    if (failure) std::rethrow_exception(failure);
    if (status) return status;
    // Never use an iterator or a handle obtained before a guest callback.
    if (offer_!=offer || (entry=find())==contents_.end() || entry->second) return bad_data;
    const auto handle=store_global(c.memory,bytes);
    if (!handle) return no_memory;
    if (!vm_.take_global(handle)) {
        Global{vm_,c.memory}.call("GlobalFree",handle);
        return cant_set;
    }
    entry->second=handle;
    ++serial_;
    return 0;
}

// Closing the clipboard adds the formats the system can make from the ones
// that were set. The data itself is made when it is first asked for.
void Clipboard::add_converted() {
    auto has=[&](unsigned id) { return std::ranges::find(contents_,id,&std::pair<unsigned,Va>::first)!=contents_.end(); };
    unsigned source{};
    for (const auto id : {cf_unicode,cf_text,cf_oem}) if (!source && has(id)) source=id;
    if (!source) return;
    for (const auto id : {cf_locale,cf_text,cf_oem,cf_unicode}) if (!has(id)) {
        contents_.emplace_back(id,0);
        converted_.emplace(id,source);
    }
}

void Clipboard::drop_converted() {
    std::erase_if(contents_,[&](const auto& entry) {
        if (!converted_.contains(entry.first)) return false;
        if (entry.second) vm_.release_global(entry.second);
        return true;
    });
    converted_.clear();
}

// Makes the data of a converted format. Reading it is not a change to the
// clipboard. Avoids intermediate copies of large text payloads.
unsigned Clipboard::convert(Call& c,Va thread,unsigned id,std::unique_lock<std::mutex>& lock) {
    const auto from=converted_.at(id);
    const auto generation=generation_;
    auto find=[&](unsigned format) { return std::ranges::find(contents_,format,&std::pair<unsigned,Va>::first); };
    Global global{vm_,c.memory};
    Va handle=0;
    if (id==cf_locale) {
        constexpr std::array<std::uint8_t,4> locale{0x09,0x04,0,0};
        handle=global.store_span(locale.data(),locale.size());
    } else {
        if (const auto status=render(c,thread,from,lock)) return status;
        if (generation!=generation_ || find(id)==contents_.end()) return bad_data;
        if (find(id)->second) return 0;
        const auto source_handle=find(from)->second;
        if (from==cf_unicode) {
            std::u16string wide;
            {
                Global::Access locked(global,source_handle);
                if (!locked.address) return bad_data;
                const auto size=global.call("GlobalSize",source_handle);
                if (!size || size>data_limit) return bad_data;
                wide.resize(size/2);
                if (!wide.empty()) c.memory.read(locked.address,wide.data(),wide.size()*2);
            }
            std::string narrow=utf8(wide);
            std::u16string{}.swap(wide);
            if (narrow.empty() || narrow.back()) narrow.push_back('\0');
            handle=global.store_span(narrow.data(),narrow.size());
        } else if (id==cf_unicode) {
            std::string narrow;
            {
                Global::Access locked(global,source_handle);
                if (!locked.address) return bad_data;
                const auto size=global.call("GlobalSize",source_handle);
                if (!size || size>data_limit) return bad_data;
                narrow.resize(size);
                c.memory.read(locked.address,narrow.data(),size);
            }
            if (narrow.empty() || narrow.back()) narrow.push_back('\0');
            const auto wide=utf16(narrow);
            std::string{}.swap(narrow);
            handle=global.store_span(wide.data(),wide.size()*2);
        } else {
            // CF_TEXT <-> CF_OEMTEXT share UTF-8 bytes; ensure NUL termination without extra copies.
            Bytes bytes;
            if (!load_global(c.memory,source_handle,bytes)) return bad_data;
            if (bytes.empty() || bytes.back()) bytes.push_back(0);
            handle=global.store_span(bytes.data(),bytes.size());
        }
    }
    if (!handle) return no_memory;
    if (!vm_.take_global(handle)) {
        global.call("GlobalFree",handle);
        return cant_set;
    }
    find(id)->second=handle;
    return 0;
}

unsigned Clipboard::read(Call& c,Va thread,Va generation,unsigned id,Bytes& bytes) {
    std::unique_lock lock(mutex_);
    if (generation!=generation_) return unavailable;
    if (thread_ && thread_!=thread) return cant_open;
    if (const auto status=render(c,thread,id,lock)) return status;
    const auto entry=std::ranges::find(contents_,id,&std::pair<unsigned,Va>::first);
    if (entry==contents_.end() || generation!=generation_) return unavailable;
    return load_global(c.memory,entry->second,bytes) ? 0u : bad_data;
}

unsigned Clipboard::flush(Call& c,Va thread) {
    std::unique_lock lock(mutex_);
    if (thread_) return cant_open;
    if (!offer_) return 0;
    if (offer_->thread!=thread) return wrong_thread;
    const auto offer=offer_;
    if (!offer->busy.empty()) return bad_data;
    const auto formats=contents_;
    for (const auto& entry : formats) {
        if (converted_.contains(entry.first)) continue;
        if (const auto hr=render(c,thread,entry.first,lock)) return hr;
        if (offer_!=offer) return bad_data;
    }
    auto old=retire();
    lock.unlock();
    if (old) old->release(c);
    return 0;
}

void Clipboard::detach(Call* cleanup,Va thread) {
    std::unique_lock lock(mutex_);
    if (!offer_ || offer_->thread!=thread) return;
    auto old=retire();
    const bool lost=std::erase_if(contents_,[&](const auto& entry) {
        return !entry.second && !converted_.contains(entry.first);
    });
    if (lost) {
        drop_converted();
        add_converted();
        ++generation_;
        ++serial_;
        if (cleanup) notify(cleanup->memory);
    }
    lock.unlock();
    if (cleanup && old) old->release(*cleanup);
}

bool Clipboard::supports(std::string_view name) {
    constexpr std::string_view api[]{
        "RegisterClipboardFormatA","RegisterClipboardFormatW","GetClipboardFormatNameA",
        "GetClipboardFormatNameW","OpenClipboard","GetOpenClipboardWindow","GetClipboardOwner",
        "CloseClipboard","EmptyClipboard","SetClipboardData","GetClipboardData","CountClipboardFormats",
        "EnumClipboardFormats","IsClipboardFormatAvailable","GetClipboardSequenceNumber",
        "GetPriorityClipboardFormat","GetUpdatedClipboardFormats",
        "AddClipboardFormatListener","RemoveClipboardFormatListener","GetClipboardViewer",
        "SetClipboardViewer","ChangeClipboardChain"
    };
    return std::find(std::begin(api),std::end(api),name) != std::end(api);
}

std::optional<Va> Clipboard::dispatch(std::string_view name, Call& c, Va thread) {
    if (!supports(name)) return std::nullopt;
    std::unique_lock lock(mutex_);
    auto fail = [&](unsigned error) -> Va { c.error(error); return 0; };
    auto window = [&](Va hwnd) {
        const std::array args{hwnd};
        Call lookup(c.memory,args);
        return gui_.dispatch("IsWindow",lookup).value_or(0) != 0;
    };
    auto post = [&](Va hwnd, Va message, Va w = 0, Va l = 0) {
        const std::array args{hwnd,message,w,l};
        Call send(c.memory,args);
        return gui_.dispatch("PostMessageW",send).value_or(0) != 0;
    };
    if (name.starts_with("RegisterClipboardFormat")) {
        if (!c.arg(0)) return fail(87);
        auto original = name.back() == 'A' ? utf16(c.narrow(c.arg(0))) : c.wide(c.arg(0));
        if (original.empty() || original.size() > 255) return fail(87);
        auto key = fold_case(original);
        if (auto found = names_.find(key); found != names_.end()) return found->second;
        if (formats_.size() == 0x4000) return fail(8);
        const auto format = 0xc000 + formats_.size();
        formats_.push_back(std::move(original));
        names_.emplace(std::move(key),format);
        return format;
    }
    if (name.starts_with("GetClipboardFormatName")) {
        const auto idx = static_cast<unsigned>(c.arg(0)) - 0xc000u;
        const auto capacity = static_cast<int>(c.arg(2));
        if (idx >= formats_.size() || capacity < 1 || !c.arg(1)) return fail(87);
        auto copy = [&](auto text) {
            if (text.size() >= static_cast<unsigned>(capacity)) text.resize(capacity-1);
            c.memory.write(c.arg(1),text.c_str(),(text.size()+1)*sizeof(text[0]));
            return text.size();
        };
        return name.back() == 'A' ? copy(utf8(formats_[idx])) : copy(formats_[idx]);
    }
    if (name == "GetClipboardSequenceNumber") return serial_;
    if (name == "GetOpenClipboardWindow") return window_;
    if (name == "GetClipboardOwner") return owner_;
    if (name == "GetClipboardViewer") return viewer_;
    if (name == "CountClipboardFormats") return contents_.size();
    if (name == "SetClipboardViewer" || name == "AddClipboardFormatListener") {
        const auto hwnd = c.arg(0);
        if (!window(hwnd)) return fail(1400);
        if (name == "SetClipboardViewer") {
            if (hwnd == viewer_) return fail(87);
            auto old = viewer_;
            viewer_ = hwnd;
            post(hwnd,0x308); // WM_DRAWCLIPBOARD
            return old;
        }
        return listeners_.insert(hwnd).second ? 1 : fail(87);
    }
    if (name == "ChangeClipboardChain") {
        if (c.arg(0) == viewer_) viewer_ = c.arg(1);
        else if (viewer_) post(viewer_,0x30d,c.arg(0),c.arg(1));
        return 1;
    }
    if (name == "RemoveClipboardFormatListener")
        return listeners_.erase(c.arg(0)) ? 1 : fail(87);
    if (name == "OpenClipboard") {
        if (thread_ && (thread_ != thread || window_ != c.arg(0))) return fail(5);
        if (c.arg(0) && !window(c.arg(0))) return fail(1400);
        thread_ = thread;
        window_ = c.arg(0);
        return 1;
    }
    auto lookup = [&](unsigned id) {
        return std::find_if(contents_.begin(),contents_.end(),[&](auto item) { return item.first == id; });
    };
    if (name == "IsClipboardFormatAvailable") return lookup(c.arg(0)) != contents_.end();
    if (name == "GetPriorityClipboardFormat") { // the first of a list that is available
        if (contents_.empty()) return 0;
        for (int i = 0; i < int(c.arg(1)); ++i) {
            const auto format = c.memory.read<unsigned>(c.arg(0) + 4 * i);
            if (lookup(format) != contents_.end()) return format;
        }
        return unsigned(-1);
    }
    if (name == "GetUpdatedClipboardFormats") { // (formats, capacity, count*)
        if (!c.arg(2)) return fail(998);
        const auto count = unsigned(contents_.size());
        c.memory.write(c.arg(2),count);
        if (count > unsigned(c.arg(1))) return fail(122);
        if (count && !c.arg(0)) return fail(998);
        for (auto at = c.arg(0); auto item : contents_) {
            c.memory.write(at,unsigned(item.first));
            at += 4;
        }
        return 1;
    }
    if (thread_ != thread) return fail(1418);
    if (name == "CloseClipboard") {
        window_ = thread_ = 0;
        if (dirty_) {
            dirty_ = false;
            add_converted();
            notify(c.memory);
        }
        return 1;
    }
    if (name == "EmptyClipboard") {
        if (offer_ && offer_->thread!=thread) return fail(5);
        auto old=retire();
        for (auto item : contents_) if (item.second) vm_.release_global(item.second);
        contents_.clear();
        if (contents_.capacity() > 64) contents_.shrink_to_fit();
        converted_.clear();
        owner_ = window_;
        dirty_ = true;
        ++serial_;
        ++generation_;
        lock.unlock();
        if (old) old->release(c);
        return 1;
    }
    const auto id = static_cast<unsigned>(c.arg(0));
    auto it = lookup(id);
    if (name == "GetClipboardData") {
        if (it==contents_.end()) return fail(1168);
        if (!it->second && render(c,thread,id,lock)) return 0;
        it=lookup(id);
        return thread_==thread && it!=contents_.end() ? it->second : 0;
    }
    if (name == "EnumClipboardFormats") {
        c.error(0);
        if (!id) it = contents_.begin();
        else if (it != contents_.end()) ++it;
        return it == contents_.end() ? 0 : it->first;
    }
    // Only immediately rendered, movable global memory formats are supported.
    const auto handle = c.arg(1);
    if (!window_ || owner_ != window_) return fail(1418);
    if (!id || id > 0xffff || !handle || !vm_.take_global(handle)) return fail(87);
    drop_converted();
    it = lookup(id);
    if (it != contents_.end()) {
        vm_.release_global(it->second);
        it->second = handle;
    } else contents_.emplace_back(id,handle);
    dirty_ = true;
    ++serial_;
    ++generation_;
    return handle;
}

} // namespace transmute::win64
