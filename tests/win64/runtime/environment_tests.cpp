#include "win64/abi/call.hpp"
#include "win64/runtime/environment.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/vm.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <initializer_list>
#include <stdexcept>

using namespace transmute::win64;

namespace {

constexpr Va parameters = 0x10000, name = 0x11000, value = 0x12000, output = 0x13000;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Harness {
    Memory memory;
    VirtualMemory vm{memory};
    Environment env{memory, vm};
    unsigned last{};
    Harness() {
        memory.map(parameters, 0x4000, Read | Write);
        const std::string overrides[]{"Custom=a=b", "ТЕСТ=東京 🧪", "empty="};
        env.initialize(parameters, overrides);
    }
    Va operator()(std::string_view service, std::initializer_list<Va> args) {
        Call call(memory, std::span(args.begin(), args.size()));
        call.error(0xfeed);
        check(Environment::supports(service), "API not advertised");
        auto result = env.dispatch(service, call);
        check(bool(result), "environment service unavailable");
        last = call.error();
        return *result;
    }
    template<class T, std::size_t N> void string(Va address, const T (&s)[N]) {
        memory.write(address, s, sizeof(s));
    }
};

void variables(Harness& h) {
    auto& m = h.memory;
    check(h.env.get(u"Path") == u"C:\\Windows\\System32;C:\\Windows" &&
          !h.env.get(u"HOME") && !h.env.get(u"SHELL"), "host environment escaped");
    h.string(name, u"тест");
    check(h("GetEnvironmentVariableW", {name, 0, 0}) == 6, "required UTF-16 units");
    check(h("GetEnvironmentVariableW", {name, output, 5}) == 6, "short UTF-16 output");
    check(h("GetEnvironmentVariableW", {name, output, 6}) == 5 &&
          Call(m, {}).wide(output) == u"東京 🧪", "UTF-16 value");
    h.string(name, "тест");
    check(h("GetEnvironmentVariableA", {name, output, 12}) == 11 &&
          Call(m, {}).narrow(output) == "東京 🧪", "UTF-8 byte count");
    h.string(name, "EMPTY");
    check(!h("GetEnvironmentVariableA", {name, output, 1}) && h.last == 0 &&
          !m.read<char>(output), "empty value treated as missing");
    h.string(name, "custom");
    h.string(value, "%TEMP%");
    check(h("SetEnvironmentVariableA", {name, value}) && h.env.get(u"CUSTOM") == u"%TEMP%", "replace");
    h.string(name, u"%cUSTOM% %NoSuch% %sYsTeMdRiVe% %");
    constexpr char16_t expected[] = u"%TEMP% %NoSuch% C: %";
    check(h("ExpandEnvironmentStringsW", {name, 0, 0}) == std::size(expected) &&
          h("ExpandEnvironmentStringsW", {name, output, 128}) == std::size(expected) &&
          Call(m, {}).wide(output) == expected, "nonrecursive expansion");
    h.string(name, u"A=B");
    check(!h("SetEnvironmentVariableW", {name, value}) && h.last == 87, "invalid environment name");
    h.string(name, u"CUSTOM");
    check(h("SetEnvironmentVariableW", {name, 0}), "delete");
    check(!h("GetEnvironmentVariableW", {name, output, 128}) && h.last == 203, "missing variable");
    h.string(name, u"SystemRoot");
    check(!h("GetEnvironmentVariableW", {name, 0x13fff, 128}) && h.last == 998, "invalid output");
}

void blocks(Harness& h) {
    auto& m = h.memory;
    const auto original = h.env.snapshot();
    check(original.ends_with(std::u16string_view(u"\0\0", 2)), "missing double NUL");
    const auto peb_value = m.read<Va>(parameters + 0x80);
    check(Environment::read_block(m, peb_value, true) == original, "PEB environment does not match");
    const auto w = h("GetEnvironmentStringsW", {}), a = h("GetEnvironmentStrings", {});
    check(a && w && w != peb_value && Environment::read_block(m, a, false) == original &&
          Environment::read_block(m, w, true) == original, "independent snapshots");
    h.string(name, "New");
    h.string(value, "x=y");
    check(h("SetEnvironmentVariableA", {name, value}), "add");
    check(Environment::read_block(m, w, true) == original && h.env.snapshot() != original &&
          Environment::read_block(m, m.read<Va>(parameters + 0x80), true) == h.env.snapshot(),
          "snapshot changed or PEB stale");
    check(!h("FreeEnvironmentStringsA", {w}) && !h("FreeEnvironmentStringsW", {peb_value}) &&
          h("FreeEnvironmentStringsW", {w}) && !h("FreeEnvironmentStringsW", {w}) &&
          h("FreeEnvironmentStringsA", {a}), "invalid free or double free");
    for (bool wide : {false, true}) {
        auto array = h.env.crt_array(wide);
        std::u16string built;
        for (auto p = array; const auto ptr = m.read<Va>(p); p += 8) {
            Call call(m, {});
            built += wide ? call.wide(ptr) : utf16(call.narrow(ptr));
            built.push_back(0);
        }
        built.push_back(0);
        check(built == h.env.snapshot(), "CRT array mismatch");
    }
    h.string(name, u"=C:=C:\\dir\0B=2\0A=1\0");
    auto custom = Environment::read_block(m, name, true);
    check(custom == std::u16string_view(u"=C:=C:\\dir\0A=1\0B=2\0\0", 20), "sorted child block");
    h.string(name, "bad\0");
    try {
        Environment::read_block(m, name, false);
        throw std::runtime_error("invalid child block accepted");
    } catch (const FileError& error) { check(error.code == 87, "bad child block error"); }
}

} // namespace

int main() try {
    const auto start = std::chrono::steady_clock::now();
    Harness h;
    variables(h);
    blocks(h);
    Harness independent;
    check(!independent.env.get(u"New") && independent.env.get(u"Custom") == u"a=b", "state shared between guests");
    std::printf("environment_tests_us=%.1f\n", std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "environment: %s\n", e.what());
    return 1;
}
