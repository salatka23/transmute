#include "win64/runtime/runtime.hpp"

#include "win64/runtime/crt_math.hpp"
#include "win64/runtime/crt_strings.hpp"
#include "win64/runtime/crt_numbers.hpp"
#include "win64/runtime/crt_ctype.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <thread>
#include <cstring>

namespace transmute::win64 {

namespace {

// MS x64 RTTI stores a raw, decorated name after the cached pointer. Keep
// unknown template and pointer encodings intact until their grammar is
// supported.
std::string type_label(std::string_view raw) {
    constexpr std::pair<std::string_view,std::string_view> simple[]{
        {".X","void"},{".D","char"},{".C","signed char"},{".E","unsigned char"},
        {".F","short"},{".G","unsigned short"},{".H","int"},{".I","unsigned int"},
        {".J","long"},{".K","unsigned long"},{".M","float"},{".N","double"},
        {"._J","__int64"},{"._K","unsigned __int64"},{"._N","bool"},{"._W","wchar_t"}
    };
    for (auto [code,text]:simple) if (raw==code) return std::string(text);
    if (!raw.starts_with(".?A") || !raw.ends_with("@@") || raw.size()<7) return std::string(raw);
    std::string out;
    switch (raw[3]) {
    case 'U': out="struct "; break;
    case 'V': out="class "; break;
    case 'T': out="union "; break;
    default: return std::string(raw);
    }
    auto parts=raw.substr(4,raw.size()-6);
    if (parts.find_first_of("?$")!=parts.npos) return std::string(raw);
    while (!parts.empty()) {
        auto sep=parts.find_last_of('@');
        if (sep==parts.npos) { out+=parts; break; }
        if (!sep || sep+1==parts.size()) return std::string(raw);
        out+=parts.substr(sep+1);
        out+="::";
        parts=parts.substr(0,sep);
    }
    return out;
}

std::string name_group(Va list) {
    return "rtti."+std::to_string(list)+".";
}
} // namespace

bool Runtime::is_crt_data(std::string_view name) {
    if (crt::Time::is_data(name)) return true;
    constexpr std::string_view exports[]{
        "_iob","_fmode","_commode","__initenv","__winitenv","_environ","_wenviron",
        "__argc","__argv","__wargv","_acmdln","_wcmdln","_pgmptr","_wpgmptr","_HUGE","__pioinfo","_sys_nerr","_sys_errlist",
        "__mb_cur_max","_mbctype"
    };
    return std::ranges::find(exports,name) != std::end(exports);
}

Va Runtime::crt_data(std::string_view name) {
    if (!is_crt_data(name)) return 0;
    if (crt::Time::is_data(name)) return crt_time_.data(memory_,name);
    if (name == "_sys_nerr" || name == "_sys_errlist")
        return streams_.error_table(memory_,name=="_sys_nerr");
    if (name == "__pioinfo") return streams_.descriptor_table(memory_);
    std::lock_guard lock(crt_mutex_);
    auto& data = crt_data_[std::string(name)];
    if (!data) {
        data = vm_.allocate(name == "_iob" ? 48*20 : name == "_mbctype" ? 257 : 8,true);
        if (!data) throw std::runtime_error("CRT data allocation failed");
        // The IAT entry names a writable pointer variable. Its initial
        // value is the guest address of the complete command line.
        if (name == "_acmdln") memory_.write(data,command_a_);
        if (name == "_wcmdln") memory_.write(data,command_w_);
        if (name == "_pgmptr") memory_.write(data,process_strings+0x20000);
        if (name == "_wpgmptr") memory_.write(data,process_strings+0x30000);
        if (name == "_HUGE") memory_.write(data,std::numeric_limits<double>::infinity());
        if (name == "__mb_cur_max") memory_.write<unsigned>(data,1);
        if (name == "_mbctype") // letters only until _setmbcp selects a double-byte code page
            for (unsigned i = 0; i < 26; ++i) {
                memory_.write<char>(data+1+'A'+i,0x10);
                memory_.write<char>(data+1+'a'+i,0x20);
            }
        if (name == "_iob") {
            for (unsigned i=0; i<3; ++i) {
                memory_.write<unsigned>(data+48*i+24,i == 0 ? 1 : 2);
                memory_.write<unsigned>(data+48*i+28,i);
            }
        }
    }
    return data;
}

std::optional<Va> Runtime::crt_api(std::string_view name, Call& c, GuestThread& t, std::string_view owner) {
    if (name=="rand" || name=="srand") {
        std::lock_guard lock(crt_mutex_);
        auto& sequences=crt_random_.try_emplace(t.cpu.gs_base,std::array<std::uint32_t,3>{1,1,1}).first->second;
        auto& state=sequences[owner=="msvcrt.dll" ? 0 : owner=="msvcr120.dll" ? 1 : 2];
        if (name=="srand") { state=static_cast<std::uint32_t>(c.arg(0)); return 0; }
        // The deterministic 15-bit Microsoft CRT sequence is only for
        // guest rand(). System random APIs have a separate host backend.
        state=state*214013u + 2531011u;
        return (state>>16)&32767u;
    }
    if (crt::Time::supports(name)) return crt_time_.dispatch(name,c,streams_,t.cpu.gs_base);
    if (crt::Locale::supports(name)) return crt_locale_.dispatch(name,c,streams_,t.cpu.gs_base);
    if (name=="__std_terminate" || name=="?terminate@@YAXXZ") name="terminate";
    if (crt::Signals::supports(name)) return signals_.dispatch(name,c,t,streams_);
    if (name=="__std_exception_copy" || name=="__std_exception_destroy") {
        // The ABI passes a pointer to the message fields following the
        // object's vtable. Literals are borrowed. Owned strings are cloned.
        const auto src=c.arg(0);
        const auto dst=name=="__std_exception_copy" ? c.arg(1) : src;
        auto text=memory_.read<Va>(src);
        bool owned=memory_.read<unsigned char>(src+8)!=0;
        memory_.check_write(dst,9);
        if (name=="__std_exception_destroy") {
            if (owned && text) vm_.release(text);
            text=0;
            owned=false;
        } else if (src==dst) {
            return 0;
        } else if (owned && text) {
            const auto bytes=c.narrow(text,1u<<24);
            text=vm_.allocate(bytes.size()+1,false);
            if (text) memory_.write(text,bytes.c_str(),bytes.size()+1);
            else owned=false;
        } else owned=false;
        memory_.write(dst,text);
        memory_.write<unsigned char>(dst+8,owned);
        return 0;
    }
    if (name == "memcpy" || name == "memmove" || name == "memset" || name == "memcmp") {
        const auto dst = c.arg(0), src = c.arg(1), n = c.arg(2);
        // Keep host scratch bounded even on large guest transfers. Copy
        // backward for overlapping memmove ranges, like the Win64 CRT.
        std::array<unsigned char,16384> data, other;
        const bool backward = name == "memmove" && dst > src && dst-src < n;
        for (Va done=0; done<n;) {
            const auto part = std::min<Va>(n-done,data.size());
            const auto offset = backward ? n-done-part : done;
            if (name == "memset") std::memset(data.data(),static_cast<int>(src),part);
            else memory_.read(src+offset,data.data(),part);
            if (name == "memcmp") {
                memory_.read(dst+offset,other.data(),part);
                auto diff = std::memcmp(other.data(),data.data(),part);
                if (diff) return static_cast<unsigned>(diff);
            } else memory_.write(dst+offset,data.data(),part);
            done += part;
        }
        return name == "memcmp" ? 0 : dst;
    }
    if ((owner=="ucrtbase.dll" || c.legacy_crt) && name.ends_with("_s"))
        if (auto value=crt::checked_strings(name,c,streams_,t.cpu.gs_base)) return value;
    if (name == "strlen" || name == "lstrlenA") return c.narrow(c.arg(0),1<<24).size();
    if (name == "wcslen" || name == "lstrlenW") return c.wide(c.arg(0),1<<23).size();
    if (name.ends_with("icmp") && (!c.arg(0) || !c.arg(1) || (name == "_strnicmp" && c.arg(2) >> 31))) {
        memory_.write<unsigned>(*streams_.dispatch("_errno",c,t.cpu.gs_base),22); // EINVAL
        crt_extra_api("_invalid_parameter_noinfo",c,t,owner);
        return 0x7fffffff; // _NLSCMPERROR
    }
    if (!name.empty() && (name.front()=='_' || name.front()=='m' || name.front()=='s' || name.front()=='w'))
        if (auto value=crt::strings(name,c,vm_)) return value;
    if (!name.empty() && (name.front()=='_' || name.front()=='a' || name.front()=='s' || name.front()=='w'))
        if (auto value=crt::numbers(name,c,streams_,t.cpu.gs_base)) return value;
    if (!name.empty() && (name.front()=='_' || name.front()=='i' || name.front()=='t' || name.front()=='w') &&
        crt::ctype_export(name))
        if (auto value=crt::ctype(name,c,!crt_locale_.unicode_ctype(t.cpu.gs_base))) return value;
    if (name == "_Thrd_id") return memory_.read<unsigned>(t.cpu.gs_base+0x48);
    if (name == "_Thrd_hardware_concurrency") return 8; // Same virtual CPUs as GetSystemInfo.
    if (name == "_Thrd_yield") { std::this_thread::yield(); return 0; }
    if (name == "_Query_perf_frequency") return 1'000'000'000;
    if (name == "_Query_perf_counter")
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    if (name=="_malloc_crt" || name=="_calloc_crt")
        return vm_.dispatch(name=="_malloc_crt" ? "malloc" : "calloc",c);
    if (name=="_lock" || name=="_unlock") {
        // Numbered CRT locks are recursive, independent of the loader lock.
        auto index=static_cast<unsigned>(c.arg(0));
        if (index>4095) throw std::runtime_error("invalid CRT lock number");
        std::array<Va,1> key{};
        Call request(memory_,key);
        {
            std::lock_guard lock(crt_mutex_);
            auto& address=crt_data_["lock."+std::to_string(index)];
            if (!address) {
                key[0]=vm_.allocate(40,true);
                if (!key[0] || !threads_.dispatch("InitializeCriticalSection",request).value_or(0))
                    throw std::runtime_error("CRT lock allocation failed");
                address=key[0];
            }
            key[0]=address;
        }
        threads_.dispatch(name=="_lock" ? "EnterCriticalSection" : "LeaveCriticalSection",request);
        // Once the process is exiting only the exiting thread runs guest
        // code (DLL detach, atexit), and thread services report
        // ERROR_OPERATION_ABORTED. The numbered locks are uncontended then.
        if (request.error() == 995) return 0;
        if (request.error())
            throw std::runtime_error("invalid CRT lock operation " + std::string(name) + "(" + std::to_string(index) +
                                     "): error " + std::to_string(request.error()));
        return 0;
    }
    if (name=="_initialize_onexit_table" || name=="_register_onexit_function" || name=="_execute_onexit_table") {
        const auto address=c.arg(0);
        if (!address) return UINT32_MAX;
        struct Table { Va begin{},next{},end{}; };
        static_assert(sizeof(Table)==24);
        for (;;) {
            Va fn;
            {
                std::lock_guard lock(crt_mutex_);
                if (name=="_initialize_onexit_table") {
                    memory_.write(address,Table{});
                    return 0;
                }
                auto table=memory_.read<Table>(address);
                constexpr Va limit=65536*sizeof(Va);
                auto size=table.begin ? vm_.allocation_size(table.begin) : 0;
                if (size==~Va{} || table.next<table.begin || table.next>table.end ||
                    table.end-table.begin>std::min(size,limit) || (table.next-table.begin)%8 ||
                    (table.end-table.begin)%8) return UINT32_MAX;
                if (name=="_register_onexit_function") {
                    if (!c.arg(1)) return UINT32_MAX;
                    if (table.next==table.end) {
                        auto used=table.next-table.begin;
                        if (used==limit) return UINT32_MAX;
                        auto bytes=std::min(limit,std::max<Va>(256,used*2));
                        auto base=vm_.resize(table.begin,bytes);
                        if (!base) return UINT32_MAX;
                        table={base,base+used,base+bytes};
                    }
                    memory_.write(table.next,c.arg(1));
                    table.next+=8;
                    memory_.write(address,table);
                    return 0;
                }
                if (table.next==table.begin) {
                    memory_.write(address,Table{});
                    if (table.begin) vm_.release(table.begin);
                    return 0;
                }
                table.next-=8;
                fn=memory_.read<Va>(table.next);
                memory_.write(address,table);
            }
            // Guest callbacks may register another function or run a second
            // module's table. Reload the descriptor after every callback.
            if (fn) c.callback(fn,{});
            if (t.exited) return 0;
        }
    }
    if (name=="_initialize_narrow_environment" || name=="_initialize_wide_environment" ||
        name=="_get_initial_narrow_environment" || name=="_get_initial_wide_environment") {
        std::lock_guard lock(crt_mutex_);
        const bool wide=name.find("wide")!=name.npos;
        auto initial=crt_data(wide ? "__winitenv" : "__initenv");
        auto array=memory_.read<Va>(initial);
        if (!array) {
            array=env_.crt_array(wide);
            if (!array) return name.starts_with("_get") ? 0 : 12;
            memory_.write(initial,array);
            memory_.write(crt_data(wide ? "_wenviron" : "_environ"),array);
        }
        return name.starts_with("_get") ? array : 0;
    }
    if (name=="__p___argc" || name=="__p___argv" || name=="__p___wargv")
        return crt_data(name.substr(4));
    if (name=="_configure_narrow_argv" || name=="_configure_wide_argv") {
        const unsigned mode=c.arg(0);
        if (!mode) return 0;
        if (mode>2) return 22;
        std::lock_guard lock(crt_mutex_);
        const bool wide=name=="_configure_wide_argv";
        auto argv=crt_data(wide ? "__wargv" : "__argv");
        if (memory_.read<Va>(argv)) return 0;
        const std::array<Va,4> outputs{crt_data("__argc"),argv,crt_data(wide ? "_wenviron" : "_environ"),
                                       mode==2 ? Va{1} : Va{0}};
        Call prepare(memory_,outputs);
        return crt_api(wide ? "__wgetmainargs" : "__getmainargs",prepare,t,owner).value() ? 12 : 0;
    }
    if (name == "__set_app_type" || name == "_set_app_type") { app_type_ = static_cast<unsigned>(c.arg(0)); return 0; }
    if (name == "__setusermatherr") { math_error_ = c.arg(0); return 0; }
    if (name == "_initterm" || name == "_initterm_e") {
        const auto start = c.arg(0), end = c.arg(1);
        if (end < start || end-start > 8*65536 || (end-start)%8) throw std::runtime_error("invalid _initterm range");
        for (auto p = start; p < end && !t.exited; p += 8) {
            const auto fn = memory_.read<Va>(p);
            if (!fn) continue;
            const auto result = c.callback(fn,{});
            if (name == "_initterm_e" && static_cast<unsigned>(result)) return static_cast<unsigned>(result);
        }
        return 0;
    }
    if (name == "__getmainargs" || name == "__wgetmainargs") {
        const bool wide = name == "__wgetmainargs";
        auto args = split_command_line(c.wide(command_w_));
        // _dowildcard / _crt_argv_expanded_arguments: an argument with * or ?
        // that matches directory entries is replaced by the sorted matches.
        // Patterns that match nothing, or are not valid names, stay literal.
        if (c.arg(3) & 1) {
            std::vector<std::u16string> expanded;
            for (std::size_t i=0; i<args.size(); ++i) {
                const auto& arg = args[i];
                if (!i || arg.find_first_of(u"*?") == arg.npos) { expanded.push_back(arg); continue; }
                const auto slash = arg.find_last_of(u"\\/:");
                const auto prefix = slash == arg.npos ? std::u16string{} : arg.substr(0,slash+1);
                std::vector<std::u16string> matches;
                try {
                    for (const auto& entry : files_.find(arg))
                        if (entry.name != u"." && entry.name != u"..") matches.push_back(prefix + entry.name);
                } catch (const std::exception&) {}
                if (matches.empty()) expanded.push_back(arg);
                else expanded.insert(expanded.end(),matches.begin(),matches.end());
            }
            args = std::move(expanded);
        }
        const auto array = vm_.allocate(8*(args.size()+1),true);
        const auto env = env_.crt_array(wide);
        if (!array || !env) return ~Va{};
        for (unsigned i=0; i<args.size(); ++i) {
            const auto ansi = utf8(args[i]);
            const auto length = wide ? 2*(args[i].size()+1) : ansi.size()+1;
            const auto str = vm_.allocate(length);
            if (!str) return ~Va{};
            if (wide) memory_.write(str,args[i].c_str(),length);
            else memory_.write(str,ansi.c_str(),length);
            memory_.write(array+8*i,str);
        }
        memory_.write<unsigned>(c.arg(0),args.size());
        memory_.write(c.arg(1),array);
        memory_.write(c.arg(2),env);
        memory_.write(crt_data(wide ? "_wenviron" : "_environ"),env);
        return 0;
    }
    if (name == "__dllonexit") {
        // This vector belongs to a DLL's guest CRT. That CRT walks the
        // callbacks on detach. They must never join the process exit list.
        std::lock_guard lock(crt_mutex_);
        const auto fn = c.arg(0), first = c.arg(1), last = c.arg(2);
        if (!fn || !first || !last || first == last) return 0;
        auto base = memory_.read<Va>(first);
        const auto end = memory_.read<Va>(last);
        if (end < base || (end-base)%sizeof(Va) || (!base && end)) return 0;
        const auto used = end-base;
        const auto size = base ? vm_.allocation_size(base) : 0;
        constexpr Va limit = 65536 * sizeof(Va);
        if (size == ~Va{} || used > size || used >= limit) return 0;
        if (size-used < sizeof(Va)) {
            const auto grown = vm_.resize(base,std::min(limit,used + 16 * sizeof(Va)));
            if (!grown) return 0;
            base = grown;
        }
        memory_.write(base+used,fn);
        memory_.write(first,base);
        memory_.write(last,base+used+sizeof(Va));
        return fn;
    }
    if (name == "_onexit" || name == "atexit" || name == "_crt_atexit") {
        std::lock_guard lock(crt_mutex_);
        on_exit_.push_back(c.arg(0));
        return name == "_onexit" ? c.arg(0) : 0;
    }
    if (name == "_cexit" || name == "_c_exit") {
        if (name == "_cexit") crt_exit(t);
        return 0;
    }
    if (name=="?raw_name@type_info@@QEBAPEBDXZ") return c.arg(0)+16;
    if (name=="??8type_info@@QEBAHAEBV0@@Z" || name=="??9type_info@@QEBAHAEBV0@@Z" ||
        name=="?before@type_info@@QEBAHAEBV1@@Z") {
        const auto order=c.narrow(c.arg(0)+16).compare(c.narrow(c.arg(1)+16));
        if (name.starts_with("??8")) return order==0;
        if (name.starts_with("??9")) return order!=0;
        return order<0;
    }
    if (name=="??1type_info@@UEAA@XZ" || name=="?name@type_info@@QEBAPEBDXZ") {
        // Old type_info owns a name per descriptor, unlike the modern
        // per-module list. The spare pointer is not proof of ownership.
        const auto key="legacy.rtti."+std::to_string(c.arg(0));
        std::lock_guard lock(crt_mutex_);
        if (name.starts_with("??1")) {
            if (auto entry=crt_data_.extract(key)) {
                if (entry.mapped()) vm_.release(entry.mapped());
            }
            return 0;
        }
        auto& address=crt_data_[key];
        if (!address) {
            const auto label=type_label(c.narrow(c.arg(0)+16));
            address=vm_.allocate(label.size()+1);
            if (!address) return c.arg(0)+16;
            memory_.write(address,label.c_str(),label.size()+1);
        }
        return address;
    }
    if (name=="__std_type_info_compare") {
        if (c.arg(0)==c.arg(1)) return 0;
        const auto first=c.narrow(c.arg(0)+8), second=c.narrow(c.arg(1)+8);
        return static_cast<unsigned>(first.compare(second));
    }
    if (name=="__std_type_info_name") {
        const auto raw=c.narrow(c.arg(0)+8);
        std::lock_guard lock(crt_mutex_);
        auto& address=crt_data_[name_group(c.arg(1))+raw];
        if (!address) {
            auto label=type_label(raw);
            address=vm_.allocate(label.size()+1);
            if (!address) return c.arg(0)+8;
            memory_.write(address,label.c_str(),label.size()+1);
        }
        return address;
    }
    if (name=="__std_type_info_destroy_list" || name=="__clean_type_info_names_internal") {
        // Only release strings that this service allocated for the retiring
        // DLL's list. Never follow pointers from an untrusted guest list.
        const auto prefix=name_group(c.arg(0));
        std::lock_guard lock(crt_mutex_);
        auto it=crt_data_.lower_bound(prefix);
        while (it!=crt_data_.end() && it->first.starts_with(prefix)) {
            if (it->second) vm_.release(it->second);
            it=crt_data_.erase(it);
        }
        return 0;
    }
    if (name=="__iob_func") return crt_data("_iob");
    if (name=="__acrt_iob_func") {
        auto n=static_cast<unsigned>(c.arg(0));
        return n<3 ? crt_data("_iob")+48*n : 0;
    }
    if (name=="_fileno") {
        const auto offset=c.arg(0)-crt_data("_iob");
        return offset<=96 && offset%48==0 ? offset/48 : UINT32_MAX;
    }
    if (name=="getenv" || name=="_wgetenv") {
        if (!c.arg(0)) return 0;
        bool wide=name=="_wgetenv";
        const auto variable=wide ? c.wide(c.arg(0)) : utf16(c.narrow(c.arg(0)));
        if (variable.empty() || variable.find(u'=')!=variable.npos) return 0;
        const auto value=env_.get(variable);
        if (!value) return 0;
        const auto bytes=wide ? std::string{} : utf8(*value);
        auto length=wide ? 2*(value->size()+1) : bytes.size()+1;
        // Storage is private to the prefix. Keep unrelated variables stable
        // across calls, and never pass a host environ pointer to the guest.
        std::lock_guard lock(crt_mutex_);
        auto& data=crt_data_[(wide ? "env.w." : "env.a.")+utf8(fold_case(variable))];
        if (!data || vm_.allocation_size(data)<length) {
            const auto grown=vm_.resize(data,length);
            if (!grown) return 0;
            data=grown;
        }
        if (wide) memory_.write(data,value->c_str(),length);
        else memory_.write(data,bytes.c_str(),length);
        return data;
    }
    if (!name.empty() && (name.front()=='_' || (name.front()>='a' && name.front()<='z')))
        return crt::math(name,c,t,streams_);
    return std::nullopt;
}

void Runtime::crt_exit(GuestThread& t) {
    for (;;) {
        Va fn;
        {
            std::lock_guard lock(crt_mutex_);
            if (on_exit_.empty()) break;
            fn = on_exit_.back();
            on_exit_.pop_back();
        }
        if (fn) t.call(fn,{});
        if (t.exited) break;
    }
    streams_.flush_all();
}

} // namespace transmute::win64
