// BeginUpdateResource, UpdateResource and EndUpdateResource: rewriting the
// resource section of a PE file, and GetFileMUIInfo. The file layout is that
// of the PE specification; what happens to the sections around the resources
// follows Wine's conformance test for these functions.
#include "win64/runtime/nt_util.hpp"

#include <map>

namespace transmute::win64 {
namespace {

using namespace nt_service;
using service::Bytes;
using String = std::u16string;

constexpr unsigned bad_image = 193, file_empty = 1006, bad_parameter = 87, bad_handle = 6;

// A resource type or name. Strings sort in front of integers, as the
// directories of a PE file have them.
struct Id {
    String name;
    Word id{};
    friend bool operator<(const Id& a, const Id& b) {
        if (a.name.empty() != b.name.empty()) return !a.name.empty();
        return a.name != b.name ? a.name < b.name : a.id < b.id;
    }
};
struct Data { Bytes bytes; Dword codepage{}; };
using Languages = std::map<Word,Data>;
using Names = std::map<Id,Languages>;
using Types = std::map<Id,Names>;

struct Update { String path; Va name_block{}; Types resources; };
struct Updates { std::map<Va,Update> open; };

template<class T> T load(const Bytes& file, std::size_t at) {
    if (at > file.size() || file.size()-at < sizeof(T)) throw FileError(bad_image,"truncated image");
    T value;
    std::memcpy(&value,file.data()+at,sizeof(T));
    return value;
}
template<class T> void store(Bytes& file, std::size_t at, T value) {
    if (at > file.size() || file.size()-at < sizeof(T)) throw FileError(bad_image,"truncated image");
    std::memcpy(file.data()+at,&value,sizeof(T));
}
Va aligned(Va value, Va to) { return to ? (value+to-1)/to*to : value; }

// The headers of a 32-bit or 64-bit image.
struct Image {
    Bytes file;
    std::size_t pe{}, optional{}, directories{}, sections{};
    unsigned count{};
    Dword directory_count{};

    explicit Image(Bytes bytes) : file(std::move(bytes)) {
        if (load<Word>(file,0) != 0x5a4d) throw FileError(bad_image,"not an image");
        pe = load<Dword>(file,60);
        if (load<Dword>(file,pe) != 0x4550) throw FileError(bad_image,"not an image");
        count = load<Word>(file,pe+6);
        optional = pe+24;
        const auto magic = load<Word>(file,optional);
        if (magic != 0x10b && magic != 0x20b) throw FileError(bad_image,"unknown image format");
        const auto fixed = magic == 0x20b ? 112u : 96u;
        directory_count = load<Dword>(file,optional+fixed-4);
        directories = optional+fixed;
        sections = optional+load<Word>(file,pe+20);
        if (count) load<Dword>(file,sections+count*40-4);
        if (directory_count < 3) throw FileError(bad_image,"no resource directory entry");
    }
    std::size_t section(unsigned i) const { return sections+i*40; }
    Dword virtual_size(unsigned i) const { return load<Dword>(file,section(i)+8); }
    Dword address(unsigned i) const { return load<Dword>(file,section(i)+12); }
    Dword raw_size(unsigned i) const { return load<Dword>(file,section(i)+16); }
    Dword raw(unsigned i) const { return load<Dword>(file,section(i)+20); }
    Dword section_alignment() const { return load<Dword>(file,optional+32); }
    Dword file_alignment() const { return load<Dword>(file,optional+36); }
    Dword directory(unsigned i) const { return load<Dword>(file,directories+i*8); }
    int containing(Dword rva) const {
        for (unsigned i = 0; i < count; ++i)
            if (rva >= address(i) && rva-address(i) < std::max(virtual_size(i),raw_size(i))) return int(i);
        return -1;
    }
    // File position of an address; past the end for what has no file data.
    std::size_t offset(Dword rva) const {
        const auto i = containing(rva);
        return i < 0 || !raw(unsigned(i)) ? file.size() : raw(unsigned(i))+(rva-address(unsigned(i)));
    }
};

Types existing(const Image& image) {
    Types out;
    const auto root = image.directory(2);
    if (!root) return out;
    const auto base = image.offset(root);
    if (base >= image.file.size()) return out;
    const auto& file = image.file;
    struct Child { Id id; Dword target; };
    const auto children = [&](std::size_t at) {
        std::vector<Child> list;
        const unsigned total = load<Word>(file,base+at+12)+load<Word>(file,base+at+14);
        list.reserve(total);
        for (unsigned i = 0; i < total; ++i) {
            const auto name = load<Dword>(file,base+at+16+i*8);
            Child child{{},load<Dword>(file,base+at+20+i*8)};
            if (name >> 31) {
                const auto text = base+(name & 0x7fffffff);
                const auto length = load<Word>(file,text);
                child.id.name.reserve(length);
                for (unsigned k = 0; k < length; ++k) child.id.name += load<char16_t>(file,text+2+k*2);
            } else child.id.id = Word(name);
            list.push_back(std::move(child));
        }
        return list;
    };
    const auto directory = [](Dword target) {
        if (!(target >> 31)) throw FileError(bad_image,"malformed resource directory");
        return target & 0x7fffffff;
    };
    for (const auto& type : children(0))
        for (const auto& name : children(directory(type.target)))
            for (const auto& language : children(directory(name.target))) {
                const auto entry = base+language.target;
                const auto at = image.offset(load<Dword>(file,entry));
                const auto size = load<Dword>(file,entry+4);
                if (at > file.size() || file.size()-at < size) throw FileError(bad_image,"truncated resource");
                out[type.id][name.id][language.id.id] =
                    {{file.begin()+std::ptrdiff_t(at),file.begin()+std::ptrdiff_t(at+size)},load<Dword>(file,entry+8)};
            }
    return out;
}

// Look up a single resource (e.g. MUI #1) without copying the whole .rsrc tree.
std::optional<std::span<const std::uint8_t>> find_mui_resource(const Image& image) {
    const auto root = image.directory(2);
    if (!root) return std::nullopt;
    const auto base = image.offset(root);
    const auto& file = image.file;
    if (base >= file.size()) return std::nullopt;
    const auto match_name = [&](Dword entry_name, std::u16string_view wanted) {
        if (!(entry_name >> 31)) return false;
        const auto text = base+(entry_name & 0x7fffffff);
        const auto length = load<Word>(file,text);
        if (length != wanted.size()) return false;
        for (unsigned k = 0; k < length; ++k)
            if (load<char16_t>(file,text+2+k*2) != wanted[k]) return false;
        return true;
    };
    const auto subdir = [](Dword target) {
        if (!(target >> 31)) throw FileError(bad_image,"malformed resource directory");
        return target & 0x7fffffff;
    };
    const unsigned type_count = load<Word>(file,base+12)+load<Word>(file,base+14);
    for (unsigned i = 0; i < type_count; ++i) {
        if (!match_name(load<Dword>(file,base+16+i*8),u"MUI")) continue;
        const auto names_at = subdir(load<Dword>(file,base+20+i*8));
        const unsigned name_count = load<Word>(file,base+names_at+12)+load<Word>(file,base+names_at+14);
        for (unsigned j = 0; j < name_count; ++j) {
            const auto id = load<Dword>(file,base+names_at+16+j*8);
            if ((id >> 31) || Word(id) != 1) continue;
            const auto langs_at = subdir(load<Dword>(file,base+names_at+20+j*8));
            const unsigned lang_count = load<Word>(file,base+langs_at+12)+load<Word>(file,base+langs_at+14);
            if (!lang_count) return std::nullopt;
            // Lowest language ID matches std::map<Word,Data>::begin().
            Dword best_target{};
            Word best_lang = 0xffff;
            bool found_lang = false;
            for (unsigned k = 0; k < lang_count; ++k) {
                const auto lid = load<Dword>(file,base+langs_at+16+k*8);
                const auto target = load<Dword>(file,base+langs_at+20+k*8);
                const Word lang = (lid >> 31) ? Word{} : Word(lid);
                if (!found_lang || lang < best_lang) {
                    best_lang = lang;
                    best_target = target;
                    found_lang = true;
                }
            }
            const auto entry = base+best_target;
            const auto at = image.offset(load<Dword>(file,entry));
            const auto size = load<Dword>(file,entry+4);
            if (at > file.size() || file.size()-at < size) throw FileError(bad_image,"truncated resource");
            return std::span<const std::uint8_t>(file.data()+at,size);
        }
    }
    return std::nullopt;
}

// The contents of a resource section that starts at `rva`.
Bytes section_contents(const Types& types, Dword rva) {
    // Directories, then data entries, then names, then the data itself.
    std::size_t directories = 16+types.size()*8, entries = 0, payload_est = 0;
    for (const auto& [type,names] : types) {
        directories += 16+names.size()*8;
        if (!type.name.empty()) payload_est += 2+type.name.size()*2;
        for (const auto& [name,languages] : names) {
            directories += 16+languages.size()*8;
            entries += languages.size();
            if (!name.name.empty()) payload_est += 2+name.name.size()*2;
            for (const auto& [__,item] : languages) payload_est += item.bytes.size()+8;
        }
    }
    Bytes out;
    out.reserve(directories+entries*16+payload_est);
    out.resize(directories+entries*16);
    std::map<String,Dword> texts;
    const auto text = [&](const String& name) {
        const auto [it,fresh] = texts.try_emplace(name,Dword(out.size()));
        if (fresh) {
            const auto at = out.size();
            out.resize(at+2+name.size()*2);
            store(out,at,Word(name.size()));
            std::memcpy(out.data()+at+2,name.data(),name.size()*2);
        }
        return it->second | 0x80000000;
    };
    std::size_t next = 0, entry = directories;
    const auto open = [&](std::size_t named, std::size_t total) {
        const auto at = next;
        store<Word>(out,at+8,4); // the version Windows writes
        store(out,at+12,Word(named));
        store(out,at+14,Word(total-named));
        next += 16+total*8;
        return at;
    };
    const auto strings = [](const auto& map) {
        return std::size_t(std::ranges::count_if(map,[](const auto& item) { return !item.first.name.empty(); }));
    };
    std::vector<std::pair<std::size_t,const Data*>> data;
    data.reserve(entries);
    const auto root = open(strings(types),types.size());
    std::size_t i = 0;
    for (const auto& [type,names] : types) {
        const auto by_name = open(strings(names),names.size());
        store(out,root+16+i*8,type.name.empty() ? Dword(type.id) : text(type.name));
        store(out,root+20+i++*8,Dword(by_name) | 0x80000000);
        std::size_t j = 0;
        for (const auto& [name,languages] : names) {
            const auto by_language = open(0,languages.size());
            store(out,by_name+16+j*8,name.name.empty() ? Dword(name.id) : text(name.name));
            store(out,by_name+20+j++*8,Dword(by_language) | 0x80000000);
            std::size_t k = 0;
            for (const auto& [language,item] : languages) {
                store(out,by_language+16+k*8,Dword(language));
                store(out,by_language+20+k++*8,Dword(entry));
                data.emplace_back(entry,&item);
                entry += 16;
            }
        }
    }
    for (const auto& [at,item] : data) {
        out.resize(aligned(out.size(),8));
        store(out,at,Dword(rva+out.size()));
        store(out,at+4,Dword(item->bytes.size()));
        store(out,at+8,item->codepage);
        out.insert(out.end(),item->bytes.begin(),item->bytes.end());
    }
    return out;
}

Dword image_checksum(const Bytes& file, std::size_t field) {
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < file.size(); i += 2) {
        if (i == field || i == field+2) continue;
        sum += file[i] | (i+1 < file.size() ? file[i+1] << 8 : 0);
        sum = (sum & 0xffff)+(sum >> 16);
    }
    return Dword(((sum & 0xffff)+(sum >> 16) & 0xffff)+file.size());
}

Bytes rebuild(Image image, const Types& types) {
    auto& file = image.file;
    const auto section_align = std::max<Dword>(image.section_alignment(),1), file_align = std::max<Dword>(image.file_alignment(),1);
    const auto directory = image.directory(2);
    int found = directory ? image.containing(directory) : -1;
    Dword end = 0, raw_end = load<Dword>(file,image.optional+60); // SizeOfHeaders
    for (unsigned i = 0; i < image.count; ++i) {
        end = std::max(end,image.address(i)+std::max(image.virtual_size(i),image.raw_size(i)));
        if (image.raw(i)) raw_end = std::max(raw_end,image.raw(i)+image.raw_size(i));
    }
    if (found < 0) {
        if (types.empty()) return file;
        const auto header = image.section(image.count);
        auto room = std::size_t(load<Dword>(file,image.optional+60));
        for (unsigned i = 0; i < image.count; ++i)
            if (image.raw(i)) room = std::min<std::size_t>(room,image.raw(i));
        if (header+40 > room) throw FileError(bad_image,"no room for another section");
        std::fill_n(file.begin()+std::ptrdiff_t(header),40,std::uint8_t(0));
        std::memcpy(file.data()+header,".rsrc",5);
        store(file,header+12,Dword(aligned(end,section_align)));
        store(file,header+36,Dword(0x40000040)); // initialized, readable
        found = int(image.count++);
        store(file,image.pe+6,Word(image.count));
    }
    const auto at = unsigned(found);
    const auto address = image.address(at);
    const auto extent = std::max(image.virtual_size(at),image.raw_size(at));
    // Some packers put more than resources there. That would be lost.
    for (unsigned i = 0; i < std::min(image.directory_count,16u); ++i)
        if (i != 2 && i != 4 && image.directory(i) >= address && image.directory(i)-address < extent && image.directory(i))
            throw FileError(bad_image,"the resource section holds other data");

    auto contents = section_contents(types,address);
    const auto size = Dword(contents.size());
    // What follows moves up when the section needs more addresses.
    Dword next = 0;
    for (unsigned i = 0; i < image.count; ++i)
        if (image.address(i) > address && (!next || image.address(i) < next)) next = image.address(i);
    const auto needed = Dword(aligned(address+size,section_align));
    const Dword shift = next && needed > next ? needed-next : 0;
    if (shift) {
        for (unsigned i = 0; i < image.count; ++i) {
            if (image.address(i) < next) continue;
            const auto header = image.section(i);
            // Nothing in the image may refer to a section that moves.
            // Relocations are only found through their directory entry.
            const bool relocations = !std::memcmp(file.data()+header,".reloc\0\0",8);
            if (!relocations && !(load<Dword>(file,header+36) & 0x02000000))
                throw FileError(bad_image,"a section behind the resources cannot move");
            store(file,header+12,image.address(i)+shift);
        }
        for (unsigned i = 0; i < std::min(image.directory_count,16u); ++i)
            if (i != 4 && image.directory(i) >= next) store(file,image.directories+i*8,image.directory(i)+shift);
    }
    auto raw = image.raw(at);
    auto old = raw ? image.raw_size(at) : 0;
    if (!raw) raw = Dword(aligned(raw_end,file_align));
    if (file.size() < raw) file.resize(raw);
    old = Dword(std::min<std::size_t>(old,file.size()-raw));
    contents.resize(aligned(contents.size(),file_align));
    const std::int64_t moved = std::int64_t(contents.size())-old;
    const auto header = image.section(at);
    store(file,header+8,size);
    store(file,header+16,Dword(contents.size()));
    store(file,header+20,raw);
    store(file,image.directories+16,address);
    store(file,image.directories+20,size);
    for (unsigned i = 0; i < image.count; ++i)
        if (i != at && image.raw(i) >= raw+old && image.raw(i)) store(file,image.section(i)+20,Dword(image.raw(i)+moved));
    if (image.directory_count > 4 && image.directory(4) >= raw+old && image.directory(4)) // a file position
        store(file,image.directories+32,Dword(image.directory(4)+moved));
    if (const auto symbols = load<Dword>(file,image.pe+12); symbols && symbols >= raw+old)
        store(file,image.pe+12,Dword(symbols+moved));
    store(file,image.optional+8,Dword(load<Dword>(file,image.optional+8)+moved)); // SizeOfInitializedData
    end = 0;
    for (unsigned i = 0; i < image.count; ++i)
        end = std::max(end,image.address(i)+std::max(image.virtual_size(i),i == at ? 0u : image.raw_size(i)));
    store(file,image.optional+56,Dword(aligned(end,section_align)));

    Bytes out;
    out.reserve(std::size_t(raw)+contents.size()+(file.size()-std::size_t(raw+old)));
    out.insert(out.end(),file.begin(),file.begin()+std::ptrdiff_t(raw));
    out.insert(out.end(),contents.begin(),contents.end());
    out.insert(out.end(),file.begin()+std::ptrdiff_t(raw+old),file.end());
    if (const auto sum = image.optional+64; load<Dword>(out,sum)) store(out,sum,image_checksum(out,sum));
    return out;
}

// ---- Files -----------------------------------------------------------------

struct Handle {
    Context& x;
    Va value;
    ~Handle() { if (value != ~Va{}) CoreOps::invoke(x,K,"CloseHandle",{value}); }
};
constexpr Va io_chunk = 65536;
// The bytes of a file; the last error is set when there are none.
// Stream in bounded guest chunks so large PE files do not double guest VM peak.
std::optional<Bytes> read_file(Context& x, const String& path) {
    const auto name = CoreOps::scratch(x,(path.size()+1)*2+16);
    x.m.write(name.address,path.c_str(),(path.size()+1)*2);
    const Handle file{x,CoreOps::invoke(x,K,"CreateFileW",{name.address,0x80000000,1,0,3,0,0})};
    if (file.value == ~Va{}) return std::nullopt;
    const auto field = (name.address+(path.size()+1)*2+7) & ~Va{7};
    if (!CoreOps::invoke(x,K,"GetFileSizeEx",{file.value,field})) return std::nullopt;
    const auto size = x.m.read<Va>(field);
    if (!size || size >> 31) { x.c.error(size ? 8 : file_empty); return std::nullopt; }
    const auto chunk = std::min(size,io_chunk);
    const auto buffer = CoreOps::scratch(x,chunk);
    Bytes out(static_cast<std::size_t>(size));
    std::size_t total = 0;
    while (total < out.size()) {
        const auto want = std::min<Va>(chunk,out.size()-total);
        if (!Dword(CoreOps::invoke(x,K,"ReadFile",{file.value,buffer.address,want,field,0}))) return std::nullopt;
        const auto got = x.m.read<Dword>(field);
        if (!got) break;
        x.m.read(buffer.address,out.data()+total,got);
        total += got;
    }
    out.resize(total);
    return out;
}
bool write_file(Context& x, const String& path, const Bytes& bytes) {
    const auto name = CoreOps::scratch(x,(path.size()+1)*2+16);
    x.m.write(name.address,path.c_str(),(path.size()+1)*2);
    const Handle file{x,CoreOps::invoke(x,K,"CreateFileW",{name.address,0x40000000,0,0,3,0,0})};
    if (file.value == ~Va{}) return false;
    const auto chunk = std::min<Va>(std::max<std::size_t>(bytes.size(),1),io_chunk);
    const auto buffer = CoreOps::scratch(x,chunk);
    std::size_t total = 0;
    while (total < bytes.size()) {
        const auto part = std::min<std::size_t>(std::size_t(chunk),bytes.size()-total);
        x.m.write(buffer.address,bytes.data()+total,part);
        if (!Dword(CoreOps::invoke(x,K,"WriteFile",{file.value,buffer.address,part,name.address,0}))) return false;
        const auto wrote = x.m.read<Dword>(name.address);
        if (!wrote) return false;
        total += wrote;
    }
    return Dword(CoreOps::invoke(x,K,"SetEndOfFile",{file.value})) != 0;
}

// ---- Services --------------------------------------------------------------

template<bool W> Va begin(Context& x) { // (file, delete existing)
    if (!x.arg(0)) return x.fail(bad_parameter);
    Update update{service::text(x,x.arg(0),W),0,{}};
    auto file = read_file(x,update.path);
    if (!file) return 0;
    try {
        Image image(std::move(*file));
        // A section may have fewer bytes in the file than it says.
        if (const auto at = image.containing(image.directory(2)); at >= 0)
            image.file.resize(std::max<std::size_t>(image.file.size(),Va(image.raw(unsigned(at)))+image.virtual_size(unsigned(at))));
        if (!x.arg32(1)) update.resources = existing(image);
    } catch (const FileError& e) { return x.fail(e.code); }
    // Programs have been seen to look into the block for the file's name.
    const auto handle = CoreOps::invoke(x,K,"GlobalAlloc",{0x40,56});
    const auto name = CoreOps::invoke(x,K,"GlobalAlloc",{0x40,(update.path.size()+1)*2});
    if (!handle || !name) return x.fail(8);
    x.m.write(name,update.path.c_str(),(update.path.size()+1)*2);
    x.m.write(handle+48,name);
    update.name_block = name;
    CoreOps::with_state<Updates>(x,"resource_updates",[&](Updates& state) { state.open[handle] = std::move(update); });
    return handle;
}

template<bool W> Id identifier(Context& x, Va value) {
    if (value <= 0xffff) return {{},Word(value)};
    auto text = service::text(x,value,W);
    if (text.starts_with(u'#')) { // the decimal form of an integer
        Dword number = 0;
        for (const auto ch : text.substr(1)) if (ch >= u'0' && ch <= u'9') number = number*10+(ch-u'0');
        return {{},Word(number)};
    }
    for (auto& ch : text) ch = Text::change_case(ch,true);
    if (text.empty()) throw FileError(bad_parameter,"empty resource name");
    return {text,0};
}

template<bool W> Va update(Context& x) { // (handle, type, name, language, data, size)
    try {
        const auto type = identifier<W>(x,x.arg(1)), name = identifier<W>(x,x.arg(2));
        const auto language = Word(x.arg(3));
        const auto size = x.arg32(5);
        Data data;
        if (x.arg(4)) {
            data.bytes.resize(size);
            x.m.read(x.arg(4),data.bytes.data(),size);
        }
        return CoreOps::with_state<Updates>(x,"resource_updates",[&](Updates& state) -> Va {
            const auto it = state.open.find(x.arg(0));
            if (it == state.open.end()) return x.fail(bad_handle);
            auto& types = it->second.resources;
            if (x.arg(4)) { types[type][name][language] = std::move(data); return 1; }
            const auto t = types.find(type);
            if (t == types.end()) return x.fail(bad_parameter);
            const auto n = t->second.find(name);
            if (n == t->second.end() || !n->second.erase(language)) return x.fail(bad_parameter);
            if (n->second.empty()) t->second.erase(n);
            if (t->second.empty()) types.erase(t);
            return 1;
        });
    } catch (const FileError& e) { return x.fail(e.code); }
}

Va end(Context& x) { // (handle, discard)
    std::optional<Update> update;
    CoreOps::with_state<Updates>(x,"resource_updates",[&](Updates& state) {
        if (auto node = state.open.extract(x.arg(0))) update = std::move(node.mapped());
    });
    if (!update) return x.fail(bad_handle);
    CoreOps::invoke(x,K,"GlobalFree",{update->name_block});
    CoreOps::invoke(x,K,"GlobalFree",{x.arg(0)});
    if (x.arg32(1)) return 1;
    try {
        auto file = read_file(x,update->path);
        if (!file) return 0;
        auto rebuilt = rebuild(Image(std::move(*file)),update->resources);
        update->resources.clear();
        return write_file(x,update->path,rebuilt);
    } catch (const FileError& e) { return x.fail(e.code); }
}

// GetFileMUIInfo(flags, path, FILEMUIINFO*, size*): what the resource
// configuration of a file, the resource MUI #1, says.
Va mui_info(Context& x) {
    constexpr Dword type_flag = 1, checksum_flag = 2, language_flag = 4, types_flag = 8, fixed = 80, buffer_at = 72;
    if (!x.arg(1) || !x.arg(3) || (x.arg32(0) & ~15u)) return x.fail(bad_parameter);
    const auto flags = x.arg32(0) ? x.arg32(0) : type_flag;
    const auto out = x.arg(2);
    if (out && (x.m.read<Dword>(out+4) != 1 || x.m.read<Dword>(out) < fixed)) {
        x.m.write<Dword>(x.arg(3),0);
        return x.fail(bad_parameter);
    }
    auto file = read_file(x,x.c.wide(x.arg(1)));
    if (!file) return 0;
    Bytes info(fixed);
    try {
        const Image image(std::move(*file));
        const auto mui = find_mui_resource(image);
        store<Dword>(info,8,1); // not language neutral
        if (mui) {
            const auto bytes = *mui;
            const auto load_span = [&](std::size_t at) {
                if (at > bytes.size() || bytes.size()-at < sizeof(Dword)) throw FileError(bad_image,"malformed resource configuration");
                Dword value;
                std::memcpy(&value,bytes.data()+at,sizeof(Dword));
                return value;
            };
            if (bytes.size() < 132 || load_span(0) != 0xfecdfecd || load_span(4) > bytes.size())
                throw FileError(bad_image,"malformed resource configuration");
            // Offset and size pairs from byte 84: names and numbers of the
            // types in the main file, those in the MUI files, language and
            // fallback language.
            const auto part = [&](unsigned index) -> std::span<const std::uint8_t> {
                const auto at = load_span(84+index*8), size = load_span(88+index*8);
                if (at > bytes.size() || bytes.size()-at < size) throw FileError(bad_image,"malformed resource configuration");
                return bytes.subspan(at,size);
            };
            store<Dword>(info,8,(flags & type_flag) ? load_span(16) << 1 : 0);
            if (flags & checksum_flag) {
                std::memcpy(info.data()+28,bytes.data()+28,16);
                std::memcpy(info.data()+12,bytes.data()+44,16);
            }
            info.resize(buffer_at);
            const auto append = [&](std::size_t field, std::span<const std::uint8_t> data) {
                if (data.empty()) return;
                store(info,field,Dword(info.size()));
                info.insert(info.end(),data.begin(),data.end());
            };
            if (flags & language_flag) append(44,part(4).empty() ? part(5) : part(4));
            if (flags & types_flag)
                for (unsigned i = 0; i < 2; ++i) {
                    // An MUI file lists its own types first.
                    const auto from = load_span(16) == 2 ? 1-i : i;
                    const auto numbers = part(from*2+1);
                    store(info,48+i*12,Dword(numbers.size()/4));
                    append(52+i*12,numbers);
                    append(56+i*12,part(from*2));
                }
            info.resize(std::max<std::size_t>(info.size(),fixed));
        }
    } catch (const FileError& e) { return x.fail(e.code); }
    const auto capacity = x.m.read<Dword>(x.arg(3));
    x.m.write(x.arg(3),Dword(info.size()));
    if (!out) return info.size() == fixed ? 1 : x.fail(122);
    if (capacity < info.size()) return x.fail(122);
    store<Dword>(info,0,x.m.read<Dword>(out));
    store<Dword>(info,4,x.m.read<Dword>(out+4));
    x.m.write(out,info.data(),info.size());
    return 1;
}

} // namespace

std::span<const CoreOps::Entry> CoreOps::resource_update() {
    static constexpr Entry table[]{
        {K,"BeginUpdateResourceA",begin<false>}, {K,"BeginUpdateResourceW",begin<true>},
        {K,"UpdateResourceA",update<false>}, {K,"UpdateResourceW",update<true>},
        {K,"EndUpdateResourceA",end}, {K,"EndUpdateResourceW",end},
        {K,"GetFileMUIInfo",mui_info},
    };
    return table;
}

} // namespace transmute::win64
