#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/registry.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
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
    std::jthread thread([&] {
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
    for (auto bytes : {"TRG1", "unknown", ""}) {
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
    confinement(scratch.path);
    concurrent_writers(scratch.path / "concurrent");
    corruption(scratch.path / "corrupt");
    std::printf("registry_reopen_delete_us=%.1f\n", std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "registry: %s\n", e.what());
    return 1;
}
