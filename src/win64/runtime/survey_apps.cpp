// Small services of many libraries that the programs of the survey import.
// Each follows its Microsoft Learn page. Where Windows would need a desktop
// shell, a sound scheme or an input method that is not here, the call reports
// that in the documented way.
#include "win64/runtime/service_util.hpp"

namespace transmute::win64 {
namespace {

using Context = CoreOps::Context;
using Dword = std::uint32_t;
using String = std::u16string;
using View = std::u16string_view;
constexpr std::string_view K = "kernel32.dll", S = "shell32.dll", L = "shlwapi.dll", W = "winmm.dll", I = "imm32.dll",
                           N = "iphlpapi.dll", H = "wininet.dll";
constexpr unsigned e_invalidarg = 0x80070057;

Va kernel(Context& x, std::string_view name, std::initializer_list<Va> args) { return CoreOps::invoke(x,K,name,args); }
Va zero(Context&) { return 0; }
template <Va Value> Va constant(Context&) { return Value; }

// Guest copies of host strings that live as long as this object.
struct Wide {
    Context& x;
    std::vector<decltype(CoreOps::scratch(std::declval<Context&>(),0))> held;
    explicit Wide(Context& context) : x(context) {}
    Va operator()(View text) {
        const auto bytes = service::encoded(text,true);
        held.push_back(CoreOps::scratch(x,bytes.size()));
        x.m.write(held.back().address,bytes.data(),bytes.size());
        return held.back().address;
    }
};

// ---- Shell -----------------------------------------------------------------

// Whether the user is a member of Administrators, S-1-5-32-544.
Va is_admin(Context& x) {
    const auto block = CoreOps::scratch(x,32);
    const std::array<Dword,4> sid{0x00000201,0x05000000,32,544};
    x.m.write(block.address,sid);
    x.m.write<Dword>(block.address+16,0);
    return CoreOps::invoke(x,"advapi32.dll","CheckTokenMembership",{0,block.address,block.address+16}) &&
           x.m.read<Dword>(block.address+16);
}

// SHGetNewLinkInfo(target, directory, name[MAX_PATH], must copy*, SHGNLI_*)
Va new_link(Context& x) {
    constexpr Dword is_list = 1, prefix = 2, no_unique = 4, no_extension = 8;
    const auto flags = x.arg32(4);
    if (!x.arg(0) || !x.arg(1) || !x.arg(2)) return x.fail(87);
    const auto out = CoreOps::scratch(x,2048);
    if (flags & is_list) {
        if (!CoreOps::invoke(x,S,"SHGetPathFromIDListW",{x.arg(0),out.address})) return 0;
    }
    auto target = flags & is_list ? x.c.wide(out.address) : service::text(x,x.arg(0),x.wide());
    auto folder = service::text(x,x.arg(1),x.wide());
    if (!folder.empty() && folder.back() != u'\\') folder += u'\\';
    while (target.size() > 3 && target.back() == u'\\') target.pop_back();
    const auto slash = target.find_last_of(u"\\/");
    auto name = slash == String::npos ? target : target.substr(slash+1);
    if (name.empty()) name = target.substr(0,1); // a drive
    const auto dot = name.rfind(u'.');
    const auto extension = dot == String::npos ? String() : name.substr(dot);
    const bool copy = service::same(extension,u".lnk") || service::same(extension,u".pif");
    if (dot != String::npos && dot && (copy || !(kernel(x,"GetFileAttributesW",{Wide(x)(target)}) & 0x10))) name.resize(dot);
    if (x.arg(3)) x.m.write<Dword>(x.arg(3),copy);
    if (flags & prefix) name = u"Shortcut to " + name;
    const String end = flags & no_extension ? u"" : copy ? extension : u".lnk";
    auto path = folder + name + end;
    for (unsigned n = 2; !(flags & no_unique) && Dword(kernel(x,"GetFileAttributesW",{Wide(x)(path)})) != 0xffffffff; ++n)
        path = folder + name + u" (" + service::widen(std::to_string(n)) + u")" + end;
    const auto bytes = service::encoded(path,x.wide());
    if (bytes.size() > (x.wide() ? 520u : 260u)) return x.fail(206);
    x.m.write(x.arg(2),bytes.data(),bytes.size());
    return 1;
}

// SHGetDataFromIDList(folder, item, SHGDFIL_*, buffer, bytes)
Va list_data(Context& x) {
    constexpr Dword find_data = 1;
    const auto size = x.wide() ? 592u : 320u;
    if (!x.arg(0) || !x.arg(1) || !x.arg(3)) return e_invalidarg;
    if (x.arg32(2) != find_data) return e_invalidarg; // items here are files, not network resources
    if (x.arg32(4) < size) return e_invalidarg;
    const auto block = CoreOps::scratch(x,272+1040);
    const auto text = block.address+272;
    x.m.write<Dword>(block.address,0);
    // IShellFolder::GetDisplayNameOf(item, SHGDN_FORPARSING, STRRET*)
    const auto method = x.m.read<Va>(x.m.read<Va>(x.arg(0))+8*11);
    const auto got = Dword(x.c.callback(method,std::array<Va,4>{x.arg(0),x.arg(1),0x8000,block.address}));
    if (got >> 31) return got;
    if (const auto hr = Dword(CoreOps::invoke(x,L,"StrRetToBufW",{block.address,x.arg(1),text,520})); hr >> 31) return hr;
    if (const auto length = x.c.wide(text).size(); length && length <= 3) return e_invalidarg; // a drive
    Va path = text;
    auto narrow = CoreOps::scratch(x,2048);
    if (!x.wide()) {
        const auto bytes = service::encoded(x.c.wide(text),false);
        x.m.write(path = narrow.address,bytes.data(),bytes.size());
    }
    const auto handle = kernel(x,x.wide() ? "FindFirstFileW" : "FindFirstFileA",{path,x.arg(3)});
    if (handle == ~Va{}) return 0x80070000 | (x.c.error() & 0xffff);
    kernel(x,"FindClose",{handle});
    return 0;
}

// ---- Sounds ----------------------------------------------------------------

// A RIFF WAVE image: play its samples through the wave output device.
bool play(Context& x, Va data, Va size) {
    const auto word = [&](Va at) { return x.m.read<Dword>(data+at); };
    if (size < 12 || word(0) != 0x46464952 || word(8) != 0x45564157) return false;
    size = std::min<Va>(size,Va{word(4)}+8);
    Va format = 0, samples = 0;
    Dword bytes = 0;
    for (Va at = 12; at+8 <= size;) {
        const Va length = word(at+4);
        const auto room = std::min<Va>(length,size-at-8);
        if (word(at) == 0x20746d66 && room >= 16) format = data+at+8;
        if (word(at) == 0x61746164) { samples = data+at+8; bytes = Dword(room); }
        at += 8+length+(length & 1);
    }
    if (!format || !samples) return false;
    const auto align = x.m.read<std::uint16_t>(format+12);
    if (!align) return false;
    bytes -= bytes%align;
    const auto block = CoreOps::scratch(x,72);
    const auto header = block.address+16;
    x.m.write<Va>(block.address,0);
    if (CoreOps::invoke(x,W,"waveOutOpen",{block.address,0xffffffff,format,0,0,0})) return false;
    const auto device = x.m.read<Va>(block.address);
    bool good = true;
    // In parts of about a second, as a player with two buffers would.
    const auto part = std::max<Dword>(x.m.read<Dword>(format+8)/align*align,align);
    for (Dword at = 0; good && at < bytes;) {
        const auto count = std::min(part,bytes-at);
        x.m.write(header,std::array<Va,6>{samples+at,count,0,0,0,0});
        good = !CoreOps::invoke(x,W,"waveOutPrepareHeader",{device,header,48}) &&
               !CoreOps::invoke(x,W,"waveOutWrite",{device,header,48});
        CoreOps::invoke(x,W,"waveOutUnprepareHeader",{device,header,48});
        at += count;
    }
    CoreOps::invoke(x,W,"waveOutClose",{device});
    return good;
}

bool play_file(Context& x, const String& name) {
    Wide wide(x);
    const auto path = CoreOps::scratch(x,2048);
    if (!kernel(x,"SearchPathW",{0,wide(name),wide(u".wav"),1024,path.address,0})) return false;
    const auto file = kernel(x,"CreateFileW",{path.address,0x80000000,1,0,3,0,0});
    if (file == ~Va{}) return false;
    const auto size = Dword(kernel(x,"GetFileSize",{file,0}));
    bool good = false;
    if (size && size < (256u << 20)) {
        const auto data = CoreOps::scratch(x,size+16);
        good = kernel(x,"ReadFile",{file,data.address,size,data.address+((size+7) & ~7u),0}) && play(x,data.address,size);
    }
    kernel(x,"CloseHandle",{file});
    return good;
}

// The sound the user chose for a system event, from the registry.
std::optional<String> event_sound(Context& x, const String& name) {
    Wide wide(x);
    const auto out = CoreOps::scratch(x,2064);
    x.m.write<Dword>(out.address,2048);
    const auto key = u"AppEvents\\Schemes\\Apps\\.Default\\" + name + u"\\.Current";
    if (CoreOps::invoke(x,"advapi32.dll","RegGetValueW",{0x80000001,wide(key),0,6,0,out.address+8,out.address})) return std::nullopt;
    return x.c.wide(out.address+8);
}

Va play_sound(Context& x) { // PlaySound(name, module, SND_*); sndPlaySound(name, SND_*)
    constexpr Dword memory = 4, alias = 0x10000, file = 0x20000, resource = 0x40004, alias_id = 0x110000;
    const bool simple = x.name.starts_with("snd");
    const auto flags = simple ? x.arg32(1) & 0x1f : x.arg32(2);
    const auto module = simple ? 0 : x.arg(1);
    if (!x.arg(0)) return 1; // stop what is playing: nothing is
    if ((flags & resource) == resource) {
        auto name = x.arg(0);
        Wide wide(x);
        if (name >> 16 && !x.wide()) name = wide(service::text(x,name,false));
        const auto found = kernel(x,"FindResourceW",{module,name,wide(u"WAVE")});
        const auto loaded = found ? kernel(x,"LoadResource",{module,found}) : 0;
        return loaded && play(x,kernel(x,"LockResource",{loaded}),kernel(x,"SizeofResource",{module,found}));
    }
    // The size of a sound in memory is in its own header.
    if (flags & memory) return play(x,x.arg(0),0xffffffff);
    String name;
    if ((flags & alias_id) == alias_id) {
        static constexpr std::pair<Dword,View> known[]{{0x2a53,u"SystemAsterisk"},{0x3f53,u"SystemQuestion"},{0x4853,u"SystemHand"},
            {0x4553,u"SystemExit"},{0x5353,u"SystemStart"},{0x5753,u"SystemWelcome"},{0x2153,u"SystemExclamation"},{0x4453,u"SystemDefault"}};
        for (const auto& [id,text] : known) if (x.arg(0) == id) name = text;
        if (name.empty()) return 0;
    } else name = service::text(x,x.arg(0),x.wide());
    if (!(flags & file))
        if (const auto chosen = event_sound(x,name)) return chosen->empty() ? 1 : play_file(x,*chosen);
    if ((flags & (alias | file)) == alias) return 0;
    return play_file(x,name);
}

// One device; its volume is the pair the program set last.
struct Volume { Dword value{0xffffffff}; };
Va wave_volume(Context& x) {
    const auto device = x.arg(0);
    const auto block = CoreOps::scratch(x,8);
    if (device && Dword(device) != 0xffffffff && CoreOps::invoke(x,W,"waveOutGetID",{device,block.address})) return 5; // MMSYSERR_INVALHANDLE
    const bool set = x.name == "waveOutSetVolume";
    if (!set && !x.arg(1)) return 11; // MMSYSERR_INVALPARAM
    const auto value = CoreOps::with_state<Volume>(x,"winmm.volume",[&](Volume& volume) {
        return set ? volume.value = x.arg32(1) : volume.value;
    });
    if (!set) x.m.write(x.arg(1),value);
    return 0;
}

// ---- Networks --------------------------------------------------------------

// The interfaces and routes of a session do not change, so a registration
// only ever sees the first, requested notification.
struct Notifications {
    Va next{0x4e000010};
    std::vector<Va> open;
    std::vector<Va> pending; // OVERLAPPED of NotifyAddrChange and NotifyRouteChange
};
Va notify_change(Context& x) { // (family, callback, context, first, handle*)
    const auto family = x.arg32(0);
    if ((family != 0 && family != 2 && family != 23) || !x.arg(1) || !x.arg(4)) return 87;
    const auto handle = CoreOps::with_state<Notifications>(x,"ip.notify",[](Notifications& s) {
        s.open.push_back(s.next += 16);
        return s.next;
    });
    x.m.write(x.arg(4),handle);
    if (x.arg(3) & 0xff) x.c.callback(x.arg(1),std::array<Va,3>{x.arg(2),0,3}); // MibInitialNotification
    return 0;
}
Va cancel_notify(Context& x) {
    return CoreOps::with_state<Notifications>(x,"ip.notify",[&](Notifications& s) -> Va { return std::erase(s.open,x.arg(0)) ? 0 : 87; });
}
Va wait_change(Context& x) { // (handle*, OVERLAPPED*)
    if (!x.arg(1)) return kernel(x,"Sleep",{0xffffffff});
    if (x.arg(0)) x.m.write(x.arg(0),CoreOps::with_state<Notifications>(x,"ip.notify",[](Notifications& s) { return s.next += 16; }));
    CoreOps::with_state<Notifications>(x,"ip.notify",[&](Notifications& s) { s.pending.push_back(x.arg(1)); });
    x.m.write<Va>(x.arg(1),0x103);
    return 997;
}
Va cancel_wait(Context& x) {
    const bool found = CoreOps::with_state<Notifications>(x,"ip.notify",[&](Notifications& s) { return std::erase(s.pending,x.arg(0)) > 0; });
    if (!found) return x.fail(87);
    x.m.write<Va>(x.arg(0),0xc0000120); // STATUS_CANCELLED
    if (const auto event = x.m.read<Va>(x.arg(0)+24)) kernel(x,"SetEvent",{event});
    return 1;
}

// InternetGetConnectedState(flags*, 0); ...Ex(flags*, name, characters, 0)
Va connected(Context& x) {
    constexpr Dword lan = 2, offline = 0x20;
    const bool extended = x.name.find("Ex") != x.name.npos;
    const bool alive = CoreOps::invoke(x,N,"IsNetworkAlive",{0});
    if (x.arg(0)) x.m.write<Dword>(x.arg(0),alive ? lan : offline);
    if (extended && x.arg(1) && x.arg32(2)) {
        const bool wide = x.name.ends_with('W');
        auto bytes = service::encoded(alive ? u"LAN Connection" : u"",wide);
        const std::size_t limit = std::size_t{x.arg32(2)}*(wide ? 2 : 1);
        if (bytes.size() > limit) {
            bytes.resize(limit);
            std::fill(bytes.end()-(wide ? 2 : 1),bytes.end(),std::uint8_t(0));
        }
        x.m.write(x.arg(1),bytes.data(),bytes.size());
    }
    return alive ? 1 : x.fail(2250); // ERROR_NOT_CONNECTED
}

// PFXIsPFXBlob(CRYPT_DATA_BLOB*): SEQUENCE { INTEGER 3, SEQUENCE { OID ...
Va is_pfx(Context& x) {
    if (!x.arg(0)) return 0;
    const auto size = x.m.read<Dword>(x.arg(0));
    const auto data = x.m.read<Va>(x.arg(0)+8);
    Dword at = 0;
    const auto header = [&](unsigned tag) -> std::optional<Dword> {
        if (at+2 > size || x.m.read<std::uint8_t>(data+at) != tag) return std::nullopt;
        Dword length = x.m.read<std::uint8_t>(data+at+1);
        at += 2;
        if (length == 0x80) return size-at; // indefinite
        if (length > 0x80) {
            const auto count = length & 0x7f;
            if (count > 4 || at+count > size) return std::nullopt;
            length = 0;
            for (unsigned i = 0; i < count; ++i) length = length << 8 | x.m.read<std::uint8_t>(data+at++);
        }
        return length <= size-at ? std::optional(length) : std::nullopt;
    };
    if (!data || !header(0x30)) return 0;
    const auto version = header(2);
    if (version != 1u || x.m.read<std::uint8_t>(data+at) != 3) return 0;
    ++at;
    return header(0x30) && header(6);
}

// __unDName(buffer, name, bytes, malloc, free, UNDNAME_*)
Va undecorate(Context& x) {
    const auto name = x.arg(1);
    if (!name) return 0;
    const auto out = CoreOps::scratch(x,0x4000);
    const auto length = Dword(CoreOps::invoke(x,"dbghelp.dll","UnDecorateSymbolName",{name,out.address,0x4000,x.arg(5) & 0xffff}));
    if (!length) return 0;
    auto text = x.c.narrow(out.address);
    auto buffer = x.arg(0);
    if (!buffer) buffer = x.arg(3) ? x.c.callback(x.arg(3),std::array<Va,1>{text.size()+1}) : 0;
    else if (!x.arg32(2)) return 0;
    else if (text.size() >= x.arg32(2)) text.resize(x.arg32(2)-1);
    if (buffer) x.m.write(buffer,text.c_str(),text.size()+1);
    return buffer;
}

} // namespace

std::span<const CoreOps::Entry> CoreOps::survey() {
    static constexpr Entry table[]{
        {S,"IsUserAnAdmin",is_admin},
        {S,"SHGetNewLinkInfoA",new_link},{S,"SHGetNewLinkInfoW",new_link},
        {S,"SHGetDataFromIDListA",list_data},{S,"SHGetDataFromIDListW",list_data},
        // Both need Explorer; ShellExecute answers ERROR_NO_ASSOCIATION for a folder too.
        {S,"SHOpenFolderAndSelectItems",constant<0x80070483>},{S,"SHOpenWithDialog",constant<0x80070483>},

        {W,"PlaySoundA",play_sound},{W,"PlaySoundW",play_sound},{W,"PlaySound",[](Context& x) { return CoreOps::invoke(x,W,"PlaySoundA",{x.arg(0),x.arg(1),x.arg(2)}); }},
        {W,"sndPlaySoundA",play_sound},{W,"sndPlaySoundW",play_sound},
        {W,"waveOutGetVolume",wave_volume},{W,"waveOutSetVolume",wave_volume},

        // No input method is installed, as for a plain keyboard layout.
        {I,"ImmGetProperty",zero},{I,"ImmIsIME",zero},{I,"ImmSetOpenStatus",zero},
        {I,"ImmGetDescriptionA",zero},{I,"ImmGetDescriptionW",zero},{I,"ImmConfigureIMEA",zero},{I,"ImmConfigureIMEW",zero},
        {I,"ImmIsUIMessageA",zero},{I,"ImmIsUIMessageW",zero},{I,"ImmDisableTextFrameService",constant<1>},

        {N,"NotifyIpInterfaceChange",notify_change},{N,"NotifyUnicastIpAddressChange",notify_change},
        {N,"NotifyRouteChange2",notify_change},{N,"CancelMibChangeNotify2",cancel_notify},
        {N,"NotifyAddrChange",wait_change},{N,"NotifyRouteChange",wait_change},{N,"CancelIPChangeNotify",cancel_wait},

        {H,"InternetGetConnectedState",connected},{H,"InternetGetConnectedStateEx",connected},
        {H,"InternetGetConnectedStateExA",connected},{H,"InternetGetConnectedStateExW",connected},
        // Requests are read in order only and report no progress.
        {H,"InternetSetFilePointer",[](Context& x) { return x.fail(12016,0xffffffff); }},
        {H,"InternetSetStatusCallback",[](Context& x) { return x.fail(120,~Va{}); }},
        {H,"InternetSetStatusCallbackA",[](Context& x) { return x.fail(120,~Va{}); }},
        {H,"InternetSetStatusCallbackW",[](Context& x) { return x.fail(120,~Va{}); }},

        {"crypt32.dll","PFXIsPFXBlob",is_pfx},
        {"crt","__unDName",undecorate},
        // The debug information of a process is not collected for others.
        {"ntdll.dll","RtlCreateQueryDebugBuffer",zero},{"ntdll.dll","RtlDestroyQueryDebugBuffer",zero},
        {"ntdll.dll","RtlQueryProcessDebugInformation",constant<0xc0000002>},
    };
    return table;
}

} // namespace transmute::win64
