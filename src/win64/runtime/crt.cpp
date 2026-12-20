#include "win64/runtime/runtime.hpp"
#include "win64/runtime/format.hpp"

#include "win64/runtime/crt_math.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <thread>
#include <cstdio>
#include <cstring>

namespace transmute::win64 {

Va Runtime::crt_data(std::string_view name) {
    if (name != "_iob" && name != "_fmode" && name != "_commode" && name != "__initenv" &&
        name != "__winitenv" && name != "_environ" && name != "_wenviron" &&
        name != "_acmdln" && name != "_wcmdln" && name != "_HUGE") return 0;
    std::lock_guard lock(crt_mutex_);
    auto& data = crt_data_[std::string(name)];
    if (!data) {
        data = vm_.allocate(name == "_iob" ? 48*20 : 8,true);
        if (!data) throw std::runtime_error("CRT data allocation failed");
        // The IAT entry names a writable pointer variable. Its initial
        // value is the guest address of the complete command line.
        if (name == "_acmdln") memory_.write(data,command_a_);
        if (name == "_wcmdln") memory_.write(data,command_w_);
        if (name == "_HUGE") memory_.write(data,std::numeric_limits<double>::infinity());
        if (name == "_iob") {
            for (unsigned i=0; i<3; ++i) {
                memory_.write<unsigned>(data+48*i+24,i == 0 ? 1 : 2);
                memory_.write<unsigned>(data+48*i+28,i);
            }
        }
    }
    return data;
}

std::optional<Va> Runtime::crt_api(std::string_view name, Call& c, GuestThread& t) {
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
    if (name == "strlen" || name == "lstrlenA") return c.narrow(c.arg(0),1<<24).size();
    if (name == "wcslen" || name == "lstrlenW") return c.wide(c.arg(0),1<<23).size();
    if (name == "strcmp") return static_cast<unsigned>(c.narrow(c.arg(0)).compare(c.narrow(c.arg(1))));
    if (name == "wcscmp") return static_cast<unsigned>(c.wide(c.arg(0)).compare(c.wide(c.arg(1))));
    if (name == "wcsstr") {
        auto at = c.wide(c.arg(0)).find(c.wide(c.arg(1)));
        return at == std::u16string::npos ? 0 : c.arg(0)+2*at;
    }
    if (name == "_Thrd_id") return memory_.read<unsigned>(t.cpu.gs_base+0x48);
    if (name == "_Thrd_hardware_concurrency") return 8; // Same virtual CPUs as GetSystemInfo.
    if (name == "_Thrd_yield") { std::this_thread::yield(); return 0; }
    if (name == "_Query_perf_frequency") return 1'000'000'000;
    if (name == "_Query_perf_counter")
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    if (name == "__set_app_type") { app_type_ = static_cast<unsigned>(c.arg(0)); return 0; }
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
    if (name == "_onexit" || name == "atexit") {
        std::lock_guard lock(crt_mutex_);
        on_exit_.push_back(c.arg(0));
        return name == "_onexit" ? c.arg(0) : 0;
    }
    if (name == "_cexit" || name == "_c_exit") {
        if (name == "_cexit") crt_exit(t);
        return 0;
    }
    if (name == "_isatty") return 0;
    if (name == "_get_osfhandle") return c.arg(0) < 3 ? 0x100+c.arg(0) : ~Va{};
    if (name == "printf" || name == "puts") {
        auto text = name == "printf" ? format_guest(c,c.arg(0),1) : c.narrow(c.arg(0)) + "\n";
        return std::fwrite(text.data(),1,text.size(),stdout) == text.size() ? text.size() : ~Va{};
    }
    if (name == "fflush" || name == "fputc" || name == "fputs" || name == "fgetc") {
        const auto stream = c.arg(name == "fflush" || name == "fgetc" ? 0 : 1);
        const auto iob = crt_data("_iob");
        auto* file = stream == iob+96 ? stderr : stdout;
        if (name == "fflush") return static_cast<unsigned>(std::fflush(file));
        if (stream < iob || stream > iob+96 || (stream-iob)%48) return ~Va{};
        if (name == "fgetc") return ~Va{}; // no input redirected
        if (name == "fputc") return static_cast<unsigned>(std::fputc(static_cast<unsigned char>(c.arg(0)),file));
        return static_cast<unsigned>(std::fputs(c.narrow(c.arg(0),1<<24).c_str(),file));
    }
    if (!name.empty() && (name.front()=='_' || (name.front()>='a' && name.front()<='z')))
        return crt::math(name,c,t);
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
}

} // namespace transmute::win64
