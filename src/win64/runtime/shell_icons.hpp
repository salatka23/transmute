#pragma once

#include "win64/gui/gui.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/registry.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

namespace transmute::win64::shell_icons {
using Word=std::uint32_t;
using Text=std::u16string;
using View=std::u16string_view;
using shell_images::Glyph;

template<typename Char> struct FileRecord {
    Va icon{};
    int index{};
    Word attrs{};
    Char display[260]{}, type[80]{};
};
struct StockRecord {
    Word size{},pad{};
    Va icon{};
    int system{},index{};
    char16_t path[260]{};
};
static_assert(sizeof(FileRecord<char16_t>)==696 && sizeof(FileRecord<char>)==360 &&
              sizeof(StockRecord)==544 && offsetof(FileRecord<char>,display)==16);

inline constexpr Word small=1, open_folder=2, shell_size=4, pidl=8, assume=16, overlays=32,
                      overlay_index=64, icon=0x100, display=0x200, type=0x400, attrs=0x800,
                      location=0x1000, executable=0x2000, list=0x4000, link=0x8000,
                      selected=0x10000, mask=0x20000;

template<typename Char, std::size_t n> void copy(Char (&dst)[n],View text) {
    if constexpr (sizeof(Char)==2) {
        auto units=std::min(n-1,text.size());
        if (units && text[units-1]>=0xd800 && text[units-1]<=0xdbff) --units;
        std::copy_n(text.begin(),units,dst);
        dst[units]=0;
    } else {
        const auto bytes=utf8(text);
        auto count=std::min(n-1,bytes.size());
        while (count && count<bytes.size() && (bytes[count]&0xc0)==0x80) --count;
        std::copy_n(bytes.begin(),count,dst);
        dst[count]=0;
    }
}

template<typename Char> Text input(Call& c, Va src) {
    if (!src) throw FileError(87,"null shell path");
    std::basic_string<Char> value;
    for (unsigned i=0;i<260;++i) {
        auto ch=c.memory.read<Char>(src+i*sizeof(Char));
        if (!ch) {
            if constexpr (sizeof(Char)==2) { (void)utf8(value); return value; }
            else return utf16(value);
        }
        value.push_back(ch);
    }
    throw FileError(206,"shell path exceeds MAX_PATH");
}

// Inspect only the bounded DOS, COFF and optional header prefixes. No load,
// linking, DllMain, TLS or executable mapping results from an EXETYPE query.
inline Word executable_type(Files& files, View path) {
    auto file=files.open(path,0x80000000u,7,3);
    std::array<std::uint8_t,96> data{};
    auto load=[&](auto offset,auto length) {
        return file->read_at(data.data(),length,offset)==std::size_t(length);
    };
    auto u16=[&](unsigned at) { return Word(data[at]) | (Word(data[at+1])<<8); };
    if (!load(0,64) || u16(0)!=0x5a4d) return 0;
    const auto pe=u16(60) | (u16(62)<<16);
    if (!pe) return u16(8)>=2 ? 0x5a4d : 0;
    if (pe<64 || !load(pe,64)) return 0;
    if (u16(0)==0x454e) return (u16(62)<<16) | 0x454e;
    if (u16(0)!=0x4550 || u16(2) || u16(20)<70 ||
        (u16(24)!=0x20b && u16(24)!=0x10b) || !load(pe,94)) return 0;
    if (u16(24+68)==3) return 0x4550;
    if (u16(24+68)!=2) return 0;
    return ((u16(24+48)&255)<<24) | ((u16(24+50)&255)<<16) | 0x4550;
}

struct Item {
    Text display_name,description;
    Glyph glyph=Glyph::document;
    Word attributes{};
};

inline Item identify(Files& files, Registry& registry, Text path, Word attributes, Word flags,
                     std::optional<unsigned> folder_id) {
    if (folder_id==0x11 || folder_id==0x12) {
        const bool computer=folder_id==0x11;
        return {computer ? u"This PC" : u"Network",u"System Folder",
                computer ? Glyph::computer : Glyph::network,0xb0000040};
    }
    if (path.empty()) throw FileError(87,"empty shell path");
    std::replace(path.begin(),path.end(),u'/',u'\\');
    while (path.size()>3 && path.back()==u'\\') path.pop_back();
    Text actual;
    if (!(flags&assume)) {
        path=files.absolute(path);
        auto info=files.info(path);
        attributes=info.attributes;
        actual=std::move(info.name);
    }
    const bool root=path.size()==3 && path[1]==u':' && path[2]==u'\\';
    Item result;
    result.display_name=actual.empty() ? path.substr(path.find_last_of(u"\\:")+1) : actual;
    const bool directory=root || (attributes&0x10);
    // SFGAO_FILESYSTEM with the common copy/move/link/rename/delete and
    // property-sheet capabilities, and a drop target. A drive cannot itself
    // be moved or deleted.
    result.attributes=root ? 0x40000144 : 0x40000177;
    if (attributes&1) result.attributes|=0x40000; // READONLY
    if (attributes&2) result.attributes|=0x80000; // HIDDEN
    if (attributes&4) result.attributes|=0x1000;  // SYSTEM
    if (attributes&0x800) result.attributes|=0x04000000;
    if (attributes&0x4000) result.attributes|=0x2000;
    if (directory) {
        // HASSUBFOLDER is advisory. Avoid walking an entire directory or
        // asking the host to enumerate anything outside the guest drive.
        result.attributes|=0xb0800108; // FOLDER | FILESYSANCESTOR | STORAGEANCESTOR | STORAGE
        if (root) {
            result.display_name=u"Local Disk ("+path.substr(0,2)+u")";
            result.description=u"Local Disk";
            result.glyph=Glyph::drive;
        } else {
            result.description=u"File folder";
            result.glyph=(flags&open_folder) ? Glyph::open_folder : Glyph::folder;
        }
        return result;
    }
    result.attributes|=0x400000; // SFGAO_STREAM
    const auto pos=result.display_name.rfind(u'.');
    auto ext=pos==Text::npos ? Text{} : fold_case(result.display_name.substr(pos));
    if (ext==u".lnk" || ext==u".url") {
        result.glyph=Glyph::shortcut;
        result.attributes|=0x10000;
        result.description=u"Shortcut";
    } else if (ext==u".exe" || ext==u".com") {
        result.glyph=Glyph::application;
        result.description=u"Application";
    } else if (ext==u".dll") {
        result.glyph=Glyph::application;
        result.description=u"Application extension";
    } else if (ext==u".txt" || ext==u".log") {
        result.glyph=Glyph::text;
        result.description=u"Text Document";
    } else if (ext==u".zip") {
        result.glyph=Glyph::archive;
        result.description=u"Compressed (zipped) Folder";
    } else if (ext==u".bmp" || ext==u".jpg" || ext==u".png" || ext==u".gif" || ext==u".jpeg")
        result.glyph=Glyph::image;
    else if (ext==u".wav" || ext==u".mp3" || ext==u".flac") result.glyph=Glyph::audio;
    else if (ext==u".avi" || ext==u".mp4" || ext==u".mov") result.glyph=Glyph::video;
    if ((flags&type) && ext.size()>1) {
        if (auto key=registry.class_string(ext,u"",true); key && !key->empty()) {
            auto name=registry.class_string(*key,u"",true);
            if (name && !name->empty() && !name->starts_with(u'@')) result.description=*name;
        }
    }
    if (result.description.empty()) {
        auto prefix=ext.size()>1 ? ext.substr(1)+u" " : Text{};
        for (auto& ch : prefix) if (ch>=u'a' && ch<=u'z') ch-=32;
        result.description=prefix+u"File";
    }
    return result;
}

template<class Record> Va publish(Call& c, Gui& gui, Va dest, Record& record, unsigned size,
                                 Glyph glyph, Word flags) {
    c.memory.check_write(dest,size);
    shell_images::Handles images;
    if (flags&(list|icon)) {
        images=gui.shell_icon(glyph,flags);
        record.icon=images.icon;
    }
    try {
        c.memory.write(dest,&record,size);
    } catch (...) {
        // A different guest thread may have revoked the output page.
        if (images.icon) {
            const std::array<Va,1> args{images.icon};
            Call undo(c.memory,args);
            gui.dispatch("DestroyIcon",undo);
        }
        throw;
    }
    return (flags&list) ? images.list : 1;
}

inline Va stock_info(Call& c, Gui& gui) {
    const auto glyph=shell_images::stock(Word(c.arg(0)));
    const Word flags=Word(c.arg(1));
    const auto out=c.arg(2);
    if (!glyph || !out || (flags&~(small|shell_size|icon|list|link|selected)) ||
        c.memory.read<Word>(out)!=sizeof(StockRecord)) return 0x80070057u;
    StockRecord record;
    record.size=sizeof(record);
    record.system=(flags&list) ? int(*glyph) : -1;
    record.index=int(*glyph);
    copy(record.path,shell_images::location);
    publish(c,gui,out,record,sizeof(record),*glyph,flags);
    return 0;
}

template<typename Char> Va file_info(Call& c, Gui& gui, Files& files, Registry& registry,
                                      std::optional<unsigned> id, Text path) {
    const auto out=c.arg(2);
    const auto flags=Word(c.arg(4));
    if (!c.arg(0) || (flags&~0x3ff7fu) || ((flags&assume) && (flags&(attrs|pidl|executable))) ||
        ((flags&mask) && (!(flags&attrs) || (flags&icon))) ||
        ((flags&(link|overlays|overlay_index|selected)) && !(flags&icon)) ||
        ((flags&executable) && flags!=executable) || ((flags&pidl) && !id && path.empty()))
        throw FileError(87,"invalid SHGetFileInfo request");
    if (!(flags&pidl)) path=input<Char>(c,c.arg(0));
    if (flags==executable) return executable_type(files,path);
    // SHGetFileInfo("", 0, ..., SHGFI_SYSICONINDEX) is the usual way to get
    // the system image list handle (Delphi and Lazarus programs); answer it
    // as for the drive root.
    if (path.empty() && (flags&list) && !(flags&(pidl|attrs|type|display))) path=u"C:\\";
    using Record=FileRecord<Char>;
    constexpr auto bytes=offsetof(Record,type)+sizeof(Record::type);
    if (!out || Word(c.arg(3))<bytes) throw FileError(87,"short SHFILEINFO");
    Record record;
    auto item=identify(files,registry,std::move(path),Word(c.arg(1)),flags,id);
    if (flags&attrs) {
        const auto bits=(flags&mask) ? c.memory.read<Word>(out+offsetof(Record,attrs)) : ~Word{};
        record.attrs=item.attributes&bits;
    }
    if (flags&type) copy(record.type,item.description);
    if (flags&location) copy(record.display,shell_images::location);
    else if (flags&display) copy(record.display,item.display_name);
    if (flags&(icon|list|location)) record.index=int(item.glyph);
    const bool shortcut=(item.attributes&0x10000) && (flags&(overlays|overlay_index));
    if ((flags&overlay_index) && ((flags&link) || shortcut)) record.index|=1<<24;
    return publish(c,gui,out,record,bytes,item.glyph,shortcut ? flags|link : flags);
}

} // namespace transmute::win64::shell_icons
