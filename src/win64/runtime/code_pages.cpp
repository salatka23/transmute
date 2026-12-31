#include "win64/runtime/code_pages.hpp"

#include "win64/runtime/core_foundation.hpp"
#include <algorithm>
#include <map>
#include <memory>
#include <mutex>

namespace transmute::win64 {
namespace {

constexpr char16_t none = 0xffff;

struct Known { unsigned id; std::string_view name; };
constexpr Known known[]{
    {37,"IBM EBCDIC, US and Canada"},{437,"OEM United States"},{737,"OEM Greek"},{775,"OEM Baltic"},
    {850,"OEM Latin 1"},{852,"OEM Latin 2"},{855,"OEM Cyrillic"},{857,"OEM Turkish"},{858,"OEM Latin 1 with euro"},
    {860,"OEM Portuguese"},{861,"OEM Icelandic"},{862,"OEM Hebrew"},{863,"OEM French Canadian"},{864,"OEM Arabic"},
    {865,"OEM Nordic"},{866,"OEM Russian"},{869,"OEM Modern Greek"},{874,"Thai"},{932,"Japanese, Shift JIS"},
    {936,"Simplified Chinese, GBK"},{949,"Korean"},{950,"Traditional Chinese, Big5"},
    {1250,"Central European"},{1251,"Cyrillic"},{1252,"Western European"},{1253,"Greek"},{1254,"Turkish"},
    {1255,"Hebrew"},{1256,"Arabic"},{1257,"Baltic"},{1258,"Vietnamese"},
    {10000,"Macintosh Roman"},{10006,"Macintosh Greek"},{10007,"Macintosh Cyrillic"},{10010,"Macintosh Romanian"},
    {10017,"Macintosh Ukrainian"},{10029,"Macintosh Latin 2"},{10079,"Macintosh Icelandic"},{10081,"Macintosh Turkish"},
    {10082,"Macintosh Croatian"},{20127,"US-ASCII"},{20866,"Russian, KOI8-R"},{21866,"Ukrainian, KOI8-U"},
    {28591,"ISO 8859-1 Latin 1"},{28592,"ISO 8859-2 Latin 2"},{28593,"ISO 8859-3 Latin 3"},{28594,"ISO 8859-4 Baltic"},
    {28595,"ISO 8859-5 Cyrillic"},{28596,"ISO 8859-6 Arabic"},{28597,"ISO 8859-7 Greek"},{28598,"ISO 8859-8 Hebrew"},
    {28599,"ISO 8859-9 Turkish"},{28603,"ISO 8859-13 Baltic"},{28605,"ISO 8859-15 Latin 9"},
    {50220,"Japanese, ISO 2022"},{50221,"Japanese, ISO 2022 with halfwidth kana"},{50222,"Japanese, ISO 2022 with shifts"},
    {50225,"Korean, ISO 2022"},{51932,"Japanese, EUC"},{51936,"Simplified Chinese, EUC"},{51949,"Korean, EUC"},
    {52936,"Simplified Chinese, HZ"},{54936,"GB 18030"},
};

struct Release { void operator()(CFStringRef s) const { if (s) CFRelease(s); } };
using String = std::unique_ptr<const __CFString,Release>;

String text_of(const UInt8* bytes, std::size_t size, CFStringEncoding encoding) {
    return String(CFStringCreateWithBytes(nullptr,bytes,CFIndex(size),encoding,false));
}
char16_t one(const UInt8* bytes, std::size_t size, CFStringEncoding encoding) {
    const auto text = text_of(bytes,size,encoding);
    return text && CFStringGetLength(text.get()) == 1 ? CFStringGetCharacterAtIndex(text.get(),0) : none;
}

} // namespace

bool TextPage::load() {
    const auto source = id == 858 ? 850u : id == 50220 || id == 50222 ? 50221u : id;
    encoding_ = CFStringConvertWindowsCodepageToEncoding(source);
    if (encoding_ == kCFStringEncodingInvalidId || !CFStringIsEncodingAvailable(encoding_)) return false;
    stream_ = id >= 50220 && id != 51932 && id != 51936 && id != 51949;
    if (stream_) { longest = id == 54936 ? 4 : 5; return true; }
    const bool doubles = (id > 900 && id < 1000) || id > 50000;
    for (unsigned i = 0; i < 256; ++i) {
        const UInt8 byte = UInt8(i);
        single_[i] = one(&byte,1,encoding_);
        // Windows keeps control codes that a page leaves open.
        if (single_[i] == none && (doubles ? i == 0x80 || (i == 0xa0 && id == 932) : i < 0xa0)) single_[i] = char16_t(i);
    }
    if (id == 858) single_[0xd5] = 0x20ac;
    if (id == 936) single_[0x80] = 0x20ac;
    if (id == 20127) for (unsigned i = 128; i < 256; ++i) single_[i] = char16_t(i & 127);
    back_.assign(65536,0);
    const auto note = [&](char16_t ch, std::uint16_t code) {
        if (!ch || ch == none) return;
        auto& slot = back_[ch];
        if (slot) { // several codes for one character: the system's converter knows the usual one
            const String text(CFStringCreateWithCharacters(nullptr,reinterpret_cast<const UniChar*>(&ch),1));
            UInt8 bytes[4]{};
            CFIndex used = 0;
            if (!text || CFStringGetBytes(text.get(),CFRangeMake(0,1),encoding_,0,false,bytes,4,&used) != 1
                || (used == 2 ? bytes[0] << 8 | bytes[1] : bytes[0]) != code) return;
        }
        slot = code;
    };
    for (unsigned i = 0; i < (id == 20127 ? 128u : 256u); ++i) note(single_[i],std::uint16_t(i));
    if (doubles) {
        longest = 2;
        if (id == 932 || id == 51932) unknown = 0x30fb;
        pairs_.assign(65536,none);
        for (unsigned first = 0x81; first < 0xff; ++first) {
            if (single_[first] != none) continue;
            for (unsigned second = 0x40; second < 0xff; ++second) {
                const UInt8 bytes[2]{UInt8(first),UInt8(second)};
                const auto ch = one(bytes,2,encoding_);
                if (ch == none) continue;
                leads_[first] = true;
                pairs_[first << 8 | second] = ch;
                note(ch,std::uint16_t(first << 8 | second));
            }
        }
    }
    if (id > 900 && id < 1000)
        for (unsigned i = 0x81; i < 0xff; ++i) leads_[i] = id != 932 || i < 0xa0 || (i >= 0xe0 && i < 0xfd);
    if (id == 932) // characters of the user's own
        for (unsigned i = 0, ch = 0xe000; i < 10; ++i)
            for (unsigned second = 0x40; second < 0xfd; ++second) {
                if (second == 0x7f) continue;
                const auto code = std::uint16_t((0xf0+i) << 8 | second);
                pairs_[code] = char16_t(ch);
                back_[ch++] = code;
            }
    // Similar characters: the base letter of an accented one, ASCII for its
    // wide form.
    fit_ = back_;
    const auto fit = [&](unsigned ch, char16_t base) { if (!fit_[ch] && back_[base]) fit_[ch] = back_[base]; };
    for (unsigned i = 0xa0; i < 0x250; ++i) {
        const UniChar ch = UniChar(i);
        CFMutableStringRef text = CFStringCreateMutable(nullptr,0);
        CFStringAppendCharacters(text,&ch,1);
        CFStringNormalize(text,kCFStringNormalizationFormD);
        const auto base = CFStringGetLength(text) > 1 ? CFStringGetCharacterAtIndex(text,0) : 0;
        CFRelease(text);
        if (base && base < 128) fit(i,base);
    }
    for (unsigned i = 0xff01; i < 0xff5f; ++i) fit(i,char16_t(i-0xfee0));
    if (longest == 1 && id != 20127) {
        constexpr std::pair<char16_t,char16_t> similar[]{{0x2010,'-'},{0x2011,'-'},{0x2013,'-'},{0x2014,'-'},{0x2018,'\''},
            {0x2019,'\''},{0x201c,'"'},{0x201d,'"'},{0x2032,'\''},{0x2212,'-'},{0x00a0,' '},{0x2026,'.'},{0x2022,'*'}};
        for (const auto [from,to] : similar) fit(from,to);
    }
    return true;
}

const TextPage* TextPage::find(unsigned id) {
    static std::mutex lock;
    static std::map<unsigned,std::unique_ptr<const TextPage>> pages;
    const auto it = std::ranges::find(known,id,&Known::id);
    if (it == std::end(known)) return nullptr;
    std::lock_guard hold(lock);
    if (const auto found = pages.find(id); found != pages.end()) return found->second.get();
    auto page = std::make_unique<TextPage>();
    page->id = id;
    page->name = it->name;
    if (!page->load()) page.reset();
    return (pages[id] = std::move(page)).get();
}

std::span<const unsigned> TextPage::all() {
    static const auto ids = [] {
        std::vector<unsigned> out;
        for (const auto& page : known) out.push_back(page.id);
        out.push_back(65000);
        out.push_back(65001);
        return out;
    }();
    return ids;
}

std::u16string TextPage::decode(std::string_view text, bool& exact) const {
    exact = true;
    std::u16string out;
    const auto bytes = reinterpret_cast<const UInt8*>(text.data());
    if (stream_) {
        // Bytes that spoil the whole text are replaced one at a time.
        for (std::size_t at = 0; at < text.size();) {
            auto size = text.size()-at;
            String part = text_of(bytes+at,size,encoding_);
            if (!part) {
                exact = false;
                size = 1;
                while (size < text.size()-at && size < 4096 && text_of(bytes+at,size,encoding_)) ++size;
                part = text_of(bytes+at,--size,encoding_);
            }
            if (!size || !part) { out += unknown; ++at; continue; }
            const auto length = CFStringGetLength(part.get());
            const auto old = out.size();
            out.resize(old+std::size_t(length));
            CFStringGetCharacters(part.get(),CFRangeMake(0,length),reinterpret_cast<UniChar*>(out.data()+old));
            at += size;
        }
        return out;
    }
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        auto ch = single_[bytes[i]];
        if (leads_[bytes[i]]) {
            // A lead byte without a second one stands for nothing alone.
            if (i+1 < text.size() && bytes[i+1]) {
                ch = pairs_[bytes[i] << 8 | bytes[i+1]];
                ++i;
            } else {
                exact = false;
                out += u'?';
                continue;
            }
        }
        if (ch == none) { exact = false; ch = unknown; }
        out += ch;
    }
    return out;
}

std::string TextPage::encode(std::u16string_view text, std::string_view replacement, bool best_fit, bool& exact) const {
    exact = true;
    std::string out;
    if (stream_) {
        const String all(CFStringCreateWithCharacters(nullptr,reinterpret_cast<const UniChar*>(text.data()),CFIndex(text.size())));
        CFIndex at = 0, used = 0;
        const auto length = CFIndex(text.size());
        out.resize(text.size()*8+16);
        std::size_t size = 0;
        while (all && at < length) {
            const auto n = CFStringGetBytes(all.get(),CFRangeMake(at,length-at),encoding_,0,false,
                reinterpret_cast<UInt8*>(out.data())+size,CFIndex(out.size()-size),&used);
            size += std::size_t(used);
            at += n;
            if (at < length) {
                exact = false;
                for (const auto c : replacement) if (size < out.size()) out[size++] = c;
                ++at;
            }
        }
        out.resize(size);
        return out;
    }
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto ch = text[i];
        const auto code = best_fit ? fit_[ch] : back_[ch];
        if (code > 255) out += char(code >> 8);
        if (code || !ch) { out += char(code); continue; }
        exact = false;
        out += replacement;
    }
    return out;
}

} // namespace transmute::win64
