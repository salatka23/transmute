#include "win64/runtime/locale.hpp"
#include "win64/abi/call.hpp"

#include <array>
#include <chrono>
#include <iostream>

using namespace transmute::win64;

namespace {

void require(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

// January 1, 2000 was a Saturday. Walk one Gregorian 400-year cycle without
// sharing the runtime's calendar algorithm or any host locale facilities.
void civil_cycle(Memory& memory) {
    constexpr Va date = 0x10000, format = 0x10020, output = 0x10060;
    constexpr std::string_view names[]{"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};
    constexpr unsigned lengths[]{31,28,31,30,31,30,31,31,30,31,30,31};
    std::array<Va, 6> args{0x409,0,date,format,output,4};
    Call call(memory,args);
    memory.write(format,"ddd",4);
    unsigned counter = 0;
    for (unsigned year = 2000; year < 2400; ++year) {
        const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
        for (unsigned month = 1; month <= 12; ++month) {
            const unsigned last = lengths[month-1] + (month == 2 && leap);
            for (unsigned day = 1; day <= last+1; ++day) {
                using Word = std::uint16_t;
                memory.write(date, std::array<Word,8>{Word(year),Word(month),999,Word(day),99,99,99,9999});
                const auto n = Locale::dispatch("GetDateFormatA", call);
                if (day > last) {
                    require(n == 0 && call.error() == 87, "invalid day accepted");
                    continue;
                }
                const auto expected = names[(6+counter++)%7];
                require(n == 4 && call.narrow(output) == expected, "weekday mismatch");
            }
        }
    }
    require(counter == 146097, "incorrect length of Gregorian cycle");
}

void boundaries(Memory& memory) {
    constexpr Va input = 0x10000, picture = 0x10040, output = 0x10ffc;
    std::array<Va, 6> args{0x409,0,input,picture,output,5};
    Call call(memory,args);
    memory.write(input, std::array<std::uint16_t,8>{2024,2,0,29,0,0,0,0});
    memory.write(picture, u"'π' d");
    memory.write<unsigned>(output, 0xabcdef01);
    require(Locale::dispatch("GetDateFormatW",call) == 0 && call.error() == 998 &&
            memory.read<unsigned>(output) == 0xabcdef01, "partial write across inaccessible page");
    args[5] = 0;
    require(Locale::dispatch("GetDateFormatW",call) == 5, "UTF-16 size-only query");
    memory.write(picture, "'\xcf\x80' d");
    require(Locale::dispatch("GetDateFormatA",call) == 6, "UTF-8 byte count");
    args[5] = 5;
    require(Locale::dispatch("GetDateFormatA",call) == 0 && call.error() == 122 &&
            memory.read<unsigned>(output) == 0xabcdef01, "short UTF-8 output");
    args[2] = 0x11000;
    require(Locale::dispatch("GetTimeFormatW",call) == 0 && call.error() == 998, "missing input");
}

} // namespace

int main() try {
    const auto start = std::chrono::steady_clock::now();
    Memory memory;
    memory.map(0x10000, 4096, Read | Write);
    civil_cycle(memory);
    boundaries(memory);
    std::cout << "146097 Gregorian dates, 4800 invalid days, UTF-8/16 and page boundaries in "
              << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count()
              << " ms\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "locale test failed: " << e.what() << '\n';
    return 1;
}
