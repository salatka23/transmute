#include "win64/runtime/platform.hpp"
#include "win64/runtime/locale.hpp"
#include "win64/x64/features.hpp"
#include "win64/runtime/text.hpp"
#include "win64/runtime/vm.hpp"
#include "win64/runtime/sids.hpp"
#include "win64/abi/call.hpp"
#include "win64/host/darwin/metrics.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace transmute::win64 {
namespace {
using namespace std::chrono;
constexpr Va filetime_epoch = 116444736000000000ull;
constexpr Va address_max = 0x7ffffffeffff;
constexpr unsigned build = 19045;

Va timestamp() {
    return filetime_epoch + duration_cast<duration<Va,std::ratio<1,10000000>>>(
        system_clock::now().time_since_epoch()).count();
}
}

Platform::Platform(VirtualMemory& vm) : vm_(vm), created_(timestamp()) {
    arc4random_buf(&pointer_cookie_,sizeof(pointer_cookie_));
}

bool Platform::supports(std::string_view name) {
    constexpr std::string_view api[]{
        "GetApplicationRestartSettings","RegisterApplicationRestart","UnregisterApplicationRestart",
        "GetComputerNameA","GetComputerNameW","GetComputerNameExA","GetComputerNameExW",
        "QueryDosDeviceA","QueryDosDeviceW",
        "GetThreadErrorMode","SetThreadErrorMode","OutputDebugStringA","OutputDebugStringW",
        "GetErrorMode","SetErrorMode","GetUserProfileDirectoryW","GetUserProfileDirectoryA",
        "timeGetTime","LsaOpenPolicy","GetUserNameW","GetUserNameA","GetUserNameExW","GetUserNameExA",
        "WinVerifyTrust","IsDestinationReachableW","MulDiv","GetProductInfo","GetVersion","GetVersionExW","GetVersionExA","RtlGetVersion","IsProcessorFeaturePresent",
        "GetSystemInfo","GetNativeSystemInfo","GlobalMemoryStatusEx","GlobalMemoryStatus","GetSystemTimeAsFileTime",
        "GetSystemTimePreciseAsFileTime","QueryPerformanceCounter","QueryPerformanceFrequency",
        "GetTickCount","GetTickCount64","GetProcessAffinityMask","SetProcessAffinityMask",
        "GetProcessTimes","SetConsoleCtrlHandler","GetACP","GetOEMCP",
        "OpenProcessToken","DuplicateToken","DuplicateTokenEx","OpenThreadToken",
        "ImpersonateSelf","RevertToSelf","MapGenericMask",
        "InitializeSecurityDescriptor","GetSecurityDescriptorControl",
        "SetSecurityDescriptorDacl","GetSecurityDescriptorDacl",
        "AllocateAndInitializeSid","FreeSid","GetSidSubAuthority","GetSidSubAuthorityCount",
        "GetLengthSid","IsValidSid","EqualSid","CheckTokenMembership",
        "AdjustTokenPrivileges","GetTokenInformation","CloseHandle",
        "SystemFunction036","RtlGenRandom","InitializeSListHead","QueryDepthSList",
        "InterlockedPushEntrySList","InterlockedPopEntrySList","InterlockedFlushSList","InterlockedPushListSListEx",
        "EncodePointer","DecodePointer","IsDebuggerPresent"
    };
    return std::ranges::find(api,name) != std::end(api) || Locale::supports(name);
}

void Platform::thread_exit(Va teb) {
    std::lock_guard guard(mutex_);
    thread_modes_.erase(teb);
}

std::optional<Va> Platform::dispatch(std::string_view name, Call& c, Va teb) {
    if (auto result = Locale::dispatch(name, c)) return result;
    auto& m = c.memory;
    auto fail = [&](unsigned error) -> Va { c.error(error); return 0; };
    if (name.starts_with("GetComputerName")) {
        // The guest is a standalone workstation with no DNS suffix. The
        // process environment is mutable and does not define its identity.
        const bool extended=name.starts_with("GetComputerNameEx");
        const auto format=extended ? static_cast<unsigned>(c.arg(0)) : 0u;
        const auto output=c.arg(extended ? 1 : 0);
        const auto count=c.arg(extended ? 2 : 1);
        if (!count || format>7) return fail(87);
        const std::string_view value=format%4==2 ? "" : "TRANSMUTE";
        const auto size=static_cast<unsigned>(value.size());
        if (!output || m.read<unsigned>(count)<=size) {
            m.write(count,size+1);
            return fail(extended ? 234 : 111);
        }
        if (name.ends_with('W')) {
            const std::u16string wide(value.begin(),value.end());
            m.write(output,wide.c_str(),2*(size+1));
        } else m.write(output,value.data(),size+1);
        m.write(count,size);
        return 1;
    }
    if (name=="QueryDosDeviceW" || name=="QueryDosDeviceA") {
        struct Device { std::u16string_view name, target; };
        static constexpr Device devices[]{
            {u"C:",u"\\Device\\HarddiskVolume1"},{u"NUL",u"\\Device\\Null"},
            {u"CONIN$",u"\\Device\\ConDrv\\Input"},{u"CONOUT$",u"\\Device\\ConDrv\\Output"}
        };
        const bool wide=name.ends_with('W');
        std::u16string input;
        if (c.arg(0)) {
            if (wide) input=c.wide(c.arg(0));
            else {
                const auto bytes=c.narrow(c.arg(0));
                input.assign(bytes.begin(),bytes.end());
            }
            for (auto& ch : input) if (ch>=u'a' && ch<=u'z') ch-=u'a'-u'A';
        }
        std::u16string result;
        for (auto device : devices) {
            if (c.arg(0) && device.name!=input) continue;
            result+=c.arg(0) ? device.target : device.name;
            result.push_back(0);
        }
        if (result.empty()) return fail(2);
        // The extra terminator closes the string list, even for one target.
        result.push_back(0);
        if (static_cast<unsigned>(c.arg(2))<result.size()) return fail(122);
        if (!c.arg(1)) return fail(87);
        if (wide) m.write(c.arg(1),result.data(),result.size()*2);
        else {
            const std::string bytes(result.begin(),result.end());
            m.write(c.arg(1),bytes.data(),bytes.size());
        }
        return result.size();
    }
    if (name=="InitializeSecurityDescriptor" || name=="SetSecurityDescriptorDacl" ||
        name=="GetSecurityDescriptorDacl" || name=="GetSecurityDescriptorControl") {
        // Absolute Win64 descriptors are guest memory. These fields never
        // change permissions on a Darwin process, file or other host object.
        constexpr unsigned present=4, defaulted=8, relative=0x8000;
        const auto address=c.arg(0);
        if (!address) return fail(87);
        if (name=="InitializeSecurityDescriptor") {
            if (static_cast<unsigned>(c.arg(1))!=1) return fail(1305);
            m.write(address,std::array<Va,5>{1,0,0,0,0});
            return 1;
        }
        if (m.read<std::uint8_t>(address)!=1) return fail(1305);
        auto flags=m.read<std::uint16_t>(address+2);
        if (name=="GetSecurityDescriptorControl") {
            if (!c.arg(1) || !c.arg(2)) return fail(87);
            m.write(c.arg(1),flags);
            m.write<unsigned>(c.arg(2),1);
            return 1;
        }
        if (name=="SetSecurityDescriptorDacl") {
            if (flags&relative) return fail(1338);
            flags&=~(present|defaulted);
            if (static_cast<unsigned>(c.arg(1))) {
                flags|=present;
                if (static_cast<unsigned>(c.arg(3))) flags|=defaulted;
                m.write(address+32,c.arg(2));
            }
            m.write(address+2,flags);
            return 1;
        }
        if (!c.arg(1) || !c.arg(2) || !c.arg(3)) return fail(87);
        if (flags&present) {
            Va pointer;
            if (flags&relative) {
                auto offset=m.read<unsigned>(address+16);
                if (offset && (offset<20 || (offset&3) || address>UINT64_MAX-offset)) return fail(1338);
                pointer=offset ? address+offset : 0;
            } else pointer=m.read<Va>(address+32);
            m.write(c.arg(2),pointer);
            m.write<unsigned>(c.arg(3),bool(flags&defaulted));
        }
        m.write<unsigned>(c.arg(1),bool(flags&present));
        return 1;
    }
    if (name == "GetUserNameExW" || name == "GetUserNameExA") {
        // EXTENDED_NAME_FORMAT on a standalone workstation: only the SAM
        // name (NameSamCompatible, 2) and display name (NameDisplay, 3)
        // exist; directory formats have no mapping (ERROR_NONE_MAPPED).
        // The size is in characters: the length on success, the required
        // capacity with ERROR_MORE_DATA.
        const auto format = static_cast<unsigned>(c.arg(0));
        if (!c.arg(2) || format > 14 || format == 4 || format == 5 || format == 11) return fail(87);
        if (!format) return fail(1317); // NameUnknown: ERROR_NO_SUCH_USER
        if (format != 2 && format != 3) return fail(1332);
        const std::string_view value = format == 2 ? "TRANSMUTE\\Transmute" : "Transmute";
        const auto size = static_cast<unsigned>(value.size());
        if (!c.arg(1) || m.read<unsigned>(c.arg(2)) <= size) {
            m.write<unsigned>(c.arg(2),size + 1);
            return fail(234);
        }
        if (name.ends_with('W')) {
            const std::u16string wide(value.begin(),value.end());
            m.write(c.arg(1),wide.c_str(),(wide.size() + 1) * 2);
        } else {
            m.write(c.arg(1),std::string(value).c_str(),size + 1);
        }
        m.write<unsigned>(c.arg(2),size);
        return 1;
    }
    if (name == "GetUserNameW" || name == "GetUserNameA") {
        constexpr char user[] = "Transmute";
        constexpr char16_t wide[] = u"Transmute";
        if (!c.arg(1)) return fail(87);
        const auto capacity = m.read<unsigned>(c.arg(1));
        m.write<unsigned>(c.arg(1),std::size(user));
        if (capacity < std::size(user) || !c.arg(0)) return fail(122);
        if (name.ends_with('W')) m.write(c.arg(0),wide,sizeof(wide));
        else m.write(c.arg(0),user,sizeof(user));
        return 1;
    }
    // Registration belongs to this guest process only. No host login item,
    // service, or restart action is created.
    constexpr unsigned invalid_argument = 0x80070057u;
    if (name == "RegisterApplicationRestart") {
        const auto flags = static_cast<unsigned>(c.arg(1));
        if (flags & ~15u) return invalid_argument;
        std::u16string args;
        if (const Va input = c.arg(0)) {
            for (unsigned i=0;;++i) {
                const auto ch = m.read<char16_t>(input+i*2);
                if (!ch) break;
                if (i == 1024) return invalid_argument;
                args += ch;
            }
        }
        std::lock_guard lock(mutex_);
        restart_args_ = std::move(args);
        restart_flags_ = flags;
        return 0;
    }
    if (name == "UnregisterApplicationRestart") {
        std::lock_guard lock(mutex_);
        restart_args_.reset();
        return 0;
    }
    if (name == "GetApplicationRestartSettings") {
        if (c.arg(0) != ~Va{} || !c.arg(2)) return invalid_argument;
        const auto capacity = m.read<unsigned>(c.arg(2));
        if (!c.arg(1) && capacity) return invalid_argument;
        std::lock_guard lock(mutex_);
        if (!restart_args_) return 0x80070490u; // ERROR_NOT_FOUND
        const unsigned needed = restart_args_->size()+1;
        m.write<unsigned>(c.arg(2),needed);
        if (c.arg(1)) {
            if (capacity < needed) return 0x8007007au;
            m.write(c.arg(1),restart_args_->c_str(),needed*2);
        }
        if (c.arg(3)) m.write<unsigned>(c.arg(3),restart_flags_);
        return 0;
    }
    // No debugger is attached to the guest. The debug output channel is
    // separate from both redirected standard handles and --stats.
    if (name=="OutputDebugStringA" || name=="OutputDebugStringW") {
        // Nobody listens unless the user asks for it.
        static const bool shown = std::getenv("TRANSMUTE_LOG_DEBUG");
        if (shown && c.arg(0)) {
            auto text = name.ends_with('W') ? Text::encode_bytes(65001,c.wide(c.arg(0))) : c.narrow(c.arg(0));
            while (text.ends_with('\n') || text.ends_with('\r')) text.pop_back();
            std::fprintf(stderr,"debug output: %s\n",text.c_str());
        }
        return 0;
    }
    if (name=="GetThreadErrorMode" || name=="SetThreadErrorMode") {
        std::lock_guard guard(mutex_);
        const auto it=thread_modes_.find(teb);
        const auto previous=it==thread_modes_.end() ? error_mode_.load() : it->second;
        if (name=="GetThreadErrorMode") return previous;
        const auto mode=static_cast<unsigned>(c.arg(0));
        if (mode & ~0x8003u) { c.error(87); return 0; }
        if (c.arg(1)) m.write(c.arg(1),previous);
        thread_modes_[teb]=mode;
        return 1;
    }
    if (name == "GetErrorMode") return error_mode_.load();
    if (name == "SetErrorMode") {
        // Process-local guest policy. SEM_NOALIGNMENTFAULTEXCEPT is sticky.
        auto previous = error_mode_.load();
        while (!error_mode_.compare_exchange_weak(previous,
            (static_cast<unsigned>(c.arg(0)) & 0x8007u) | (previous & 4u))) {}
        return previous;
    }
    if (name == "GetUserProfileDirectoryW" || name == "GetUserProfileDirectoryA") {
        std::lock_guard lock(mutex_);
        const auto it = tokens_.find(c.arg(0));
        if (it == tokens_.end()) return fail(6);
        if (!(it->second & 8)) return fail(5); // TOKEN_QUERY
        if (!c.arg(2)) return fail(87);
        constexpr char16_t wide[] = u"C:\\Users\\Transmute";
        constexpr char narrow[] = "C:\\Users\\Transmute";
        constexpr unsigned required = std::size(wide);
        static_assert(required == std::size(narrow));
        const auto capacity = m.read<unsigned>(c.arg(2));
        m.write<unsigned>(c.arg(2),required);
        if (!c.arg(1) || capacity < required) return fail(122);
        if (name.back() == 'W') m.write(c.arg(1),wide,sizeof(wide));
        else m.write(c.arg(1),narrow,sizeof(narrow));
        return 1;
    }
    if (name == "EncodePointer" || name == "DecodePointer") return c.arg(0) ^ pointer_cookie_;
    if (name == "IsDebuggerPresent") return 0;
    if (name == "InitializeSListHead" || name == "QueryDepthSList" ||
        name == "InterlockedPushEntrySList" || name == "InterlockedPopEntrySList" ||
        name == "InterlockedFlushSList" || name == "InterlockedPushListSListEx") {
        // The aligned Win64 head carries a depth and sequence number beside
        // a 16-byte-aligned first entry. Serialize native list operations.
        const auto p = c.arg(0);
        std::lock_guard lock(mutex_);
        if (name == "InitializeSListHead") {
            m.write(p,std::array<Va,2>{});
            return 0;
        }
        auto head = m.read<std::array<Va,2>>(p);
        auto count = static_cast<std::uint16_t>(head[0]);
        if (name == "QueryDepthSList") return count;
        const auto first = head[1] & ~Va{15};
        if (name == "InterlockedPushEntrySList") {
            m.write(c.arg(1),first);
            head[1] = c.arg(1);
            ++count;
        } else if (name == "InterlockedPushListSListEx") { // (head, first, last, count)
            m.write(c.arg(2),first);
            head[1] = c.arg(1);
            count = std::uint16_t(count+c.arg(3));
        } else if (first) {
            // A pop counts down from whatever depth the list was given.
            const bool flush = name == "InterlockedFlushSList";
            head[1] = flush ? 0 : m.read<Va>(first);
            count = flush ? 0 : count-1;
        } else return 0;
        head[0] = ((head[0] + 65536) & ~Va{65535}) | count;
        m.write(p,head);
        return first;
    }
    if (name == "SystemFunction036" || name == "RtlGenRandom") {
        std::array<unsigned char,4096> bytes;
        const unsigned n = c.arg(1);
        for (unsigned done=0; done<n;) {
            const auto part = std::min<unsigned>(bytes.size(),n-done);
            arc4random_buf(bytes.data(),part);
            m.write(c.arg(0)+done,bytes.data(),part);
            done += part;
        }
        return 1;
    }
    // Process tokens describe a single ordinary, non-elevated guest user.
    // They never grant capabilities on the host.
    if (name == "AllocateAndInitializeSid") {
        const auto count=static_cast<std::uint8_t>(c.arg(1));
        if (count>8 || !c.arg(0) || !c.arg(10)) return fail(87);
        const auto authority=m.read<std::array<std::uint8_t,6>>(c.arg(0));
        const auto sid=vm_.allocate(8+count*4);
        if (!sid) return fail(8);
        m.write<std::uint8_t>(sid,1);
        m.write<std::uint8_t>(sid+1,count);
        m.write(sid+2,authority);
        for (unsigned i=0;i<count;++i) m.write<unsigned>(sid+8+4*i,c.arg(2+i));
        m.write(c.arg(10),sid);
        return 1;
    }
    if (name == "FreeSid") return !c.arg(0) || vm_.release(c.arg(0)) ? 0 : c.arg(0);
    if (name == "GetSidSubAuthorityCount") return c.arg(0)+1;
    if (name == "GetSidSubAuthority") return c.arg(0)+8+4ull*static_cast<unsigned>(c.arg(1));
    if (name == "GetLengthSid" || name == "IsValidSid" || name == "EqualSid" || name == "CheckTokenMembership") {
        const auto sid=c.arg(name=="CheckTokenMembership" ? 1 : 0);
        if (!sid || m.read<std::uint8_t>(sid)!=1 || m.read<std::uint8_t>(sid+1)>15) return fail(1337);
        const auto count=m.read<std::uint8_t>(sid+1);
        if (name=="GetLengthSid") return 8+4*count;
        if (name=="IsValidSid") return 1;
        if (name=="EqualSid") {
            if (!c.arg(1)) return 0;
            for (int i=0;i<8+4*count;++i)
                if (m.read<std::uint8_t>(sid+i)!=m.read<std::uint8_t>(c.arg(1)+i)) return 0;
            return 1;
        }
        if (c.arg(0)) {
            std::lock_guard lock(mutex_);
            if (!tokens_.contains(c.arg(0))) return fail(6);
        }
        Va authority=0;
        for (unsigned i=0;i<6;++i) authority=authority*256+m.read<std::uint8_t>(sid+2+i);
        const auto first=count ? m.read<unsigned>(sid+8) : 0;
        // Everyone, Authenticated Users, Interactive, and BUILTIN\\Users;
        // BUILTIN\\Administrators too for an elevated process.
        const bool member=(count==1 && ((authority==1 && !first) ||
            (authority==5 && (first==11 || first==4)))) ||
            (authority==5 && count==2 && first==32 && (m.read<unsigned>(sid+12)==545 ||
                (elevated_ && m.read<unsigned>(sid+12)==544)));
        m.write<unsigned>(c.arg(2),member);
        return 1;
    }
    if (name == "OpenProcessToken") {
        if (c.arg(0) != ~Va{}) return fail(6);
        std::lock_guard lock(mutex_);
        if (next_token_ == 0x70000) return fail(4);
        // Generic rights and MAXIMUM_ALLOWED become the token's own rights.
        auto access = static_cast<unsigned>(c.arg(1));
        constexpr unsigned everything = 0xf01ff;
        if (access & 0x12000000) access |= everything;
        if (access & 0x80000000) access |= 0x20008; // TOKEN_READ
        if (access & 0x40000000) access |= 0x200e0; // TOKEN_WRITE
        if (access & 0x20000000) access |= 0x20000; // TOKEN_EXECUTE
        m.write(c.arg(2),next_token_);
        tokens_.emplace(next_token_++,access & ~0xf2000000u);
        return 1;
    }
    if (name == "DuplicateToken" || name == "DuplicateTokenEx") {
        const bool extended = name == "DuplicateTokenEx";
        const auto output = c.arg(extended ? 5 : 2);
        std::lock_guard lock(mutex_);
        const auto it = tokens_.find(c.arg(0));
        if (it == tokens_.end()) return fail(6);
        if (!(it->second & 2)) return fail(5); // TOKEN_DUPLICATE
        if (!output) return fail(87);
        if (next_token_ == 0x70000) return fail(4);
        // DuplicateToken grants TOKEN_IMPERSONATE | TOKEN_QUERY.
        auto access = extended ? static_cast<unsigned>(c.arg(1)) : 0xcu;
        if (extended && (!access || (access & 0x02000000))) access = it->second;
        m.write(output,next_token_);
        tokens_.emplace(next_token_++,access);
        return 1;
    }
    if (name == "ImpersonateSelf") {
        std::lock_guard lock(mutex_);
        impersonating_.insert(c.thread_id());
        return 1;
    }
    if (name == "RevertToSelf") {
        std::lock_guard lock(mutex_);
        impersonating_.erase(c.thread_id());
        return 1;
    }
    if (name == "OpenThreadToken") {
        if (c.arg(0) != ~Va{1}) return fail(6); // GetCurrentThread() pseudo handle only
        std::lock_guard lock(mutex_);
        if (!impersonating_.contains(c.thread_id())) return fail(1008); // ERROR_NO_TOKEN
        if (!c.arg(3)) return fail(998);
        if (next_token_ == 0x70000) return fail(4);
        m.write(c.arg(3),next_token_);
        tokens_.emplace(next_token_++,static_cast<unsigned>(c.arg(1)));
        return 1;
    }
    if (name == "MapGenericMask") {
        if (!c.arg(0) || !c.arg(1)) return 0;
        auto mask = m.read<unsigned>(c.arg(0));
        for (unsigned bit = 0; bit < 4; ++bit)
            if (mask & (0x80000000u >> bit)) mask |= m.read<unsigned>(c.arg(1) + 4*bit);
        m.write<unsigned>(c.arg(0),mask & 0x0fffffffu);
        return 0;
    }
    if (name == "CloseHandle" && c.arg(0) >= 0x60000 && c.arg(0) < 0x70000) {
        std::lock_guard lock(mutex_);
        default_dacls_.erase(c.arg(0));
        return tokens_.erase(c.arg(0)) ? 1 : fail(6);
    }
    if (name == "AdjustTokenPrivileges" || name == "GetTokenInformation") {
        std::lock_guard lock(mutex_);
        auto it = tokens_.find(c.arg(0));
        if (it == tokens_.end()) return fail(6);
        if (name == "GetTokenInformation") {
            if (!(it->second & 8)) return fail(5);
            if (c.arg(1)==25) { // TokenIntegrityLevel, mandatory medium (S-1-16-8192)
                m.write<unsigned>(c.arg(4),28);
                if (static_cast<unsigned>(c.arg(3))<28 || !c.arg(2)) return fail(122);
                const auto p=c.arg(2);
                m.write(p,std::array<Va,2>{p+16,0x20});
                m.write(p+16,std::array<std::uint8_t,8>{1,1,0,0,0,0,0,16});
                m.write<unsigned>(p+24,8192);
                return 1;
            }
            const auto cls = static_cast<unsigned>(c.arg(1));
            const auto out = c.arg(2);
            const auto capacity = static_cast<unsigned>(c.arg(3));
            // A fixed-size header followed by SIDs. Pointers refer into
            // the caller's buffer, as on Windows.
            auto sids_result = [&](unsigned header, std::vector<std::vector<std::uint8_t>> list,
                                   auto&& fill) -> Va {
                unsigned size = header;
                for (const auto& sid : list) size += static_cast<unsigned>(sid.size());
                m.write<unsigned>(c.arg(4),size);
                if (capacity < size || !out) return fail(122);
                Va at = out+header;
                std::vector<Va> places;
                for (const auto& sid : list) {
                    m.write(at,sid.data(),sid.size());
                    places.push_back(at);
                    at += sid.size();
                }
                fill(places);
                return 1;
            };
            const std::vector<std::uint8_t> user(sids::user.begin(),sids::user.end());
            const std::vector<std::uint8_t> none(sids::none.begin(),sids::none.end());
            if (cls == 1) // TokenUser: SID_AND_ATTRIBUTES
                return sids_result(16,{user},[&](auto& p) { m.write(out,std::array<Va,2>{p[0],0}); });
            if (cls == 4 || cls == 5) // TokenOwner, TokenPrimaryGroup
                return sids_result(8,{cls == 4 ? user : none},[&](auto& p) { m.write<Va>(out,p[0]); });
            if (cls == 6) { // TokenDefaultDacl: the user and SYSTEM, full access
                std::vector<std::uint8_t> acl{2,0,64,0,2,0,0,0, 0,0,36,0,0,0,0,0x10};
                acl.insert(acl.end(),user.begin(),user.end());
                acl.insert(acl.end(),{0,0,20,0,0,0,0,0x10,1,1,0,0,0,0,0,5,18,0,0,0});
                if (const auto set = default_dacls_.find(c.arg(0)); set != default_dacls_.end()) acl = set->second;
                return sids_result(8,{acl},[&](auto& p) { m.write<Va>(out,acl.empty() ? 0 : p[0]); });
            }
            if (cls == 2) { // TokenGroups: None, Everyone, Users, Interactive, Authenticated Users
                std::vector<std::vector<std::uint8_t>> groups{none,{1,1,0,0,0,0,0,1,0,0,0,0},
                    {1,2,0,0,0,0,0,5,32,0,0,0,0x21,2,0,0},{1,1,0,0,0,0,0,5,4,0,0,0},
                    {1,1,0,0,0,0,0,5,11,0,0,0}};
                if (elevated_) groups.push_back({1,2,0,0,0,0,0,5,32,0,0,0,0x20,2,0,0}); // BUILTIN\\Administrators
                const unsigned count = static_cast<unsigned>(groups.size());
                return sids_result(8+16*count,groups,[&](auto& p) {
                    m.write<Va>(out,count);
                    for (unsigned i = 0; i < count; ++i) m.write(out+8+16*i,std::array<Va,2>{p[i],7});
                });
            }
            if (cls == 10) { // TokenStatistics
                m.write<unsigned>(c.arg(4),56);
                if (capacity < 56 || !out) return fail(122);
                std::array<std::uint8_t,56> stats{};
                auto put = [&](unsigned at, std::uint32_t v) { std::memcpy(stats.data()+at,&v,4); };
                put(0,static_cast<std::uint32_t>(c.arg(0))); // TokenId
                put(8,sids::logon_id);                       // AuthenticationId
                put(16,0xffffffffu); put(20,0x7fffffffu);    // ExpirationTime: never
                put(24,1);                                   // TokenPrimary
                put(32,4096); put(36,4096);                  // DynamicCharged/Available
                put(40,elevated_ ? 6 : 5);                   // GroupCount, as TokenGroups
                put(48,1);                                   // ModifiedId
                m.write(out,stats.data(),stats.size());
                return 1;
            }
            if (cls == 8 || cls == 12) { // TokenType (TokenPrimary), TokenSessionId
                m.write<unsigned>(c.arg(4),4);
                if (capacity < 4) return fail(122);
                m.write<unsigned>(out,1);
                return 1;
            }
            // TokenElevationType (18) and TokenElevation (20): Default and
            // not elevated, or Full and elevated after manifest consent.
            if (c.arg(1) != 18 && c.arg(1) != 20) return fail(87);
            m.write<unsigned>(c.arg(4),4);
            if (c.arg(3) < 4) return fail(122);
            m.write<unsigned>(c.arg(2),c.arg(1) == 18 ? (elevated_ ? 2u : 1u) : unsigned(elevated_.load()));
            return 1;
        }
        if (!(it->second & 0x20) || (c.arg(4) && !(it->second & 8))) return fail(5);
        if (c.arg(4)) {
            if (c.arg(5)) m.write<unsigned>(c.arg(5),4);
            if (c.arg(3) < 4) return fail(122);
            m.write<unsigned>(c.arg(4),0);
        }
        if (!c.arg(1) && !c.arg(2)) return fail(87);
        c.error(!c.arg(1) && m.read<unsigned>(c.arg(2)) ? 1300 : 0); // ERROR_NOT_ALL_ASSIGNED
        return 1;
    }
    if (name == "IsProcessorFeaturePresent") return processor_feature(static_cast<unsigned>(c.arg(0)));
    // No Authenticode trust provider is registered. Never report success
    // for an unchecked file or display a host trust dialog.
    if (name == "WinVerifyTrust") return 0x800b0001u; // TRUST_E_PROVIDER_UNKNOWN
    if (name == "IsDestinationReachableW") {
        // No QoC probe of remote destinations is made.
        return fail(0);
    }
    if (name == "MulDiv") {
        const std::int64_t a=static_cast<int>(c.arg(0)), b=static_cast<int>(c.arg(1));
        const std::int64_t divisor=static_cast<int>(c.arg(2));
        if (!divisor) return UINT32_MAX;
        const auto result=(std::abs(a*b)+std::abs(divisor)/2)/std::abs(divisor);
        if (result>INT32_MAX) return UINT32_MAX;
        return static_cast<unsigned>(((a*b<0)!=(divisor<0)) ? -result : result);
    }
    if (name == "GetProductInfo") {
        if (static_cast<unsigned>(c.arg(0))<6 || !c.arg(4)) return fail(87);
        m.write<unsigned>(c.arg(4),0x30); // PRODUCT_PROFESSIONAL in the Windows 10 guest profile
        return 1;
    }
    if (name == "GetVersion") return (build << 16) | 10u;
    if (name == "GetVersionExW" || name == "GetVersionExA" || name == "RtlGetVersion") {
        const auto p = c.arg(0);
        const auto n = m.read<unsigned>(p);
        const auto min = name.ends_with('A') ? 148u : 276u;
        if (n != min && n != min+8)
            return name == "RtlGetVersion" ? 0xc000000du : fail(87);
        std::array<unsigned char,284> zero{};
        m.write(p,zero.data(),n);
        m.write(p,std::array<unsigned,5>{n,10,0,build,2});
        if (n > min) m.write<std::uint8_t>(p+min+6,1);
        return name != "RtlGetVersion";
    }
    if (name == "GetSystemInfo" || name == "GetNativeSystemInfo") {
        // The AMD64 guest sees eight logical processors and a 4 KiB page.
        const auto p = c.arg(0);
        m.write(p,std::array<Va,6>{9 | (page_size<<32),0x10000,address_max,0xff,
                                   8 | (Va{8664}<<32),0x10000 | (Va{6}<<32)});
        return 0;
    }
    if (name == "GetSystemTimeAsFileTime" || name == "GetSystemTimePreciseAsFileTime") {
        m.write(c.arg(0),timestamp());
        return 0;
    }
    if (name == "QueryPerformanceFrequency" || name == "QueryPerformanceCounter") {
        m.write<Va>(c.arg(0),name == "QueryPerformanceFrequency" ? 1000000000 :
                    duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
        return 1;
    }
    if (name == "GetTickCount" || name == "GetTickCount64" || name == "timeGetTime") {
        const auto ms = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
        return name == "GetTickCount64" ? Va(ms) : static_cast<unsigned>(ms);
    }
    if (name == "GlobalMemoryStatus") {
        // MEMORYSTATUS: two DWORDs and six SIZE_T counters. There is no
        // failure return; the call fills dwLength itself.
        const auto p = c.arg(0);
        const auto metrics = host::metrics();
        const Va total = metrics.total, free = std::min(metrics.total,metrics.available);
        const Va load = total ? 100 - 100 * free / total : 0;
        const Va limit = host::commit_limit(), used = total - free;
        constexpr Va user = address_max - 65535;
        m.write(p,std::array<Va,7>{56 | (load<<32),total,free,limit,limit > used ? limit - used : 0,user,user});
        return 0;
    }
    if (name == "GlobalMemoryStatusEx") {
        const auto p = c.arg(0);
        if (!p || m.read<unsigned>(p) != 64) return fail(87);
        const auto metrics = host::metrics();
        if (!metrics.total) return fail(31);
        const Va free = std::min(metrics.total,metrics.available);
        const Va load = 100 - 100 * free / metrics.total;
        // The "page file" is what can be committed, memory included.
        const Va limit = host::commit_limit(), used = metrics.total - free;
        constexpr Va user = address_max - 65535;
        m.write(p,std::array<Va,8>{64 | (load<<32),metrics.total,free,limit,limit > used ? limit - used : 0,user,user,0});
        return 1;
    }
    if (name == "GetProcessAffinityMask" || name == "SetProcessAffinityMask" ||
        name == "GetProcessTimes") {
        if (c.arg(0) != ~Va{}) return fail(6);
        if (name == "GetProcessAffinityMask") {
            m.write(c.arg(1),affinity_.load());
            m.write<Va>(c.arg(2),0xff);
        } else if (name == "SetProcessAffinityMask") {
            if (!c.arg(1) || (c.arg(1)&~Va{0xff})) return fail(87);
            affinity_ = c.arg(1);
        } else {
            const auto used = host::metrics();
            m.write(c.arg(1),created_);
            m.write<Va>(c.arg(2),0);
            m.write(c.arg(3),used.kernel_100ns);
            m.write(c.arg(4),used.user_100ns);
        }
        return 1;
    }
    if (name == "GetACP" || name == "GetOEMCP") return 65001;
    if (name == "SetConsoleCtrlHandler") {
        std::lock_guard lock(mutex_);
        const auto fn = c.arg(0);
        const bool add = static_cast<unsigned>(c.arg(1)) != 0;
        if (!fn) ignore_ctrl_c_ = add;
        else if (add) console_handlers_.push_back(fn);
        else {
            auto pos = std::find(console_handlers_.rbegin(),console_handlers_.rend(),fn);
            if (pos == console_handlers_.rend()) return fail(87);
            console_handlers_.erase(std::prev(pos.base()));
        }
        return 1;
    }
    return std::nullopt;
}

std::optional<std::vector<Va>> Platform::console_handlers(unsigned event) {
    std::lock_guard lock(mutex_);
    if (event == 0 && ignore_ctrl_c_) return std::nullopt;
    return std::vector<Va>(console_handlers_.rbegin(),console_handlers_.rend());
}

} // namespace transmute::win64
