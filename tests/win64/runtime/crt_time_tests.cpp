#include "win64/abi/call.hpp"
#include "win64/runtime/crt_locale.hpp"
#include "win64/runtime/crt_time.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/streams.hpp"
#include "win64/runtime/vm.hpp"

#include <array>
#include <chrono>
#include <clocale>
#include <cstdio>
#include <filesystem>
#include <string>

using namespace transmute::win64;
namespace fs = std::filesystem;

namespace {
constexpr Va timestamp=0x10000, broken=0x10100, format=0x10200, target=0x10300;
using Fields = std::array<std::int32_t,9>;

struct Scratch {
    fs::path directory;
    explicit Scratch(const fs::path& base)
        : directory(base/("calendar-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        if (!fs::create_directory(directory)) throw std::runtime_error("create test scratch");
    }
    ~Scratch() { std::error_code ec; fs::remove_all(directory,ec); }
};

struct Process {
    Memory memory;
    Files files;
    VirtualMemory vm{memory};
    Streams streams{files,vm};
    crt::Locale locale{vm};
    crt::Time clock{vm,locale};
    explicit Process(const fs::path& base) : files(base) { memory.map(timestamp,page_size,Read|Write); }
    Va operator()(std::string_view name, std::initializer_list<Va> args, Va teb=1) {
        Call c(memory,std::span(args.begin(),args.size()));
        auto response = clock.dispatch(name,c,streams,teb);
        if (!response) response = locale.dispatch(name,c,streams,teb);
        if (!response) response = streams.dispatch(name,c,teb);
        if (!response) throw std::runtime_error("unclaimed service "+std::string(name));
        return *response;
    }
};

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void calendar(Process& p) {
    // Independent incremental Gregorian oracle: January 1, 1970 is a
    // Thursday. Advance by one calendar day, without host tm conversions.
    constexpr int lengths[]{31,28,31,30,31,30,31,31,30,31,30,31};
    std::int64_t ordinal{};
    const auto start=std::chrono::steady_clock::now();
    for (int year=1970; year<=3000; ++year) {
        const auto leap=year%4==0 && (year%100!=0 || year%400==0);
        int yday{};
        for (int month=0; month<12; ++month) {
            for (int day=1; day<=lengths[month]+(month==1 && leap); ++day,++ordinal,++yday) {
                const auto stamp=ordinal*86400+13*3600+5*60+7;
                const Fields expected{7,5,13,day,month,year-1900,int((ordinal+4)%7),yday,0};
                p.memory.write(timestamp,stamp);
                check(!p("_gmtime64_s",{broken,timestamp}) && p.memory.read<Fields>(broken)==expected,
                      "calendar decomposition");
                // Equivalent over/underflowing fields with deliberately
                // wrong derived values must be normalized in place.
                Fields raw{67,-56,38,day-1,month-12,year-1899,-55,-55,-1};
                p.memory.write(broken,raw);
                check(p("_mktime64",{broken})==Va(stamp) && p.memory.read<Fields>(broken)==expected,
                      "calendar normalization");
            }
        }
        check(yday==365+leap,"Gregorian year length");
    }
    check(ordinal*86400==32535216000LL,"last supported day");
    const auto elapsed=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
    std::printf("calendar_days=%lld calendar_roundtrip_ms=%.2f\n",static_cast<long long>(ordinal),elapsed);
}

void errors(Process& p) {
    auto& m=p.memory;
    m.write<std::int64_t>(timestamp,0);
    const auto first=p("_gmtime64",{timestamp},11), second=p("_localtime64",{timestamp},12);
    check(first!=second && first==p("_localtime64",{timestamp},11),"per-TEB static storage");
    m.write<std::int64_t>(timestamp,32535216000LL);
    check(!p("_gmtime64",{timestamp},11) && m.read<unsigned>(p("_errno",{},11))==22 &&
          !m.read<unsigned>(p("_errno",{},12)),"thread-specific calendar failures");
    p.clock.thread_exit(11);
    p.locale.thread_exit(11);
    p.streams.thread_exit(11);
    check(!m.read<unsigned>(p("_errno",{},11)) && m.read<Fields>(second)[5]==70,
          "one thread exits without clobbering another");
    m.write(broken,Fields{INT32_MIN,INT32_MAX,INT32_MAX,INT32_MIN,INT32_MIN,INT32_MAX,0,0,0});
    check(p("_mkgmtime64",{broken})==UINT64_MAX && m.read<Fields>(broken)[0]==INT32_MIN,
          "extreme normalization is rejected without overflow");
    m.write(format,"%Y",3);
    m.write<std::int64_t>(timestamp,0);
    const auto tm=p("_gmtime64",{timestamp});
    m.write<unsigned>(timestamp+page_size-4,0x44332211);
    check(!p("strftime",{timestamp+page_size-4,5,format,tm}) &&
          m.read<unsigned>(p("_errno",{}))==14 && m.read<unsigned>(timestamp+page_size-4)==0x44332211,
          "straddling terminator leaves output untouched");
}

void iso_weeks(Process& p) {
    struct Sample { std::int64_t seconds; const char *iso; };
    constexpr Sample answers[]{
        {0,"1970-W01-4"},{946684799,"1999-W52-5"},{946684800,"1999-W52-6"},
        {1104537600,"2004-W53-6"},{1451606400,"2015-W53-5"},{1609459200,"2020-W53-5"},
        {1609718400,"2021-W01-1"},{32535215999,"3001-W01-3"}
    };
    constexpr char pattern[]="%G-W%V-%u";
    p.memory.write(format,pattern,sizeof(pattern));
    Call memory(p.memory,{});
    for (const auto& sample : answers) {
        p.memory.write(timestamp,sample.seconds);
        check(!p("_localtime64_s",{broken,timestamp}) && p("strftime",{target,11,format,broken})==10 &&
              memory.narrow(target)==sample.iso,"ISO week year boundary");
    }
    p.memory.write(format,"en-US",6);
    check(p("_configthreadlocale",{1},2)==2 && p("setlocale",{5,format},2),"thread locale activation");
    p.memory.write(format,"%X",3);
    check(p("strftime",{target,32,format,broken},2) && memory.narrow(target)=="11:59:59 PM" &&
          p("strftime",{target,32,format,broken},1) && memory.narrow(target)=="23:59:59",
          "LC_TIME is isolated by TEB");
}
} // namespace

int main(int argc,char** argv) try {
    setenv("TRANSMUTE_TIME_ZONE","UTC",1);
    Scratch scratch(argc>1 ? fs::path(argv[1]) : fs::current_path());
    const std::string native=std::setlocale(LC_ALL,nullptr);
    Process p(scratch.directory);
    calendar(p);
    errors(p);
    iso_weeks(p);
    check(native==std::setlocale(LC_ALL,nullptr),"host locale changed");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"calendar: %s\n",e.what());
    return 1;
}
