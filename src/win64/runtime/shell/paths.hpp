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

// Parse only file: URLs. A non-local authority produces a UNC string, never
// a network lookup. Decode percent octets just once using the guest UTF-8 ACP.
inline std::optional<String> from_url(View url) {
    if (url.size()<=5 || fold_case(url.substr(0,5))!=u"file:") return std::nullopt;
    url.remove_prefix(5);
    auto bytes=utf8(url.substr(0,url.find_first_of(u"?#")));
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
        bytes[out++]=ch=='/' ? '\\' : ch;
    }
    bytes.resize(out);
    auto path=utf16(bytes);
    if (path.empty()) return std::nullopt;
    auto slashes=std::min(path.size(),path.find_first_not_of(u'\\'));
    path.erase(0,slashes);
    if (slashes==2) {
        const auto slash=path.find(u'\\');
        if (fold_case(View(path).substr(0,slash))==u"localhost") {
            if (slash==path.npos) return std::nullopt;
            path.erase(0,slash+1);
            slashes=1;
        }
    }
    if (path.size()>=2 && letter(path[0]) && path[1]==u'|') path[1]=u':';
    if (!drive(path) && slashes) {
        if (slashes==2 || slashes>=4) {
            if (path.empty()) return std::nullopt;
            path.insert(0,u"\\\\");
        } else path.insert(0,u"\\");
    }
    return path;
}

} // namespace transmute::win64::shell_paths
