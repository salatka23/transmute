#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/message_acp.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64::picker {

using Word = std::uint32_t;
using Short = std::uint16_t;
using Text = std::u16string;
using View = std::u16string_view;

// Public OPENFILENAMEA/W wire layout. Version 4.00 ends before pvReserved.
struct Header {
    Word size{}, pad{};
    Va owner{}, instance{}, filter{}, custom{};
    Word max_custom{}, index{};
    Va file{};
    Word max_file{}, pad2{};
    Va title{};
    Word max_title{}, pad3{};
    Va directory{}, caption{};
    Word flags{};
    Short offset{}, extension{};
    Va def_ext{}, data{}, hook{}, templ{}, reserved{};
    Word extra{}, flags_ex{};
};
static_assert(sizeof(Header)==152 && offsetof(Header,reserved)==136 &&
              offsetof(Header,flags)==96 && offsetof(Header,offset)==100);

struct Failure {
    Word common; // CommDlgExtendedError
    Word system{87};
};
inline constexpr Word init=2, unavailable=0xffff, invalid_name=0x3002, too_small=0x3003;
inline constexpr Word no_change=8, multi=0x200, different=0x400, path_exists=0x800,
                      file_exists=0x1000, create_prompt=0x2000, no_readonly=0x8000, explorer=0x80000;

enum class Confirm { None, Replace, Create };
struct Selection {
    Text directory, output, title;
    std::size_t offset{}, extension{};
    Word flags{};
    Confirm confirm{};
};

// The script is equivalent to an edit control's contents. Quoted names
// allow several files, including names with spaces. Never split an
// unquoted path on whitespace or silently drop a malformed trailing item.
inline std::vector<Text> names(View line) {
    std::vector<Text> items;
    if (line.empty() || line.size()>32767) throw Failure{invalid_name,123};
    if (line.front()!=u'"') return {Text(line)};
    while (!line.empty()) {
        if (line.front()!=u'"') throw Failure{invalid_name,123};
        line.remove_prefix(1);
        auto end=line.find(u'"');
        if (end==line.npos || end==0 || items.size()>=1024) throw Failure{invalid_name,123};
        items.emplace_back(line.substr(0,end));
        line.remove_prefix(end+1);
        if (!line.empty() && line.front()!=u' ') throw Failure{invalid_name,123};
        while (line.starts_with(u' ')) line.remove_prefix(1);
    }
    return items;
}

struct Request {
    Header info;
    Va address;
    bool wide, save;
    Text initial, caption, suggested, default_ext, label, pattern;

    Request(Call& c, std::string_view api)
        : address(c.arg(0)), wide(api.ends_with('W')), save(api.starts_with("GetSave")) {
        if (!address) throw Failure{init};
        const auto size=c.memory.read<Word>(address);
        if (size!=sizeof(Header) && size!=offsetof(Header,reserved)) throw Failure{1};
        c.memory.read(address,&info,size);
        if (!info.file || !info.max_file) throw Failure{init};
        if (info.flags&0x20) throw Failure{info.hook ? init : 11u, info.hook ? 50u : 87u};
        if (info.flags&0xc0) {
            if (!info.instance) throw Failure{4};
            if ((info.flags&0x40) && !info.templ) throw Failure{3};
            throw Failure{init,50};
        }

        // Scan only within the caller's declared capacity. Reading a
        // string in a larger fixed-size batch can fault beyond its NUL.
        auto read=[&](Va base, std::size_t capacity, std::size_t& pos, Word code) {
            Text text;
            std::string bytes;
            while (pos<capacity && pos<32768) {
                Word unit=wide ? c.memory.read<Short>(base+2*pos) : c.memory.read<std::uint8_t>(base+pos);
                ++pos;
                if (!unit) {
                    if (!wide) return acp::decode(bytes);
                    (void)utf8(text); // Validate paired UTF-16 surrogates.
                    return text;
                }
                if (wide) text.push_back(char16_t(unit));
                else bytes.push_back(char(unit));
            }
            throw Failure{code};
        };
        auto field=[&](Va base, Word cap=32768, Word code=init) {
            std::size_t pos{};
            return base ? read(base,cap,pos,code) : Text{};
        };
        suggested=field(info.file,info.max_file,invalid_name);
        initial=field(info.directory);
        caption=field(info.caption);
        default_ext=field(info.def_ext);
        if (default_ext.find_first_of(u".\\/:")!=Text::npos) throw Failure{invalid_name,123};
        if (default_ext.size()>3) {
            default_ext.resize(3);
            if (default_ext.back()>=0xd800 && default_ext.back()<=0xdbff) default_ext.pop_back();
        }
        if (info.custom) {
            std::size_t pos{};
            label=read(info.custom,info.max_custom,pos,init);
            pattern=read(info.custom,info.max_custom,pos,init);
        }
        if (info.filter) {
            std::size_t pos{};
            Word count{};
            Text first;
            while (!read(info.filter,32768,pos,init).empty()) {
                auto value=read(info.filter,32768,pos,init);
                if (value.empty()) throw Failure{init};
                if (++count==1) first=value;
                if (info.index==count) pattern=std::move(value);
            }
            if (count && ((!info.index && !info.custom) || info.index>count)) {
                pattern=std::move(first);
                info.index=1;
            }
        }
    }

    std::size_t units(View value) const { return wide ? value.size() : utf8(value).size(); }

    // Only the process's Files object resolves or inspects a path. Missing
    // names are distinct from rejected links and other access failures.
    Selection select(Files& files, View line) const {
        Selection result;
        result.flags=info.flags & ~different;
        auto list=names(line);
        const bool multiple=list.size()>1;
        if (multiple && (save || !(info.flags&multi))) throw Failure{invalid_name,123};
        // An absolute selection supersedes both the suggested path and
        // lpstrInitialDir, which may have gone stale since the last call.
        Text prefix;
        const bool modern=info.flags&explorer;
        for (auto& item : list) {
            if (item.empty() || item.back()==u'\\' || item.back()==u'/') throw Failure{invalid_name,123};
            const auto leaf=item.substr(item.find_last_of(u"\\/")+1);
            if (leaf==u"." || leaf==u"..") throw Failure{invalid_name,123};
            if (leaf.find(u'.')==Text::npos && !default_ext.empty()) item+=u"."+default_ext;
            const bool rooted=item.starts_with(u'\\') || item.starts_with(u'/') ||
                              (item.size()>1 && item[1]==u':');
            if (!rooted && prefix.empty()) {
                auto pos=suggested.find_last_of(u"\\/");
                if (pos!=Text::npos) prefix=files.absolute(suggested.substr(0,pos+1));
                else prefix=initial.empty() ? files.current_directory() : files.absolute(initial);
            }
            auto path=files.absolute(rooted ? item : prefix+u"\\"+item);
            if (path.size()<=3) throw Failure{invalid_name,123};
            const auto start=path.rfind(u'\\')+1;
            const auto directory=path.substr(0,start==3 ? 3 : start-1);
            if (result.directory.empty()) result.directory=directory;
            else if (fold_case(directory)!=fold_case(result.directory)) throw Failure{invalid_name,123};

            try {
                auto meta=files.info(path);
                if (meta.attributes&16) throw Failure{invalid_name,267};
                if ((info.flags&no_readonly) && (meta.attributes&1)) throw Failure{invalid_name,5};
                // An unattended guest never approves an overwrite implicitly.
                if (save) result.confirm=Confirm::Replace;
            } catch (const FileError& error) {
                if (error.code!=2 && error.code!=3) throw;
                if ((error.code==3 && (info.flags&(path_exists|file_exists|create_prompt))) ||
                    (!save && (info.flags&file_exists) && !(info.flags&create_prompt)))
                    throw Failure{invalid_name,error.code};
                if (!save && (info.flags&create_prompt)) {
                    if (result.confirm==Confirm::Create) throw Failure{invalid_name,123};
                    result.confirm=Confirm::Create;
                }
            }

            // Files::absolute strips a terminal dot for the actual lookup.
            // Keep the explicit empty extension and its offset for the API.
            if (item.back()==u'.') path+=u'.';
            const auto name=path.substr(start);
            if (!multiple) {
                result.output=path;
                result.title=name;
                result.offset=units(View(path).substr(0,start));
                const auto dot=name.rfind(u'.');
                if (dot!=Text::npos) {
                    result.extension=units(View(path).substr(0,start+dot+1));
                    if (info.def_ext && fold_case(name.substr(dot+1))!=fold_case(default_ext))
                        result.flags|=different;
                }
            } else {
                if (!modern && path.find(u' ')!=Text::npos) throw Failure{init,50}; // No 8.3 alias
                if (result.output.empty()) {
                    result.output=directory;
                    result.offset=units(directory)+1;
                }
                result.output+=modern ? u'\0' : u' ';
                result.output+=name;
                if (result.output.size()>65534) throw Failure{too_small,122};
            }
        }
        if (multiple && modern) result.output+=u'\0';
        return result;
    }

    void publish(Memory& memory, Files& files, const Selection& result) const {
        auto encode=[&](const Text& text) {
            if (wide) return std::string(reinterpret_cast<const char*>(text.c_str()),2*(text.size()+1));
            auto bytes=utf8(text);
            bytes.push_back(0);
            return bytes;
        };
        auto file=encode(result.output);
        const auto width=wide ? 2u : 1u;
        const auto count=file.size()/width;
        if (count>info.max_file) {
            if (count<=65535 && info.max_file>=2/width) memory.write(info.file,Short(count));
            throw Failure{too_small,122};
        }
        if (result.offset>65535 || result.extension>65535) throw Failure{too_small,122};
        auto title=info.title ? encode(result.title) : std::string{};
        auto custom=info.custom ? encode(label+u'\0'+pattern) : std::string{};
        if (title.size()/width>info.max_title || custom.size()/width>info.max_custom)
            throw Failure{too_small,122};
        // Check every output before changing any, including discontiguous
        // fields of 4.00 records at the end of a guest page.
        const auto filter=address+offsetof(Header,index), flags=address+offsetof(Header,flags);
        memory.check_write(info.file,file.size());
        if (info.title) memory.check_write(info.title,title.size());
        if (info.custom) memory.check_write(info.custom,custom.size());
        memory.check_write(filter,sizeof(Word));
        memory.check_write(flags,8);
        if (!(info.flags&no_change)) files.set_current_directory(result.directory);
        memory.write(info.file,file.data(),file.size());
        if (info.title) memory.write(info.title,title.data(),title.size());
        if (info.custom) memory.write(info.custom,custom.data(),custom.size());
        memory.write(filter,info.index);
        memory.write(flags,result.flags);
        memory.write(flags+4,Short(result.offset));
        memory.write(flags+6,Short(result.extension));
    }
};

} // namespace transmute::win64::picker
