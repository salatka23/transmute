#pragma once

#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace transmute::win64 {

// Default input context of the sole guest GUI thread. Window associations,
// composition data and geometry stay private to the offscreen guest. There
// is no host input-source switch, candidate UI or external IME engine.
class InputMethod {
    using Word = std::uint32_t;
    struct Position { Word style; int x,y,left,top,right,bottom; };
    struct Candidate { Word index; Position form; };
    using Font = std::array<std::uint8_t,92>;
    static_assert(sizeof(Position)==28 && sizeof(Candidate)==32);

    Va context_{}, composing_{};
    std::map<Va,unsigned> references_;
    std::map<Va,Va> associations_; // windows not on the default context: 0 disables input
    std::array<std::optional<Candidate>,4> candidates_;
    Position position_{};
    Font font_{};
    std::u16string pending_, reading_, result_, result_reading_;
    Va revision_{};

    void reset() {
        pending_.clear();
        reading_.clear();
        result_.clear();
        result_reading_.clear();
        composing_ = 0;
        ++revision_;
    }

    Va query(Call& c) const {
        constexpr Word no_data = 0xffffffff, bad_request = 0xfffffffe;
        const std::u16string* data;
        switch (Word(c.arg(1))) {
        case 0x001: data=&reading_; break;
        case 0x008: data=&pending_; break;
        case 0x080: return composing_ ? pending_.size() : no_data;
        case 0x100: return composing_ ? 0 : no_data;
        case 0x200: data=&result_reading_; break;
        case 0x800: data=&result_; break;
        default: return no_data;
        }
        if (data->empty()) return no_data;
        const auto capacity = Word(c.arg(3)), bytes = Word(data->size()*2);
        if (!capacity) return bytes;
        if (!c.arg(2)) return bad_request;
        const auto copied = std::min(capacity & ~1u,bytes);
        c.memory.write(c.arg(2),data->data(),copied);
        return copied;
    }

public:
    static bool supports(std::string_view name) {
        constexpr std::string_view names[]{
            "ImmGetContext","ImmReleaseContext","ImmGetCompositionStringW","ImmSetCompositionStringW",
            "ImmGetCompositionWindow","ImmSetCompositionWindow","ImmGetCandidateWindow","ImmSetCandidateWindow",
            "ImmGetCompositionFontW","ImmSetCompositionFontW","ImmNotifyIME",
            "ImmGetCompositionFontA","ImmSetCompositionFontA","ImmAssociateContext","ImmAssociateContextEx",
            "ImmGetDefaultIMEWnd","ImmGetOpenStatus","ImmGetVirtualKey","ImmEscapeW","ImmEscapeA",
            "ImmDisableIME","ImmGetProperty"
        };
        return std::ranges::find(names,name)!=std::end(names);
    }

    Va acquire(Va window, auto allocate) {
        if (auto it = associations_.find(window); it != associations_.end() && !it->second) return 0;
        if (!context_) context_ = allocate();
        ++references_[window];
        return context_;
    }

    // ImmAssociateContext: the previous context, with 0 for none.
    Va associate(Va window, Va context, auto allocate) {
        if (!context_) context_ = allocate();
        const auto it = associations_.find(window);
        const Va previous = it == associations_.end() ? context_ : it->second;
        if (context && context != context_) return previous; // only the default context exists
        if (context) associations_.erase(window);
        else associations_[window] = 0;
        return previous;
    }

    // ImmAssociateContextEx for one window: IACE_DEFAULT restores the
    // default context, IACE_IGNORENOCONTEXT leaves disabled windows alone.
    bool associate_ex(Va window, Va context, Word flags, auto allocate) {
        if (!context_) context_ = allocate();
        if (flags & 0x10) { associations_.erase(window); return true; }
        if (context && context != context_) return false;
        if (flags & 0x20) {
            auto it = associations_.find(window);
            if (it != associations_.end() && !it->second) return true;
        }
        if (context) associations_.erase(window);
        else associations_[window] = 0;
        return true;
    }

    void remove(Va window) {
        associations_.erase(window);
        references_.erase(window);
        if (composing_ == window) reset();
    }

    Va dispatch(std::string_view name, Call& c, Va focus, auto send) {
        // No IME engine runs: it is never open, never converts a key, has
        // no UI window and answers no driver escapes.
        if (name=="ImmGetDefaultIMEWnd" || name=="ImmGetVirtualKey" || name.starts_with("ImmEscape")) return 0;
        if (name=="ImmGetOpenStatus") return 0;
        // ImmGetProperty(layout, index): no layout has an IME, so none has
        // conversion modes, sentence modes or composition capabilities.
        if (name=="ImmGetProperty") return 0;
        // ImmDisableIME(thread): with no IME engine there is nothing to
        // disable for any thread, 0 (current) or -1 (process).
        if (name=="ImmDisableIME") return 1;
        if (name=="ImmSetCompositionFontA" || name=="ImmGetCompositionFontA") {
            if (!context_ || c.arg(0)!=context_ || !c.arg(1)) return 0;
            // LOGFONTA shares the first 28 bytes; the face is 32 ANSI characters.
            if (name=="ImmGetCompositionFontA") {
                std::array<std::uint8_t,60> narrow{};
                std::copy_n(font_.begin(),28,narrow.begin());
                for (int i=0;i<31;++i) {
                    const auto ch=std::uint16_t(font_[28+2*i] | (font_[29+2*i]<<8));
                    if (!ch) break;
                    narrow[std::size_t(28+i)]=ch<0x80 ? std::uint8_t(ch) : '?';
                }
                c.memory.write(c.arg(1),narrow);
                return 1;
            }
            const auto narrow=c.memory.read<std::array<std::uint8_t,60>>(c.arg(1));
            Font wide{};
            std::copy_n(narrow.begin(),28,wide.begin());
            for (int i=0;i<31 && narrow[std::size_t(28+i)];++i) {
                const auto ch=narrow[std::size_t(28+i)];
                wide[std::size_t(28+2*i)]=ch<0x80 ? ch : '?';
            }
            font_=wide;
            return 1;
        }
        if (name=="ImmReleaseContext") {
            auto it=references_.find(c.arg(0));
            if (it==references_.end() || c.arg(1)!=context_) return 0;
            if (!--it->second) references_.erase(it);
            return 1;
        }
        const bool reading = name=="ImmGetCompositionStringW";
        if (!context_ || c.arg(0)!=context_ || references_.empty()) return reading ? 0xfffffffeu : 0;
        if (reading) return query(c);
        if (name=="ImmNotifyIME") {
            constexpr Word composition=0x15, complete=1, cancel=4;
            if (Word(c.arg(1))!=composition) return 0;
            const auto operation=Word(c.arg(2));
            if (operation!=complete && operation!=cancel) return 0;
            const auto window = composing_;
            if (!window) return 1;
            const auto revision=++revision_;
            composing_=0;
            if (operation==complete) {
                result_=std::exchange(pending_,{});
                result_reading_=std::exchange(reading_,{});
                send(window,0x10f,0x800 | (result_reading_.empty() ? 0 : 0x200));
            }
            if (revision==revision_) {
                reset();
                send(window,0x10e,0);
            }
            return 1;
        }
        if (name=="ImmSetCompositionStringW") {
            if (Word(c.arg(1))!=9) return 0; // SCS_SETSTR
            const auto bytes=Word(c.arg(3)), read_bytes=Word(c.arg(5));
            if ((bytes|read_bytes)&1 || bytes>65536 || read_bytes>65536 ||
                (bytes && !c.arg(2)) || (read_bytes && !c.arg(4))) return 0;
            std::u16string next(bytes/2,0), pronunciation(read_bytes/2,0);
            if (bytes) c.memory.read(c.arg(2),next.data(),bytes);
            if (read_bytes) c.memory.read(c.arg(4),pronunciation.data(),read_bytes);
            const bool start=!composing_;
            if (start) composing_=focus ? focus : references_.begin()->first;
            const auto revision=++revision_;
            if (c.arg(2)) pending_=std::move(next);
            if (c.arg(4)) reading_=std::move(pronunciation);
            if (start) send(composing_,0x10d,0);
            if (revision==revision_) send(composing_,0x10f,8 | (reading_.empty() ? 0 : 1));
            return 1;
        }
        const auto ptr=c.arg(1);
        if (name=="ImmGetCandidateWindow") {
            const auto index=Word(ptr);
            if (!c.arg(2) || index>=candidates_.size() || !candidates_[index]) return 0;
            c.memory.write(c.arg(2),*candidates_[index]);
        } else if (!ptr) return 0;
        else if (name=="ImmSetCandidateWindow") {
            const auto item=c.memory.read<Candidate>(ptr);
            if (item.index>=candidates_.size()) return 0;
            candidates_[item.index]=item;
        } else if (name=="ImmGetCompositionFontW") c.memory.write(ptr,font_);
        else if (name=="ImmSetCompositionFontW") font_=c.memory.read<Font>(ptr);
        else if (name=="ImmGetCompositionWindow") c.memory.write(ptr,position_);
        else if (name=="ImmSetCompositionWindow") position_=c.memory.read<Position>(ptr);
        else return 0;
        return 1;
    }
};

} // namespace transmute::win64
