#pragma once

#include "win64/runtime/files.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64::shell_paths {

using String = std::u16string;
using View = std::u16string_view;

inline bool letter(char16_t ch) {
    return (ch>=u'A' && ch<=u'Z') || (ch>=u'a' && ch<=u'z');
}

inline bool drive(View path) {
    return path.size()>=2 && letter(path[0]) && path[1]==u':';
}

inline std::size_t root_length(View path) {
    if (drive(path)) return path.size()>2 && path[2]==u'\\' ? 3 : 2;
    if (!path.starts_with(u"\\\\")) return path.starts_with(u'\\') ? 1 : 0;
    const auto server=path.find(u'\\',2);
    if (server==path.npos) return path.size();
    return std::min(path.size(),path.find(u'\\',server+1)); // protect the UNC share
}

// Lexical Windows paths only. Never pass guest strings to Darwin path APIs.
inline String canonical(View path) {
    const bool trailing=path.ends_with(u'\\');
    String root(path.substr(0,root_length(path)));
    path.remove_prefix(root.size());
    const bool drive_relative=drive(root) && root.size()==2;
    std::vector<View> parts;
    while (!path.empty()) {
        const auto sep=path.find(u'\\');
        const auto part=path.substr(0,sep);
        if (part==u"..") {
            if (!parts.empty()) parts.pop_back();
            else if (root.empty()) root=u"\\";
        } else if (!part.empty() && part!=u".") parts.push_back(part);
        if (sep==path.npos) break;
        path.remove_prefix(sep+1);
    }
    for (auto part : parts) {
        if (!root.empty() && !root.ends_with(u'\\') && !(drive_relative && root.size()==2))
            root+=u'\\';
        root+=part;
    }
    if (root.empty() || (drive(root) && root.size()==2) || (trailing && !root.ends_with(u'\\')))
        root+=u'\\';
    return root;
}

inline String combine(String base, View tail) {
    if (base.empty() || drive(tail) || tail.starts_with(u"\\\\")) return canonical(tail);
    if (tail.starts_with(u'\\')) {
        base.resize(root_length(base));
        if (base.ends_with(u'\\')) base.pop_back();
    } else if (!base.ends_with(u'\\') && !tail.empty()) base+=u'\\';
    return canonical(base.append(tail));
}

inline std::size_t file_name(View path) {
    const auto last=path.find_last_not_of(u"\\/:");
    if (last==path.npos) return 0;
    const auto at=path.find_last_of(u"\\/:",last);
    return at==path.npos ? 0 : at+1;
}

inline std::size_t extension(View path) {
    const auto at=path.find_last_of(u".\\/ ");
    return at==path.npos || path[at]!=u'.' ? path.size() : at;
}

// A star can consume more characters when the subsequent literal fails.
// Maintain one retry position instead of recursing for every possible split.
inline bool wildcard(View file,View spec) {
    if (spec==u"*.*") return true; // DOS includes extensionless names
    std::size_t i=0, j=0, retry=0, resume=spec.npos;
    while (i<file.size()) {
        if (j<spec.size() && spec[j]==u'*') {
            resume=++j;
            retry=i;
        } else if (j<spec.size() && (spec[j]==u'?' || spec[j]==file[i])) {
            ++i;
            ++j;
        } else if (resume!=spec.npos) {
            i=++retry;
            j=resume;
        } else return false;
    }
    while (j<spec.size() && spec[j]==u'*') ++j;
    return j==spec.size();
}

inline bool match(View file,View specs,unsigned flags) {
    constexpr unsigned multiple=1, keep_spaces=0x10000;
    const auto folded=fold_case(file);
    for (;;) {
        const auto end=(flags&multiple) ? specs.find(u';') : specs.npos;
        auto pattern=specs.substr(0,end);
        if (!(flags&keep_spaces)) {
            while (pattern.starts_with(u' ')) pattern.remove_prefix(1);
        }
        if (wildcard(folded,fold_case(pattern))) return true;
        if (end==specs.npos) return false;
        specs.remove_prefix(end+1);
    }
}

// The caller counts bytes for A and UTF-16 units for W. Avoid splitting
// a UTF-8 sequence or a surrogate pair at the left edge of an ellipsis.
template<class Char>
std::basic_string<Char> compact(const std::basic_string<Char>& src,std::size_t available) {
    using Text=std::basic_string<Char>;
    if (src.size()<=available) return src;
    if (available<=3) return Text(available,'.');
    auto prefix=[&](std::size_t start,std::size_t count) {
        if constexpr (sizeof(Char)==1) {
            while (count && (src[start+count]&0xc0)==0x80) --count;
        } else if (count && src[start+count-1]>=0xd800 && src[start+count-1]<=0xdbff) --count;
        return src.substr(start,count);
    };
    constexpr Char separators[]{'\\','/',0};
    const auto split=src.find_last_of(separators);
    const Text dots(3,'.');
    if (split==Text::npos || split+1==src.size()) return prefix(0,available-3)+dots;
    const auto suffix=src.size()-split;
    if (suffix<=available-3) return prefix(0,available-3-suffix)+dots+src.substr(split);
    // The full filename will not fit even when all directories are elided.
    Text result=dots+src[split];
    const auto rest=available-result.size();
    if (rest<=3) return result.append(rest,'.');
    return result+prefix(split+1,rest-3)+dots;
}

inline int hex(char ch) {
    if (ch>='0' && ch<='9') return ch-'0';
    if (ch>='a' && ch<='f') return ch-'a'+10;
    if (ch>='A' && ch<='F') return ch-'A'+10;
    return -1;
}

// Decode percent octets just once using the guest UTF-8 ACP. A NUL ends the
// attempt.
inline std::optional<String> unescaped(View text) {
    auto bytes=utf8(text);
    std::size_t out=0;
    for (std::size_t i=0;i<bytes.size();++i) {
        auto ch=bytes[i];
        if (ch=='%' && i+2<bytes.size()) {
            const int hi=hex(bytes[i+1]), lo=hex(bytes[i+2]);
            if (hi>=0 && lo>=0) {
                ch=static_cast<char>(hi*16+lo);
                if (!ch) return std::nullopt;
                i+=2;
            }
        }
        bytes[out++]=ch;
    }
    bytes.resize(out);
    return utf16(bytes);
}

// Parse only file: URLs. A non-local authority produces a UNC string, never
// a network lookup. The form follows from the number of literal slashes and
// from a drive behind them. Escaped slashes and drives are ordinary text, and
// an escaped slash stays a slash. The shapes that DOS paths were pasted into,
// "file://c:/..." and "file:////server/...", are not unescaped.
inline std::optional<String> from_url(View url) {
    if (url.size()<=5 || fold_case(url.substr(0,5))!=u"file:") return std::nullopt;
    url.remove_prefix(5);
    String body(url.substr(0,url.find_first_of(u"?#")));
    if (body.empty()) return std::nullopt;
    for (auto& ch : body) if (ch==u'/') ch=u'\\';
    auto is_drive=[](View text) { return text.size()>=2 && letter(text[0]) && (text[1]==u':' || text[1]==u'|'); };
    const auto slashes=std::min(body.size(),body.find_first_not_of(u'\\'));
    body.erase(0,slashes);
    if (body.empty() && slashes==2) return std::nullopt;
    auto on_drive=[&] { return body[1]=u':', body; };
    if (slashes==2 && is_drive(body)) return on_drive();
    if (slashes==4) return is_drive(body) ? on_drive() : u"\\\\"+body;
    if (slashes<4 && is_drive(body)) return unescaped(on_drive());
    if (slashes==2) {
        const auto end=body.find(u'\\');
        const bool local=fold_case(View(body).substr(0,end))==u"localhost";
        if (end==body.npos) return local ? std::nullopt : unescaped(u"\\\\"+body);
        const bool drive=is_drive(View(body).substr(end+1)) ;
        if (local) {
            body.erase(0,drive ? end+1 : end);
            return unescaped(drive ? on_drive() : body);
        }
        if (drive) body.erase(end,1);
        return unescaped(u"\\\\"+body);
    }
    return unescaped(String(slashes ? slashes>4 ? 2 : 1 : 0,u'\\')+body);
}

} // namespace transmute::win64::shell_paths
