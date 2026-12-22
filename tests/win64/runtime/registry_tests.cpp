#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/registry.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <future>
#include <initializer_list>
#include <stdexcept>
#include <thread>

using namespace transmute::win64;
namespace fs = std::filesystem;

namespace {

constexpr Va hkcu = 0xffffffff80000001, hklm = 0x80000002;
constexpr Va read_key = 0x20019, all_access = 0xf003f;
constexpr Va path = 0x11000, name = 0x11400, result = 0x11800, disposition = 0x11808;
constexpr Va type = 0x11810, size = 0x11814, data = 0x11a00, output = 0x12000;

void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

struct Scratch {
    fs::path path;
    explicit Scratch(const fs::path& base) {
        path = base / ("win64-registry-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        check(fs::create_directory(path), "cannot create scratch directory");
    }
    ~Scratch() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

struct Process {
    Memory memory;
    Files files;
    Registry registry;
    explicit Process(const fs::path& prefix) : files(prefix), registry(files) {
        memory.map(0x10000, 4 * page_size, Read | Write);
        string(path, u"Software\\Тест 🧪\\Settings");
        string(name, u"État");
    }
    Va operator()(std::string_view service, std::initializer_list<Va> args) {
        check(Registry::supports(service), "registry support table");
        Call call(memory, std::span(args.begin(), args.size()));
        call.error(0x1234);
        const auto status = registry.dispatch(service, call);
        check(status.has_value(), "missing registry service");
        check(call.error() == 0x1234, "registry LSTATUS overwritten by last error");
        return *status;
    }
    template<class T, std::size_t N> void string(Va address, const T (&s)[N]) {
        memory.write(address, s, sizeof(s));
    }
    Va create(Va root, unsigned expected = 1) {
        check(!(*this)("RegCreateKeyExW", {root, path, 0, 0, 0, all_access, 0, result, disposition}),
              "create key");
        auto key = memory.read<Va>(result);
        check(key >= 0x20000 && key < 0x30000 && memory.read<unsigned>(disposition) == expected, "key disposition");
        return key;
    }
    Va reopen(Va root, Va access = read_key) {
        check(!(*this)("RegOpenKeyExW", {root, path, 0, access, result}), "reopen key");
        return memory.read<Va>(result);
    }
};

void seed(const fs::path& prefix) {
    Process p(prefix);
    check(p("RegOpenKeyExW", {hkcu, path, 0, read_key, result}) == 2, "missing key");
    check(!p("RegOpenKeyExW", {hkcu, 0, 0, read_key, result}) && p.memory.read<Va>(result) == hkcu,
          "empty predefined key open");
    check(!p("RegCloseKey", {hkcu}), "predefined key close");
    check(p("RegCreateKeyExW", {hkcu, path, 0, 0, 0, all_access, 0, 0x20000, disposition}) == 998,
          "output address validation");
    const auto first = p.create(hkcu);
    const auto second = p.create(hkcu, 2);
    check(first != second, "handles were aliased");
    constexpr char16_t word[] = u"東京 🧪";
    p.string(data, word);
    check(!p("RegSetValueExW", {first, name, 0, 1, data, sizeof(word)}), "set REG_SZ");
    p.memory.write(data, Va{0x1122334455667788});
    check(!p("RegSetValueExW", {first, 0, 0, 11, data, 8}), "set default REG_QWORD");
    check(p("RegSetValueExW", {first, name, 1, 4, data, 4}) == 87, "reserved input");
    check(p("RegSetValueExW", {first, name, 0, 4, 0x13fff, 4}) == 998, "bad value input");
    check(!p("RegCloseKey", {first}) && p("RegCloseKey", {first}) == 6, "invalid key reuse");
    check(!p("RegCloseKey", {second}), "second key close");
    const auto machine = p.create(hklm);
    p.memory.write(data, 0xdecafbadU);
    check(!p("RegSetValueExW", {machine, name, 0, 4, data, 4}), "set machine value");
    check(!p("RegCloseKey", {machine}), "machine close");
}

void verify(const fs::path& prefix) {
    Process p(prefix);
    auto& m = p.memory;
    p.string(path, u"SOFTWARE\\тест 🧪\\sETTINGS");
    p.string(name, u"E\u0301TAT");
    const auto key = p.reopen(0x80000001);
    check(p("RegSetValueExW", {key, name, 0, 4, data, 4}) == 5, "read-only handle wrote value");
    check(p("RegDeleteValueW", {key, name}) == 5, "read-only handle deleted value");
    check(!p("RegQueryValueExW", {key, name, 0, type, 0, size}) &&
          m.read<unsigned>(type) == 1 && m.read<unsigned>(size) == 12, "UTF-16 required byte length");
    m.write(output, UINT64_MAX);
    m.write(size, 10u);
    check(p("RegQueryValueExW", {key, name, 0, type, output, size}) == 234 &&
          m.read<unsigned>(size) == 12 && m.read<Va>(output) == UINT64_MAX, "ERROR_MORE_DATA");
    check(!p("RegQueryValueExW", {key, name, 0, type, output, size}) &&
          Call(m, {}).wide(output) == u"東京 🧪", "persistent string bytes");
    p.string(name, "ÉTAT");
    m.write(size, 64u);
    check(!p("RegQueryValueExA", {key, name, 0, type, output, size}) &&
          Call(m, {}).narrow(output) == "東京 🧪" && m.read<unsigned>(size) == 12, "ANSI conversion");
    check(!p("RegQueryValueExW", {key, 0, 0, type, output, size}) && m.read<unsigned>(type) == 11 &&
          m.read<unsigned>(size) == 8 && m.read<Va>(output) == 0x1122334455667788, "default QWORD");
    check(p("RegQueryValueExW", {key, 0, 0, type, output, 0}) == 87, "data requires size pointer");
    const auto machine = p.reopen(hklm);
    check(!p("RegQueryValueExA", {machine, name, 0, type, output, size}) &&
          m.read<unsigned>(type) == 4 && m.read<unsigned>(size) == 4 && m.read<unsigned>(output) == 0xdecafbad,
          "HKLM and HKCU must be isolated");
    check(!p("RegCloseKey", {machine}), "close HKLM handle");
    p.string(path, "software\\ТЕСТ 🧪\\settings");
    check(!p("RegOpenKeyExA", {hkcu, path, 0, all_access, result}), "ANSI key open");
    const auto edit = m.read<Va>(result);
    p.string(name, "list");
    constexpr char value[] = "abc\0ß\0";
    p.string(data, value);
    check(!p("RegSetValueExA", {edit, name, 0, 7, data, sizeof(value)}), "set REG_MULTI_SZ");
    p.string(name, u"List");
    m.write(size, 64u);
    check(!p("RegQueryValueExW", {edit, name, 0, type, output, size}) &&
          m.read<unsigned>(type) == 7 && m.read<unsigned>(size) == 14, "multi string byte count");
    constexpr char16_t expected[] = u"abc\0ß\0";
    std::array<char16_t, 7> contents{};
    m.read(output, contents.data(), sizeof(contents));
    check(std::equal(contents.begin(), contents.end(), expected), "multi string terminators");
    check(!p("RegDeleteValueW", {edit, name}) && p("RegDeleteValueW", {edit, name}) == 2, "delete value");
    p.string(path, u"Software\\Тест 🧪");
    check(p("RegDeleteKeyW", {hkcu, path}) == 5, "deleted non-empty key");
    p.string(path, u"Software\\Тест 🧪\\Settings");
    check(!p("RegDeleteKeyW", {hkcu, path}), "delete leaf key");
    check(p("RegQueryValueExW", {key, 0, 0, type, output, size}) == 1018, "deleted handle still valid");
    p.create(hkcu);
    check(p("RegQueryValueExW", {key, 0, 0, type, output, size}) == 1018, "stale key id reused");
    check(!p("RegCloseKey", {key}), "deleted key close");
    p.string(path, u"Software");
    check(!p("RegDeleteTreeW", {hkcu, path}), "delete tree");
}

void enumerate(const fs::path& prefix) {
    Process p(prefix);
    auto& m = p.memory;
    constexpr Va count = 0x11818, stamp = 0x11820, label = 0x12400;
    const auto key = p.create(hkcu);
    const auto subkeys = p.reopen(hkcu, 8), values = p.reopen(hkcu, 1);
    p.string(path, u"École");
    p.string(label, u"Type");
    check(!p("RegCreateKeyExW", {key,path,0,label,0,all_access,0,result,0}), "subkey class");
    const auto child = m.read<Va>(result);
    p.string(path, u"ÉCOLE");
    p.string(label, u"ignored");
    check(!p("RegCreateKeyExW", {key,path,0,label,0,all_access,0,result,disposition})
          && m.read<unsigned>(disposition)==2, "case alias created duplicate child");
    check(!p("RegQueryInfoKeyW", {child,0,size,0,0,0,0,0,0,0,0,stamp})
          && m.read<unsigned>(size)==4 && m.read<Va>(stamp), "class length query");
    const auto modified = m.read<Va>(stamp);
    check(p("RegQueryInfoKeyW", {child,output,0,0,0,0,0,0,0,0,0,0})==87,
          "class requires capacity");
    check(p("RegQueryInfoKeyA", {key,0,0,1,0,0,0,0,0,0,0,0})==87, "reserved info argument");
    check(p("RegQueryInfoKeyA", {subkeys,0,0,0,0,0,0,0,0,0,0,0})==5,
          "missing KEY_QUERY_VALUE");
    check(p("RegEnumKeyW", {values,0,output,20})==5, "missing KEY_ENUMERATE_SUB_KEYS");
    check(p("RegEnumKeyExW", {key,0,output,size,1,0,0,0})==87, "reserved enum argument");
    check(p("RegEnumKeyExW", {key,0,output,size,0,label,0,0})==87, "missing class capacity");
    m.write(size, 6u);
    m.write(count, 5u);
    check(!p("RegEnumKeyExW", {subkeys,0,output,size,0,label,count,stamp})
          && Call(m,{}).wide(output)==u"École" && m.read<unsigned>(size)==5
          && Call(m,{}).wide(label)==u"Type" && m.read<unsigned>(count)==4
          && m.read<Va>(stamp)==modified, "case or class lost when reopened");
    m.write(size, 7u);
    check(p("RegEnumKeyExA", {key,0,output,size,0,label,count,0})==234, "class capacity must include NUL");
    m.write(size, 7u);
    check(!p("RegEnumKeyExA", {key,0,output,size,0,0,count,0})
          && m.read<unsigned>(size)==6 && m.read<unsigned>(count)==4
          && Call(m,{}).narrow(output)=="École", "ANSI class size query");
    m.write(0x13ff8,UINT64_MAX);
    check(p("RegEnumKeyW", {key,0,0x13ff8,6})==998 && m.read<Va>(0x13ff8)==UINT64_MAX,
          "faulting name output crossed a page");
    check(p("RegEnumKeyW", {key,1,output,10})==259, "subkey end");
    p.string(data,u"雪雪"); // a NUL that followed the data would be stored with it
    check(!p("RegSetValueExW", {key,name,0,1,data,2}), "unterminated value");
    p.string(name,u"ÉTAT");
    check(!p("RegSetValueExW", {key,name,0,1,data,2}), "case alias update");
    check(p("RegEnumValueW", {subkeys,0,output,size,0,0,0,0})==5, "missing value read right");
    check(p("RegEnumValueW", {key,0,output,0,0,0,0,0})==87, "missing value name capacity");
    check(p("RegEnumValueW", {key,0,output,size,1,0,0,0})==87, "reserved value argument");
    check(p("RegEnumValueW", {key,0,output,size,0,0,data,0})==87, "missing value data capacity");
    m.write(size, 4u);
    check(p("RegEnumValueW", {key,0,output,size,0,0,0,0})==234, "value name requires terminator");
    m.write(size, 5u);
    m.write(count, 2u);
    m.write(data, UINT64_MAX);
    check(!p("RegEnumValueW", {values,0,output,size,0,type,data,count})
          && Call(m,{}).wide(output)==u"État" && m.read<unsigned>(count)==2
          && m.read<unsigned>(type)==1 && m.read<unsigned>(data)==0xffff96ea,
          "value spelling or raw unterminated UTF-16 changed");
    m.write(size, 6u);
    check(!p("RegEnumValueA", {values,0,output,size,0,0,0,count})
          && m.read<unsigned>(size)==5 && m.read<unsigned>(count)==3,
          "UTF-8 length query for unterminated value");
    m.write(size, 6u);
    check(p("RegEnumValueA", {key,0,output,size,0,type,0x13fff,count})==998,
          "faulting value data");
    check(p("RegEnumValueW", {key,1,output,size,0,0,0,0})==259, "duplicate alias value");
    check(!p("RegCloseKey", {key}) && p("RegEnumKeyW", {key,0,output,40})==6,
          "closed enumeration handle");
}

void default_values(const fs::path& prefix) {
    Process p(prefix);
    auto& m = p.memory;
    const auto key = p.create(hkcu), reader = p.reopen(hkcu,1), writer = p.reopen(hkcu,2);
    p.string(path,u"Nested\\Child");
    p.string(data,u"雪Ω");
    check(p("RegSetValueW",{reader,path,1,data,0})==5, "default write requires KEY_SET_VALUE");
    check(p("RegSetValueW",{key,path,3,data,0})==87, "legacy write must be REG_SZ");
    check(p("RegSetValueW",{key,path,1,0,1})==87, "invalid NULL legacy string");
    check(p("RegQueryValueW",{key,path,0,size})==2, "failed writes published missing key");
    check(!p("RegSetValueW",{key,path,1,data,0}), "legacy creation ignored cbData");
    check(p("RegQueryValueW",{writer,path,0,size})==5, "default query requires KEY_QUERY_VALUE");
    check(!p("RegQueryValueW",{reader,path,0,size}) && m.read<unsigned>(size)==6,
          "legacy wide query size includes NUL");
    check(p("RegQueryValueW",{key,path,output,0})==87, "default query requires capacity");
    m.write(size,5u);
    m.write(output,UINT64_MAX);
    check(p("RegQueryValueW",{key,path,output,size})==234 && m.read<unsigned>(size)==6 &&
          m.read<Va>(output)==UINT64_MAX, "legacy size retry");
    check(!p("RegQueryValueW",{key,path,output,size}) && Call(m,{}).wide(output)==u"雪Ω",
          "legacy default query");
    check(!p("RegOpenKeyExW",{key,path,0,all_access,result}), "legacy child not created");
    const auto child = m.read<Va>(result);
    check(!p("RegQueryValueExW",{child,0,0,type,0,size}) && m.read<unsigned>(type)==1 &&
          m.read<unsigned>(size)==6, "unnamed value not shared with Ex API");
    p.string(data,"À\u03bb");
    check(!p("RegSetValueA",{child,0,1,data,~0u}), "ANSI null subkey and ignored length");
    p.string(path,"nested\\CHILD");
    check(!p("RegQueryValueA",{reader,path,0,size}) && m.read<unsigned>(size)==5,
          "legacy ANSI byte width");
    check(!p("RegQueryValueA",{child,0,output,size}) && Call(m,{}).narrow(output)=="À\u03bb",
          "legacy ANSI output");
    check(!p("RegQueryValueW",{child,0,0,size}) && m.read<unsigned>(size)==6, "legacy wide width");
    check(p("RegQueryValueW",{child,0,0x13ffe,size})==998, "invalid legacy output");
    check(p("RegSetValueW",{child,0,1,0x13fff,1})==998, "invalid legacy input");
}

void legacy_registry(const fs::path& prefix, bool named) {
    // Independent encoders for the two older prefix record layouts.
    fs::create_directories(prefix / ".transmute");
    const auto db = prefix / ".transmute" / "registry-v1";
    {
        std::ofstream out(db,std::ios::binary);
        auto scalar = [&](auto value) { out.write(reinterpret_cast<const char*>(&value),sizeof(value)); };
        auto blob = [&](std::string_view s) { scalar(unsigned(s.size())); out.write(s.data(),s.size()); };
        out << (named ? "TRG2" : "TRG1");
        scalar(Va{7});
        scalar(6u);
        Va id=0;
        for (auto s : {"hkcr","hkcu","hklm","hku","hkcc","hkcu\\old"}) {
            blob(s);
            scalar(++id);
            if (named) {
                blob(id==6 ? "Old" : s);
                blob(id==6 ? "PriorClass" : "");
                scalar(Va{133000000000000000});
            }
            scalar(unsigned(id==6));
        }
        blob("legacy");
        scalar(3u);
        blob("original");
    }
    Process p(prefix);
    p.string(path,u"Old");
    auto key=p.reopen(hkcu,all_access);
    p.memory.write(size,32u);
    check(!p("RegEnumValueA", {key,0,output,size,0,0,0,type})
          && Call(p.memory,{}).narrow(output)=="legacy" && p.memory.read<unsigned>(type)==8,
          "legacy value enumeration");
    auto tag = [&] {
        char magic[4];
        check(bool(std::ifstream(db,std::ios::binary).read(magic,4)),"state header");
        return std::string(magic,4);
    };
    check(tag()==(named ? "TRG2" : "TRG1"), "query rewrote legacy store");
    p.string(name,u"Updated");
    check(!p("RegSetValueExW",{key,name,0,3,0,0}) && tag()=="TRG4", "upgrade on committed update");
    p.string(name,"legacy");
    p.memory.write(size,32u);
    check(!p("RegQueryValueExA",{key,name,0,type,output,size})
          && p.memory.read<Va>(output)==0x6c616e696769726full, "lost original value during upgrade");
    p.memory.write(size,32u);
    check(!p("RegQueryInfoKeyA",{key,output,size,0,0,0,0,0,0,0,0,0})
          && Call(p.memory,{}).narrow(output)==(named ? "PriorClass" : ""), "legacy key class");
}

void notifications(const fs::path& prefix) {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    auto micros = [](auto from) { return std::chrono::duration<double,std::micro>(Clock::now()-from).count(); };
    std::atomic<unsigned> events{};
    Process p(prefix), writer(prefix), isolated(prefix.parent_path() / "unrelated");
    auto key = p.create(hkcu);
    auto right = writer.reopen(hkcu,all_access);
    p.registry.bind_events([&](Va token)->Registry::Event {
        if (token!=42) return {};
        return [&] {
            // Event delivery must not hold the state or registry lock.
            (void)p.registry.watch_stats();
            ++events;
        };
    });
    auto wait_until = [&](auto condition) {
        const auto limit = Clock::now()+2s;
        while (!condition() && Clock::now()<limit) std::this_thread::sleep_for(1ms);
        if (!condition()) {
            p.registry.request_stop();
            throw std::runtime_error("registry notification timeout");
        }
    };
    auto idle = [&] {
        const auto snapshots = p.registry.watch_stats().snapshots;
        const auto start = std::clock();
        std::this_thread::sleep_for(25ms);
        const auto cpu = std::clock()-start;
        check(p.registry.watch_stats().snapshots==snapshots,"idle watcher polled filesystem");
        return 1e6*cpu/CLOCKS_PER_SEC;
    };
    const auto before = idle();
    check(!p.registry.watch_stats().watching,"watcher active without subscribers");
    check(p("RegNotifyChangeKeyValue",{key,0,4,0,1})==6 &&
          !p.registry.watch_stats().watching, "invalid event leaked watcher");
    const auto start = Clock::now();
    check(!p("RegNotifyChangeKeyValue",{key,0,1,42,1}), "name notification");
    const auto arm = micros(start);
    check(p.registry.watch_stats().pending==1 && p.registry.watch_stats().watching,"missing watcher");
    const auto watching = idle();
    isolated.create(hkcu);
    writer.memory.write(data,123u);
    check(!writer("RegSetValueExW",{right,name,0,4,data,4}),"other process set value");
    wait_until([&] { return p.registry.watch_stats().snapshots>0; });
    check(!events,"unrelated prefix or wrong filter signaled");
    writer.string(path,u"Leaf");
    writer.create(right);
    wait_until([&] { return events==1 && !p.registry.watch_stats().watching; });
    const auto after = idle();
    check(!p("RegCloseKey",{key}), "release name watch configuration");
    key = p.reopen(hkcu,16);

    auto synchronous = [&](Va handle, Va mask) {
        return std::async(std::launch::async,[&,handle,mask] {
            return p("RegNotifyChangeKeyValue",{handle,0,mask,0xbad,0});
        });
    };
    auto sync = synchronous(key,4);
    wait_until([&] { return p.registry.watch_stats().pending==1; });
    auto changed = Clock::now();
    check(!writer("RegSetValueExW",{right,name,0,4,data,4}), "identical write");
    wait_until([&] { return sync.wait_for(0s)==std::future_status::ready; });
    check(sync.get()==0, "blocking notification failed");
    const auto latency = micros(changed);
    auto close_wait = synchronous(key,4);
    wait_until([&] { return p.registry.watch_stats().pending==1; });
    check(!p("RegCloseKey",{key}) && close_wait.get()==0, "close left a synchronous wait pending");
    key = p.reopen(hkcu,16);
    check(!p("RegNotifyChangeKeyValue",{key,1,8,42,1}), "key deletion watch");
    writer.string(path,u"Software\\Тест 🧪\\Settings");
    check(!writer("RegDeleteTreeW",{hkcu,path}), "delete watched key");
    writer.create(hkcu);
    wait_until([&] { return events==2; });
    check(p("RegNotifyChangeKeyValue",{key,0,4,42,1})==1018,"deleted handle rearm");
    key = p.reopen(hkcu,16);
    std::vector<std::future<Va>> waits;
    for (unsigned i=0;i<6;++i) waits.push_back(synchronous(key,4));
    wait_until([&] { return p.registry.watch_stats().pending==waits.size(); });
    const auto cancellation = Clock::now();
    std::vector<std::thread> stoppers;
    for (unsigned i=0;i<4;++i) stoppers.emplace_back([&] { p.registry.request_stop(); });
    for (auto& thread : stoppers) thread.join();
    for (auto& waiter : waits) check(waiter.get()==995,"stop did not abort a wait");
    const auto stopped = micros(cancellation);
    wait_until([&] { return !p.registry.watch_stats().watching; });
    check(p("RegNotifyChangeKeyValue",{key,0,4,42,1})==995 && events==2, "stopped registry rearmed");
    std::printf("watcher_arm_us=%.1f sync_change_us=%.1f cancel_six_us=%.1f "
                "idle_cpu_us_25ms_before_during_after=%.1f/%.1f/%.1f idle_state_reads=0\n",
                arm, latency, stopped, before, watching, after);
}

void concurrent_writers(const fs::path& prefix) {
    Process a(prefix), b(prefix);
    const auto left = a.create(hkcu), right = b.reopen(hkcu, all_access);
    a.string(name, u"left");
    b.string(name, u"right");
    std::atomic<bool> start{};
    auto writer = [&](Process& p, Va key, unsigned value) {
        while (!start.load()) std::this_thread::yield();
        for (unsigned i = 0; i < 8; ++i) {
            p.memory.write(data, value + i);
            check(!p("RegSetValueExW", {key, name, 0, 4, data, 4}), "concurrent write failed");
        }
    };
    std::exception_ptr failure;
    std::thread thread([&] {
        try { writer(a, left, 100); }
        catch (...) { failure = std::current_exception(); }
    });
    start = true;
    writer(b, right, 200);
    thread.join();
    if (failure) std::rethrow_exception(failure);
    a.string(name, u"right");
    b.string(name, u"left");
    a.memory.write(size, 4u);
    b.memory.write(size, 4u);
    check(!a("RegQueryValueExW", {left, name, 0, type, output, size}) && a.memory.read<unsigned>(output) == 207,
          "second writer update lost");
    check(!b("RegQueryValueExW", {right, name, 0, type, output, size}) && b.memory.read<unsigned>(output) == 107,
          "first writer update lost");
}

void corruption(const fs::path& prefix) {
    Process p(prefix);
    p.create(hkcu);
    const auto db = prefix / ".transmute" / "registry-v1";
    for (auto bytes : {"TRG1", "TRG2", "TRG3", "unknown", ""}) {
        std::ofstream(db, std::ios::binary | std::ios::trunc) << bytes;
        check(p("RegOpenKeyExW", {hkcu, path, 0, read_key, result}) == 1009, "malformed state accepted");
        check(fs::file_size(db) == std::char_traits<char>::length(bytes), "corruption overwritten");
    }
    try {
        p.files.remove(u".TRANSMUTE\\registry-v1");
        throw std::runtime_error("exposed prefix metadata");
    } catch (const FileError& error) { check(error.code == 5, "invalid metadata error"); }
}

void confinement(const fs::path& scratch) {
    const auto outside = scratch / "outside", prefix = scratch / "blocked";
    fs::create_directory(outside);
    fs::create_directory(prefix);
    fs::create_directory_symlink(outside, prefix / ".transmute");
    Process p(prefix);
    check(p("RegCreateKeyExW", {hkcu, path, 0, 0, 0, all_access, 0, result, disposition}) == 5 &&
          fs::is_empty(outside), "registry wrote through a symlink");
}

template<class Operation>
void rejected(unsigned expected, Operation operation) {
    try { operation(); }
    catch (const FileError& error) {
        check(error.code == expected, "incorrect pending move failure");
        return;
    }
    throw std::runtime_error("accepted unsafe pending move");
}

void pending_moves(const fs::path& prefix) {
    const auto start = std::chrono::steady_clock::now();
    fs::create_directories(prefix / "first");
    std::ofstream(prefix / "first/source") << "abc";
    std::ofstream(prefix / "retry") << "xyz";
    {
        Files files(prefix);
        files.set_current_directory(u"first");
        files.defer_move(u"source",u"..\\middle",false);
        // The intermediate source does not exist when the move is scheduled.
        files.defer_move(u"C:\\middle",u"C:\\Край",false);
        files.defer_move(u"C:\\first",{},false);
        files.defer_move(u"C:\\first\\missing",{},false);
        files.defer_move(u"C:\\retry",u"C:\\missing-parent\\ok",false);
        rejected(5,[&] { files.defer_move(u"C:\\",{},false); });
        rejected(5,[&] { files.defer_move(u"source",u"..\\..\\outside",false); });
        rejected(5,[&] { files.defer_move(u"source",u"\\\\remote\\volume\\x",false); });
        rejected(5,[&] { files.defer_move(u"C:\\.transmute\\registry-v1",{},false); });
        check(fs::exists(prefix / "first/source") && !fs::exists(prefix / "middle"),"queue ran too early");
    }
    Files reboot(prefix);
    const auto applied = reboot.apply_pending_moves();
    check(applied.applied == 3 && applied.missing == 1 && applied.failed == 1 && applied.first_error == 3,
          "pending order or missing destination parent");
    std::string test;
    check((std::ifstream(prefix / "Край") >> test) && test == "abc" && !fs::exists(prefix / "first"),
          "queued relative path resolution");
    fs::create_directory(prefix / "missing-parent");
    const auto retry = reboot.apply_pending_moves();
    check(retry.applied == 1 && !retry.missing && !retry.failed && !retry.first_error &&
          (std::ifstream(prefix / "missing-parent/ok") >> test) && test == "xyz", "pending retry");
    const auto none = reboot.apply_pending_moves();
    check(!none.applied && !none.missing && !none.failed && !none.first_error, "non-idempotent replay");
    std::printf("pending_move_replay_us=%.1f\n",std::chrono::duration<double,std::micro>(
        std::chrono::steady_clock::now() - start).count());
}

void pending_confinement(const fs::path& scratch) {
    const auto root = scratch / "queued", outside = scratch / "foreign";
    fs::create_directories(root / "dir");
    fs::create_directory(outside);
    std::ofstream(outside / "owned") << "owned";
    std::ofstream(root / "dir/owned") << "local";
    std::ofstream(root / "move-me") << "move";
    Files files(root);
    files.defer_move(u"dir\\owned",{},false);
    files.defer_move(u"move-me",u"dir\\replaced",true);
    fs::rename(root / "dir",root / "held");
    fs::create_directory_symlink(outside,root / "dir");
    rejected(5,[&] { files.defer_move(u"dir\\owned",{},false); });
    const auto denied = files.apply_pending_moves();
    check(denied.failed == 2 && denied.first_error == 5 && !denied.applied &&
          !fs::exists(outside / "replaced"),"deferred operation followed a substituted directory");
    std::string contents;
    check((std::ifstream(outside / "owned") >> contents) && contents == "owned", "deleted outside prefix");
    fs::remove(root / "dir");
    fs::rename(root / "held",root / "dir");
    check(files.apply_pending_moves().applied == 2 && (std::ifstream(root / "dir/replaced") >> contents) &&
          contents == "move", "retry after directory restoration");
    fs::create_hard_link(outside / "owned",root / "linked");
    rejected(5,[&] { files.defer_move(u"linked",{},false); });
}

// What setup leaves behind, both registry views, volatile keys, renaming and
// copying.
void tree_services(const fs::path& prefix) {
    Process p(prefix);
    auto& m = p.memory;
    const auto status = [&](Va root, std::u16string_view text, Va access) {
        std::u16string copy(text);
        m.write(path,copy.c_str(),copy.size()*2+2);
        return p("RegOpenKeyExW",{root,path,0,access,result});
    };
    const auto make = [&](Va root, std::u16string_view text, unsigned options, Va access) {
        std::u16string copy(text);
        m.write(path,copy.c_str(),copy.size()*2+2);
        check(!p("RegCreateKeyExW",{root,path,0,0,options,access,0,result,disposition}),"create in a view");
        return m.read<Va>(result);
    };
    check(!status(hklm,u"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",read_key),"Windows version key");
    p.string(name,u"CurrentBuild");
    m.write(size,64u);
    check(!p("RegQueryValueExW",{m.read<Va>(result),name,0,type,output,size}) &&
          Call(m,{}).wide(output)==u"19045","Windows build number");

    // KEY_WOW64_32KEY and KEY_WOW64_64KEY reach separate keys below Software.
    constexpr Va view64 = 0x100, view32 = 0x200;
    make(hklm,u"Software\\Vendor",0,all_access|view32);
    check(status(hklm,u"Software\\Vendor",read_key|view64)==2 && status(hklm,u"Software\\Vendor",read_key)==2,
          "a 32-bit key showed in the 64-bit view");
    check(!status(hklm,u"Software\\Wow6432Node\\Vendor",read_key) && !status(hklm,u"Software\\Vendor",read_key|view32),
          "32-bit view path");
    check(status(hklm,u"Software",read_key|view32|view64)==87,"both views at once");

    // A volatile key cannot hold a permanent one, and other processes see it.
    const auto temporary = make(hkcu,u"Session",1,all_access);
    p.string(path,u"Permanent");
    check(p("RegCreateKeyExW",{temporary,path,0,0,0,all_access,0,result,0})==1021,"permanent child of a volatile key");
    make(temporary,u"Child",1,all_access);
    Process other(prefix);
    other.string(path,u"Session\\Child");
    check(!other("RegOpenKeyExW",{hkcu,path,0,read_key,result}),"volatile key in another process");

    const auto tree = make(hkcu,u"Tree",0,all_access);
    const auto leaf = make(tree,u"Branch\\Leaf",0,all_access);
    p.string(name,u"Value");
    m.write(data,7u);
    check(!p("RegSetValueExW",{leaf,name,0,4,data,4}),"value in the tree");
    p.string(path,u"Branch");
    p.string(name,u"Limb");
    check(!p("RegRenameKey",{tree,path,name}),"rename a key with children");
    check(status(tree,u"Branch",read_key)==2 && !status(tree,u"limb\\leaf",read_key),"tree after the rename");
    m.write(size,4u);
    p.string(name,u"Value");
    check(!p("RegQueryValueExW",{leaf,name,0,0,output,size}) && m.read<unsigned>(output)==7,
          "open handle follows the renamed key");
    const auto copy = make(hkcu,u"Copy",0,all_access);
    check(!p("RegCopyTreeW",{tree,0,copy}) && !status(copy,u"Limb\\Leaf",read_key),"copied tree");
    m.write(size,4u);
    m.write(output,0u);
    check(!p("RegQueryValueExW",{m.read<Va>(result),name,0,0,output,size}) && m.read<unsigned>(output)==7,"copied value");
}

void forged_moves(const fs::path& prefix) {
    Process p(prefix);
    p.string(path,u"SYSTEM\\CurrentControlSet\\Control\\Session Manager");
    p.string(name,u"PendingFileRenameOperations");
    const auto key = p.create(hklm,2); // every prefix starts with this key
    std::ofstream(prefix / "keep") << "abc";
    auto inject = [&](unsigned kind, const auto& text, unsigned bytes) {
        p.string(data,text);
        check(!p("RegSetValueExW",{key,name,0,kind,data,bytes}),"install malformed deferred operation");
    };
    constexpr char16_t unsafe[] = u"C:\\keep\0\0C:\\..\\foreign\0\0";
    inject(7,unsafe,sizeof unsafe);
    rejected(5,[&] { (void)p.files.apply_pending_moves(); });
    check(fs::exists(prefix / "keep"), "executed a partial batch before validation");
    constexpr char16_t metadata[] = u"C:\\keep\0C:\\.TRANSMUTE\\registry-v1\0";
    inject(7,metadata,sizeof metadata);
    rejected(5,[&] { (void)p.files.apply_pending_moves(); });
    constexpr char16_t odd[] = u"C:\\keep\0\0";
    for (unsigned bytes : {1u,3u,unsigned(sizeof odd - 4)}) {
        inject(7,odd,bytes);
        rejected(13,[&] { (void)p.files.apply_pending_moves(); });
    }
    inject(1,odd,sizeof odd);
    rejected(13,[&] { p.files.defer_move(u"keep",{},false); });
    rejected(13,[&] { (void)p.files.apply_pending_moves(); });
    check(fs::exists(prefix / "keep"),"corrupt queue removed original");
    // A final empty destination may coincide with the MULTI_SZ terminator.
    // Accept the two-terminator form documented for a single deletion too.
    constexpr char16_t one_delete[] = u"\\??\\c:\\keep\0";
    inject(7,one_delete,sizeof one_delete);
    const auto removed = p.files.apply_pending_moves();
    check(removed.applied == 1 && !removed.failed && !fs::exists(prefix / "keep"), "REG_MULTI_SZ deletion");
    std::ofstream(prefix / "keep") << "abc";
    constexpr char16_t empty[] = u"\0";
    inject(7,empty,sizeof empty);
    const auto idle = p.files.apply_pending_moves();
    check(!idle.applied && !idle.failed && !idle.missing && fs::exists(prefix / "keep"), "empty pending list");
    const auto registry = prefix / ".transmute/registry-v1";
    std::ofstream(registry,std::ios::trunc) << "TRG1";
    rejected(1009,[&] { (void)p.files.apply_pending_moves(); });
    check(fs::file_size(registry)==4 && fs::exists(prefix / "keep"),"corrupt state was overwritten");
}

void pending_concurrent(const fs::path& prefix) {
    Files first(prefix), second(prefix);
    for (unsigned i = 0; i < 16; ++i) std::ofstream(prefix / std::to_string(i)) << i;
    auto queue = [](Files& files,unsigned start) {
        for (auto i = start; i < 16; i += 2) files.defer_move(utf16(std::to_string(i)),{},false);
    };
    auto task = std::async(std::launch::async,queue,std::ref(first),0);
    queue(second,1);
    task.get();
    auto reboot = std::async(std::launch::async,[&] { return first.apply_pending_moves(); });
    const auto a = second.apply_pending_moves(), b = reboot.get();
    check(a.applied + b.applied == 16 && !a.missing && !b.missing && !a.failed && !b.failed,
          "concurrent pending updates lost or duplicated");
    for (unsigned i = 0; i < 16; ++i) check(!fs::exists(prefix / std::to_string(i)), "unapplied queued delete");
}

void pending_metadata(const fs::path& scratch) {
    const auto sentinel = scratch / "preserve";
    std::ofstream(sentinel) << "owned";
    for (unsigned i = 0; i < 4; ++i) {
        const auto prefix = scratch / ("reboot-hostile-" + std::to_string(i));
        fs::create_directories(prefix / ".transmute");
        const auto state = prefix / ".transmute" / (i & 1 ? "registry-v1" : "lock");
        if (i < 2) fs::create_symlink(sentinel,state);
        else fs::create_hard_link(sentinel,state);
        Files files(prefix);
        rejected(5,[&] { files.defer_move(u"owned",{},false); });
        rejected(5,[&] { (void)files.apply_pending_moves(); });
    }
    std::string contents;
    check((std::ifstream(sentinel) >> contents) && contents == "owned", "prefix metadata followed a link");
}

} // namespace

int main(int argc, char** argv) try {
    Scratch scratch(argc > 1 ? fs::path(argv[1]) : fs::current_path());
    const auto prefix = scratch.path / "prefix";
    const auto start = std::chrono::steady_clock::now();
    seed(prefix);
    Process separate(scratch.path / "other");
    check(separate("RegOpenKeyExW", {hkcu, path, 0, read_key, result}) == 2, "prefix isolation");
    verify(prefix);
    Process restored(prefix);
    check(restored("RegOpenKeyExW", {hkcu, path, 0, read_key, result}) == 2, "deletion not persistent");
    check(restored.reopen(hklm) != 0, "tree deletion leaked into HKLM");
    try {
        restored.files.find(u"*");
        throw std::runtime_error("registry metadata exposed");
    } catch (const FileError& e) { check(e.code == 2, "unexpected listing error"); }
    pending_moves(scratch.path / "delayed");
    pending_confinement(scratch.path);
    pending_concurrent(scratch.path / "concurrent-moves");
    pending_metadata(scratch.path);
    forged_moves(scratch.path / "forged");
    confinement(scratch.path);
    concurrent_writers(scratch.path / "concurrent");
    enumerate(scratch.path / "enumerate");
    default_values(scratch.path / "defaults");
    tree_services(scratch.path / "trees");
    legacy_registry(scratch.path / "legacy",false);
    legacy_registry(scratch.path / "named",true);
    notifications(scratch.path / "notify");
    corruption(scratch.path / "corrupt");
    std::printf("registry_reopen_delete_us=%.1f\n", std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "registry: %s\n", e.what());
    return 1;
}
