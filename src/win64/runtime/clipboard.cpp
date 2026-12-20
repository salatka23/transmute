#include "win64/runtime/clipboard.hpp"
#include "win64/abi/call.hpp"
#include "win64/gui/gui.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>

namespace transmute::win64 {

bool Clipboard::supports(std::string_view name) {
    constexpr std::string_view api[]{
        "RegisterClipboardFormatA","RegisterClipboardFormatW","GetClipboardFormatNameA",
        "GetClipboardFormatNameW","OpenClipboard","GetOpenClipboardWindow","GetClipboardOwner",
        "CloseClipboard","EmptyClipboard","SetClipboardData","GetClipboardData","CountClipboardFormats",
        "EnumClipboardFormats","IsClipboardFormatAvailable","GetClipboardSequenceNumber",
        "AddClipboardFormatListener","RemoveClipboardFormatListener","GetClipboardViewer",
        "SetClipboardViewer","ChangeClipboardChain"
    };
    return std::find(std::begin(api),std::end(api),name) != std::end(api);
}

std::optional<Va> Clipboard::dispatch(std::string_view name, Call& c, Va thread) {
    if (!supports(name)) return std::nullopt;
    std::lock_guard lock(mutex_);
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
    if (thread_ != thread) return fail(1418);
    if (name == "CloseClipboard") {
        window_ = thread_ = 0;
        if (dirty_) {
            dirty_ = false;
            if (viewer_ && !post(viewer_,0x308)) viewer_ = 0;
            std::erase_if(listeners_,[&](auto hwnd) { return !post(hwnd,0x31d); });
        }
        return 1;
    }
    if (name == "EmptyClipboard") {
        for (auto item : contents_) vm_.release_global(item.second);
        contents_.clear();
        owner_ = window_;
        dirty_ = true;
        ++serial_;
        return 1;
    }
    const auto id = static_cast<unsigned>(c.arg(0));
    auto it = lookup(id);
    if (name == "GetClipboardData") return it == contents_.end() ? 0 : it->second;
    if (name == "EnumClipboardFormats") {
        if (!id) it = contents_.begin();
        else if (it == contents_.end()) return fail(87);
        else ++it;
        c.error(0);
        return it == contents_.end() ? 0 : it->first;
    }
    // Only immediately rendered, movable global memory formats are supported.
    const auto handle = c.arg(1);
    if (!window_ || owner_ != window_) return fail(1418);
    if (!id || id > 0xffff || !handle || !vm_.take_global(handle)) return fail(87);
    if (it != contents_.end()) {
        vm_.release_global(it->second);
        it->second = handle;
    } else contents_.emplace_back(id,handle);
    dirty_ = true;
    ++serial_;
    return handle;
}

} // namespace transmute::win64
