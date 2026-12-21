#include "win64/abi/call.hpp"
#include "win64/runtime/automation.hpp"
#include "win64/runtime/interfaces.hpp"
#include "win64/runtime/platform.hpp"
#include "win64/runtime/text.hpp"
#include "win64/runtime/vm.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>

using namespace transmute::win64;

namespace {
void require(bool test, const char* message) {
    if (!test) throw std::runtime_error(message);
}
}

int main() try {
    auto start = std::chrono::steady_clock::now();
    Memory memory;
    VirtualMemory vm(memory);
    Platform platform(vm);
    Automation automation(vm);
    Text text;
    unsigned error = 0;
    auto run = [&](auto& impl, std::string_view name, std::initializer_list<Va> args) {
        Call c(memory,args);
        require(impl.supports(name),"unregistered service");
        const auto result = impl.dispatch(name,c);
        require(result.has_value(),"undispatched service");
        error = c.error();
        return *result;
    };
    constexpr Va in=0x10ffc, out=0x12500, scratch=out+256;
    memory.map(0x10000,0x3000,Read|Write);
    {
        GuestThread t(memory, Mode::Interpreter, 64);
        t.cpu.gpr[Rsp] = out;
        t.cpu.gpr[Rax] = 0x55;
        t.cpu.xmm[0][15] = 17;
        t.cpu.xmm[6][0] = 18;
        memory.write<Va>(out,return_pc);
        memory.write<double>(out+40,42.5);
        Call invoke(t);
        require(invoke.fp<double>(4)==42.5,"fifth argument above Win64 home space");
        invoke.return_float(std::bit_cast<float>(0xffc00042u));
        require(std::bit_cast<unsigned>(invoke.fp<float>(0))==0xffc00042u &&
                t.cpu.gpr[Rax]==0x55,"scalar float return uses XMM0");
        invoke.return_float(-0.0);
        t.complete(0);
        require(std::bit_cast<Va>(invoke.fp<double>(0))==(Va{1}<<63) &&
                t.cpu.rip==return_pc && t.cpu.gpr[Rsp]==out+8 &&
                t.cpu.xmm[0][15]==17 && t.cpu.xmm[6][0]==18,"scalar return survives dispatch");
    }
    constexpr Va size_addr = out+128, flags_addr = out+132;
    const auto settings = [&](Va buffer, unsigned n, Va flags = 0) {
        memory.write<unsigned>(size_addr,n);
        return run(platform,"GetApplicationRestartSettings",{~Va{},buffer,size_addr,flags});
    };
    require(settings(0,0)==0x80070490,"restart initially unregistered");
    constexpr char16_t args[] = u"-open π🚀";
    memory.write(in,args,sizeof(args));
    require(!run(platform,"RegisterApplicationRestart",{in,5}),"register restart");
    memory.write<char16_t>(in,u'?');
    require(!settings(0,0,flags_addr) && memory.read<unsigned>(size_addr)==std::size(args) &&
            memory.read<unsigned>(flags_addr)==5,"restart query size includes NUL");
    memory.write<unsigned>(out,0xfefefefe);
    require(settings(out,std::size(args)-1)==0x8007007a &&
            memory.read<unsigned>(size_addr)==std::size(args) &&
            memory.read<unsigned>(out)==0xfefefefe,"restart short buffer");
    require(!settings(out,40) && Call(memory,{}).wide(out)==args &&
            memory.read<unsigned>(size_addr)==std::size(args),"restart settings are copied");
    require(run(platform,"RegisterApplicationRestart",{0,16})==0x80070057 &&
            settings(0,2)==0x80070057,"restart invalid arguments");
    const std::u16string too_long(1025,u'a');
    memory.write(in,too_long.c_str(),2052);
    require(run(platform,"RegisterApplicationRestart",{in,0})==0x80070057 &&
            !settings(out,40) && Call(memory,{}).wide(out)==args,"restart bounded replacement");
    require(!run(platform,"RegisterApplicationRestart",{0,8}) &&
            !settings(out,1,flags_addr) && !memory.read<char16_t>(out) &&
            memory.read<unsigned>(flags_addr)==8,"restart clear command");
    require(!run(platform,"UnregisterApplicationRestart",{}) &&
            settings(0,0)==0x80070490,"restart unregister");
    constexpr char bytes[] = "A\0\xcf\x80\xf0\x9f\x9a\x80";
    constexpr char16_t unicode[] = u"A\0π🚀";
    memory.write(in,bytes,sizeof(bytes));
    require(run(text,"MultiByteToWideChar",{65001,8,in,8,0,0}) == 5,"UTF-16 unit count");
    require(run(text,"MultiByteToWideChar",{65001,8,in,8,out,5}) == 5,"UTF-8 decode");
    for (unsigned i=0;i<5;++i) require(memory.read<char16_t>(out+i*2)==unicode[i],"surrogate value");
    require(run(text,"MultiByteToWideChar",{65001,0,in,UINT32_MAX,scratch,6}) == 2,"terminated count");
    memory.write<unsigned>(scratch,0x77777777);
    require(!run(text,"WideCharToMultiByte",{65001,0,out,5,scratch,7,0,0}) &&
            error==122 && memory.read<unsigned>(scratch)==0x77777777,"short buffer must stay unchanged");
    require(run(text,"WideCharToMultiByte",{65001,0x80,out,5,scratch,8,0,0}) == 8,"UTF-16 encode");
    require(memory.read<Va>(scratch)==memory.read<Va>(in),"roundtrip embedded NUL");
    require(!run(text,"WideCharToMultiByte",{65001,0,out,5,scratch,8,0,in}) && error==87,"invalid default char");
    memory.write(in,std::array<std::uint8_t,3>{0xe1,0x80,0x41});
    require(!run(text,"MultiByteToWideChar",{65001,8,in,3,out,5}) && error==1113,"strict bad UTF-8");
    require(run(text,"MultiByteToWideChar",{65001,0,in,3,out,5}) == 2 &&
            memory.read<unsigned>(out)==0x0041fffd,"maximal invalid subsequence");
    memory.write<char16_t>(in,0xd801);
    require(!run(text,"WideCharToMultiByte",{65001,0x80,in,1,out,5,0,0}) && error==1113,"unpaired surrogate");
    require(run(text,"WideCharToMultiByte",{65001,0,in,1,out,5,0,0})==3 &&
            (memory.read<unsigned>(out)&0xffffff)==0xbdbfef,"replacement character");
    memory.write<char16_t>(in,u'π');
    require(run(text,"WideCharToMultiByte",{1252,0,in,1,out,5,0,scratch})==1 &&
            memory.read<char>(out)=='?' && memory.read<unsigned>(scratch)==1,"lossy CP1252");
    memory.write(scratch,std::array<std::uint8_t,24>{});
    memory.write<unsigned>(scratch+20,0xdeadbeef);
    require(run(text,"GetCPInfo",{65001,scratch}) && memory.read<unsigned>(scratch)==4 &&
            memory.read<std::uint16_t>(scratch+4)=='?' && !memory.read<Va>(scratch+6) &&
            !memory.read<unsigned>(scratch+14) && memory.read<unsigned>(scratch+20)==0xdeadbeef,
            "UTF-8 CPINFO layout and bounds");
    require(run(text,"GetCPInfoExW",{0,0,scratch}) && memory.read<unsigned>(scratch+20)==65001 &&
            memory.read<char16_t>(scratch+18)==0xfffd &&
            Call(memory,{}).wide(scratch+24)==u"Unicode (UTF-8)","wide CPINFOEX layout");
    require(run(text,"GetCPInfoExA",{1252,0,scratch}) && memory.read<unsigned>(scratch)==1 &&
            memory.read<unsigned>(scratch+20)==1252 &&
            Call(memory,{}).narrow(scratch+24)=="Western European (Windows)","ANSI CPINFOEX layout");
    require(!run(text,"GetCPInfo",{99999,scratch}) && error==87 &&
            !run(text,"GetCPInfoExW",{65001,1,scratch}) && error==87 &&
            !run(text,"GetCPInfo",{65001,0}) && error==87,"invalid code page arguments");
    constexpr char16_t classes[] = u"Ae9X β?!\t\n語ハあ🚀";
    memory.write(in,classes,sizeof(classes));
    auto kind = [&](unsigned i) { return memory.read<std::uint16_t>(out+2*i); };
    require(run(text,"GetStringTypeW",{1,in,0xfffffffe,out}),"GetStringTypeW");
    require((kind(0)&0x1ff)==0x181 && (kind(1)&0x1ff)==0x182 && (kind(2)&0x1ff)==0x84 &&
            (kind(3)&0x1ff)==0x101 && (kind(4)&0x1ff)==0x48 && (kind(5)&0x1ff)==0x102 &&
            (kind(6)&0x1ff)==0x10 && (kind(8)&0x1ff)==0x68 && (kind(9)&0x1ff)==0x28 &&
            (kind(10)&0x100) && (kind(std::size(classes)-1)&0x20),"case, spacing, digit and NUL types");
    require(run(text,"GetStringTypeExW",{0x409,4,in,std::size(classes),out}) &&
            (kind(10)&0x8100)==0x8100 && (kind(11)&0x8010)==0x8010 && (kind(12)&0x8020)==0x8020 &&
            kind(13)==0x800 && kind(14)==0x1000,"script, ideograph and surrogate categories");
    constexpr char16_t bidi[] = u"Aאع9٣€ \t\n";
    memory.write(in,bidi,sizeof(bidi));
    require(run(text,"GetStringTypeW",{2,in,std::size(bidi),out}),"bidirectional query");
    constexpr unsigned directions[]{1,2,2,3,6,5,10,9,8,0};
    for (unsigned i=0;i<std::size(directions);++i) require(kind(i)==directions[i],"bidirectional categories");
    require(!run(text,"GetStringTypeW",{3,in,1,out}) && error==1004 &&
            !run(text,"GetStringTypeW",{1,in,1,in}) && error==87 &&
            !run(text,"GetStringTypeW",{1,in,0,out}) && error==87,"character type validation");
    memory.write(in,"F\xcf\x80",4);
    require(run(text,"GetStringTypeA",{0x400,1,in,UINT32_MAX,out}) &&
            (kind(0)&0x1ff)==0x181 && (kind(1)&0x1ff)==0x102 && (kind(2)&0x1ff)==0x20,
            "UTF-8 system locale type per converted unit");
    require(run(text,"CharUpperW",{u'π'})==u'Π',"single character uppercase");

    memory.write(in,"abCD",5);
    memory.write(scratch,"abcd",5);
    require(!run(text,"lstrcmpiA",{in,scratch}) && run(text,"lstrcmpA",{in,scratch}),"case-sensitive compare");
    memory.write<unsigned>(out,0xffffffff);
    require(run(text,"lstrcpynA",{out,in,3})==out && memory.read<unsigned>(out)==0xff006261,
            "bounded copy must terminate");
    memory.write(in,unicode,sizeof(unicode));
    memory.write(out,u"A\\x",8);
    require(run(text,"CompareStringOrdinal",{in,1,out,1,1})==2,"length-limited ordinal comparison");
    const auto bstr=run(automation,"SysAllocStringLen",{in,5});
    require(bstr && memory.read<unsigned>(bstr-4)==10 && memory.read<char16_t>(bstr+10)==0 &&
            memory.read<char16_t>(bstr+4)==u'π',"counted BSTR layout");
    require(run(automation,"SysStringLen",{bstr})==5 && run(automation,"SysStringByteLen",{bstr})==10,
            "BSTR ignored embedded terminator");
    memory.write(out,std::array<Va,3>{0x4008,bstr,0});
    require(!run(automation,"VariantClear",{out}) && !memory.read<std::uint16_t>(out) &&
            vm.allocation_size(bstr-8)!=~Va{},"borrowed BSTR");
    memory.write<Va>(out,8);
    memory.write(scratch,std::array<Va,3>{});
    require(!run(automation,"VariantCopy",{scratch,out}),"copy variant");
    const auto copy = memory.read<Va>(scratch+8);
    require(copy != bstr && memory.read<std::uint16_t>(scratch) == 8 &&
            memory.read<unsigned>(copy-4)==10 && memory.read<char16_t>(copy+4)==u'π',"deep BSTR copy");
    require(!run(automation,"VariantCopy",{scratch,scratch}) && memory.read<Va>(scratch+8)==copy,
            "self copy must preserve BSTR");
    require(!run(automation,"VariantClear",{scratch}) && vm.allocation_size(copy-8)==~Va{},"release copy");
    require(!run(automation,"VariantClear",{out}) && vm.allocation_size(bstr-8)==~Va{},"owned BSTR");
    require(!run(automation,"SysAllocStringLen",{0,0x80000000u}),"BSTR overflow");

    const auto encoded = run(platform,"EncodePointer",{out});
    require(run(platform,"DecodePointer",{encoded})==out,"pointer round trip");
    run(platform,"InitializeSListHead",{out});
    require(!run(platform,"InterlockedPushEntrySList",{out,scratch}),"push into empty SList");
    require(run(platform,"InterlockedPushEntrySList",{out,scratch+16})==scratch &&
            run(platform,"QueryDepthSList",{out})==2,"SList depth");
    require(run(platform,"InterlockedPopEntrySList",{out})==scratch+16 &&
            run(platform,"InterlockedFlushSList",{out})==scratch &&
            !run(platform,"InterlockedPopEntrySList",{out}),"SList order");
    require(run(platform,"WinVerifyTrust",{0,in,out})==0x800b0001u, "unknown provider must fail closed");
    require(run(platform,"MulDiv",{18,96,96})==18 && run(platform,"MulDiv",{3,5,2})==8 &&
            run(platform,"MulDiv",{3,5,0xfffffffeu})==0xfffffff8u &&
            run(platform,"MulDiv",{0x7fffffffu,2,1})==UINT32_MAX && run(platform,"MulDiv",{1,2,0})==UINT32_MAX,
            "MulDiv sign, rounding and range");
    run(platform,"GetSystemInfo",{out});
    require(memory.read<unsigned>(out)==9 && memory.read<unsigned>(out+4)==4096 &&
            memory.read<unsigned>(out+40)==65536,"SYSTEM_INFO layout");
    for (unsigned feature : {2,3,6,8,10,11,12,13,14,17,36,37,38,39,40})
        require(run(platform,"IsProcessorFeaturePresent",{feature})==1,"missing x64 baseline capability");
    for (unsigned feature : {19,41,255})
        require(!run(platform,"IsProcessorFeaturePresent",{feature}),"unsupported capability reported");
    require(run(platform,"QueryPerformanceFrequency",{out}) && memory.read<Va>(out)==1000000000,
            "performance counter frequency");
    run(platform,"QueryPerformanceCounter",{out});
    run(platform,"QueryPerformanceCounter",{scratch});
    require(memory.read<Va>(scratch)>=memory.read<Va>(out),"monotonic performance counter");
    require(!run(platform,"GlobalMemoryStatusEx",{out}) && error==87,"invalid MEMORYSTATUSEX");
    memory.write<unsigned>(out,64);
    require(run(platform,"GlobalMemoryStatusEx",{out}) && memory.read<Va>(out+8)>0 &&
            memory.read<Va>(out+16)<=memory.read<Va>(out+8),"physical memory range");
    // The guest account is a standard user. No host security operation or
    // administrator prompt can result from requesting LSA policy access.
    memory.write<Va>(out,0);
    require(run(platform,"LsaOpenPolicy",{0,scratch,0xf0fff,out})==0xc0000022u &&
            !memory.read<Va>(out),"deny administrative policy access");
    require(run(platform,"LsaOpenPolicy",{0,scratch,0,0})==0xc000000du,"missing policy handle output");
    constexpr char16_t user[]=u"Transmute";
    for (auto name : {"GetUserNameW","GetUserNameA"}) {
        memory.write<unsigned>(scratch,2);
        require(!run(platform,name,{out,scratch}) && error==122 &&
                memory.read<unsigned>(scratch)==std::size(user),"short account name buffer");
        require(run(platform,name,{out,scratch}) && memory.read<unsigned>(scratch)==std::size(user),
                "account name length includes the terminator");
        for (unsigned i=0;i<std::size(user);++i)
            require((name[11]=='W' ? memory.read<char16_t>(out+2*i) : memory.read<unsigned char>(out+i))
                    ==user[i],"guest-only account name");
    }
    require(run(platform,"OpenProcessToken",{~Va{},0x28,out}),"guest token");
    const auto token=memory.read<Va>(out);
    require(!run(platform,"GetErrorMode",{}) && !run(platform,"SetErrorMode",{0x8003}) &&
            run(platform,"GetErrorMode",{}) == 0x8003 && run(platform,"SetErrorMode",{1}) == 0x8003,
            "guest error mode exchange");
    require(run(platform,"SetErrorMode",{4})==1 && run(platform,"SetErrorMode",{0})==4 &&
            run(platform,"GetErrorMode",{})==4,"sticky alignment policy");
    auto before = run(platform,"GetTickCount64",{});
    const auto tick = run(platform,"timeGetTime",{});
    require(static_cast<unsigned>(tick-before) <= run(platform,"GetTickCount64",{})-before,"32-bit millisecond clock");
    {
        // Private network: one software loopback interface with 127.0.0.1/8.
        Interfaces interfaces(vm,Network::Private);
        constexpr Va block=0x20000;
        memory.map(block,0x2000,Read|Write);
        require(!run(interfaces,"IsNetworkAlive",{out}) && !memory.read<unsigned>(out),"isolated network");
        memory.write<unsigned>(scratch,0);
        require(run(interfaces,"GetAdaptersAddresses",{0,0,0,0,scratch})==111 &&
                memory.read<unsigned>(scratch)>448 && memory.read<unsigned>(scratch)<0x2000 &&
                run(interfaces,"GetAdaptersAddresses",{2,0,0,0,0})==87 &&
                run(interfaces,"GetAdaptersAddresses",{999,0,0,0,scratch})==87,"adapter buffer probe");
        require(run(interfaces,"GetAdaptersAddresses",{0,0,0,block,scratch})==0 &&
                memory.read<unsigned>(block)==448 && memory.read<unsigned>(block+4)==1 &&
                !memory.read<Va>(block+8) && memory.read<unsigned>(block+100)==24 &&
                memory.read<unsigned>(block+104)==1 && memory.read<Va>(block+224)==0x18000000000000ull,
                "loopback adapter");
        const auto unicast=memory.read<Va>(block+24);
        const auto address=memory.read<Va>(unicast+16);
        require(unicast && !memory.read<Va>(unicast+8) && memory.read<unsigned>(unicast+24)==16 &&
                memory.read<std::uint16_t>(address)==2 && memory.read<unsigned>(address+4)==0x0100007fu &&
                memory.read<std::uint8_t>(unicast+56)==8,"loopback unicast address");
        require(run(interfaces,"GetAdaptersAddresses",{23,0,0,block,scratch})==232,"no private IPv6 adapter");
        memory.write<unsigned>(scratch,0x1000);
        require(run(interfaces,"GetAdaptersInfo",{block,scratch})==232,"IPv4 adapter list omits loopback");
        require(run(interfaces,"ConvertInterfaceIndexToLuid",{1,out})==0 &&
                memory.read<Va>(out)==0x18000000000000ull &&
                run(interfaces,"ConvertInterfaceIndexToLuid",{7,out})==2,"index to LUID");
        memory.write<Va>(out,0x18000000000000ull);
        require(run(interfaces,"ConvertInterfaceLuidToNameW",{out,block,10})==8 &&
                run(interfaces,"ConvertInterfaceLuidToNameW",{out,block,257})==0 &&
                memory.read<char16_t>(block)=='l' && memory.read<char16_t>(block+20)==0,"LUID to name");
        memory.write(block,"loopback_0",11);
        require(run(interfaces,"if_nametoindex",{block})==1 && run(interfaces,"if_indextoname",{1,block+64})==block+64 &&
                !run(interfaces,"if_indextoname",{9,block+64}),"interface names");
        require(run(interfaces,"GetIfTable2",{out})==0,"interface table");
        const auto table=memory.read<Va>(out);
        require(memory.read<unsigned>(table)==1 && memory.read<unsigned>(table+8+8)==1 &&
                memory.read<unsigned>(table+8+1128)==24,"MIB_IF_ROW2 layout");
        run(interfaces,"FreeMibTable",{table});
        // SOCKADDR_INET destinations: loopback routes, everything else is unreachable.
        memory.write(block,std::array<std::uint8_t,28>{2,0,0,0,127,0,0,9});
        require(run(interfaces,"GetBestRoute2",{0,0,0,block,0,block+64,block+192})==0 &&
                memory.read<unsigned>(block+64+8)==1 && memory.read<unsigned>(block+192+4)==0x0900007fu &&
                memory.read<std::uint8_t>(block+64+40)==8,"loopback route");
        memory.write(block,std::array<std::uint8_t,28>{2,0,0,0,192,0,2,1});
        require(run(interfaces,"GetBestRoute2",{0,0,0,block,0,block+64,block+192})==1231,"no private route");
    }
    constexpr char16_t profile[] = u"C:\\Users\\Transmute";
    require(!run(platform,"GetUserProfileDirectoryW",{token,0,scratch}) && error==122 &&
            memory.read<unsigned>(scratch)==std::size(profile),"query profile capacity");
    require(run(platform,"GetUserProfileDirectoryW",{token,out,scratch}) &&
            memory.read<unsigned>(scratch)==std::size(profile),"copy profile");
    for (unsigned i=0; i<std::size(profile); ++i)
        require(memory.read<char16_t>(out+2*i)==profile[i],"virtual profile path");
    require(!run(platform,"GetUserProfileDirectoryA",{0,out,scratch}) && error==6,"invalid profile token");
    memory.write<unsigned>(scratch,std::size(profile)-1);
    require(!run(platform,"GetUserProfileDirectoryA",{token,out,scratch}) && error==122 &&
            memory.read<unsigned>(scratch)==std::size(profile),"ANSI profile short buffer");
    require(run(platform,"GetUserProfileDirectoryA",{token,out,scratch}),"copy ANSI profile");
    for (unsigned i=0; i<std::size(profile); ++i)
        require(memory.read<unsigned char>(out+i)==profile[i],"virtual ANSI profile");
    require(run(platform,"OpenProcessToken",{~Va{},0,out}),"restricted guest token");
    auto restricted=memory.read<Va>(out);
    require(!run(platform,"GetUserProfileDirectoryW",{restricted,out,scratch}) && error==5 &&
            run(platform,"CloseHandle",{restricted}),"TOKEN_QUERY required");
    memory.write<unsigned>(in,1);
    require(run(platform,"AdjustTokenPrivileges",{token,0,in,0,0,0}) && error==1300,"no host privileges");
    require(run(platform,"GetTokenInformation",{token,20,out,4,scratch}) && !memory.read<unsigned>(out),
            "ordinary guest token");
    require(!run(platform,"GetTokenInformation",{token,25,0,0,scratch}) && error==122 &&
            memory.read<unsigned>(scratch)==28,"integrity size");
    require(run(platform,"GetTokenInformation",{token,25,out,28,scratch}) &&
            memory.read<unsigned>(out+24)==8192,"medium integrity");
    memory.write(in,std::array<unsigned char,6>{0,0,0,0,0,5});
    for (unsigned group : {544u,545u}) {
        require(run(platform,"AllocateAndInitializeSid",{in,2,32,group,0,0,0,0,0,0,out}),"allocate SID");
        const auto sid=memory.read<Va>(out);
        require(run(platform,"GetLengthSid",{sid})==16 &&
                run(platform,"CheckTokenMembership",{0,sid,scratch}) &&
                memory.read<unsigned>(scratch)==(group==545),"standard user group");
        require(!run(platform,"FreeSid",{sid}),"free SID");
    }
    require(run(platform,"CloseHandle",{token}) && !run(platform,"CloseHandle",{token}) && error==6,
            "stale handle invalid");
    std::printf("platform, encoding, BSTR and VARIANT checks in %.3f ms\n",
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
