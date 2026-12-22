// Owned Win64 guest declarations. No CRT, SDK headers or host locale data.
#include "api.h"

IMPORT int EnumSystemLocalesA(int (*)(char*), u32);
IMPORT int EnumSystemLocalesW(int (*)(u16*), u32);
IMPORT int LCIDToLocaleName(u32, u16*, int, u32);
IMPORT int EnumSystemLocalesEx(int (*)(u16*,u32,u64), u32, u64, void*);
IMPORT int EnumSystemCodePagesA(int (*)(char*), u32);
IMPORT int EnumSystemCodePagesW(int (*)(u16*), u32);
IMPORT int EnumDateFormatsA(int (*)(char*), u32, u32);
IMPORT int EnumDateFormatsW(int (*)(u16*), u32, u32);
IMPORT int EnumDateFormatsExA(int (*)(char*,u32), u32, u32);
IMPORT int EnumDateFormatsExW(int (*)(u16*,u32), u32, u32);
IMPORT int EnumDateFormatsExEx(int (*)(u16*,u32,u64), const u16*, u32, u64);
IMPORT int EnumTimeFormatsA(int (*)(char*), u32, u32);
IMPORT int EnumTimeFormatsW(int (*)(u16*), u32, u32);
IMPORT int EnumTimeFormatsEx(int (*)(u16*,u64), const u16*, u32, u64);
IMPORT int GetNumberFormatA(u32,u32,const char*,const void*,char*,int);
IMPORT int GetNumberFormatW(u32,u32,const u16*,const void*,u16*,int);
IMPORT int GetNumberFormatEx(const u16*,u32,const u16*,const void*,u16*,int);
IMPORT int GetCurrencyFormatA(u32,u32,const char*,const void*,char*,int);
IMPORT int GetCurrencyFormatW(u32,u32,const u16*,const void*,u16*,int);
IMPORT int GetCurrencyFormatEx(const u16*,u32,const u16*,const void*,u16*,int);
IMPORT int GetLocaleInfoEx(const u16*,u32,u16*,int);
IMPORT u32 LocaleNameToLCID(const u16*,u32);
IMPORT int IsValidCodePage(u32);

#define CHECK(test) do { if (!(test)) return __LINE__; } while (0)
#define FAILS(call, code) do { SetLastError(0xabcd); CHECK(!(call) && GetLastError() == (code)); } while (0)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define COOKIE 0xfedcba9876543210ull

typedef struct {
    u32 digits, leading, grouping;
    const void *decimal, *thousands;
    u32 negative;
} Number;
typedef struct {
    u32 digits, leading, grouping;
    const void *decimal, *thousands;
    u32 negative, positive;
    const void *symbol;
} Currency;
_Static_assert(sizeof(Number) == 40 && sizeof(Currency) == 48, "Win64 NLS layouts");

static int same(const u16* a, const u16* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static u32 bad, lcids, pages, page_mask, stop_at, names, nested, name_mask;
#define CALLBACK_CHECK(test) do { if (!(test)) { bad = __LINE__; return 0; } } while (0)

static int lcid_a(char* s) {
    for (u32 i = 0; i < sizeof("00000409"); ++i) CALLBACK_CHECK(s[i] == "00000409"[i]);
    ++lcids;
    return 0;
}

// English comes first; any other identifier must be one that has a name.
static u32 others, sorts;
static int lcid_w(u16* s) {
    if (same(s, L"00000409")) {
        CALLBACK_CHECK(!others);
        ++lcids;
        return 1;
    }
    u32 id = 0;
    u16 name[85];
    for (u32 i = 0; i < 8; ++i) {
        CALLBACK_CHECK((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'A' && s[i] <= 'F'));
        id = id * 16 + (s[i] <= '9' ? s[i] - '0' : s[i] - 'A' + 10);
    }
    CALLBACK_CHECK(!s[8] && LCIDToLocaleName(id, name, 85, 0) && LocaleNameToLCID(name, 0) == id);
    ++*(id >> 16 ? &sorts : &others);
    return 1;
}

static int page(u32 cp) {
    u32 bit = cp == 437 ? 1 : cp == 1252 ? 2 : cp == 20127 ? 4 : cp == 65001 ? 8 : 16;
    CALLBACK_CHECK((bit == 16 || !(page_mask & bit)) && IsValidCodePage(cp));
    page_mask |= bit;
    if (++pages != stop_at) return 1;
    SetLastError(0x1234);
    return 0;
}

static int page_a(char* s) {
    u32 cp = 0;
    for (; *s; ++s) {
        CALLBACK_CHECK(*s >= '0' && *s <= '9' && cp < 10000);
        cp = cp * 10 + *s - '0';
    }
    return page(cp);
}

static int page_w(u16* s) {
    u32 cp = 0;
    for (; *s; ++s) {
        CALLBACK_CHECK(*s >= '0' && *s <= '9' && cp < 10000);
        cp = cp * 10 + *s - '0';
    }
    return page(cp);
}

static int inner(u16* name, u32 flags, u64 context) {
    CALLBACK_CHECK(context == ~COOKIE && flags == 0x21 && same(name, L"en-US"));
    ++nested;
    return 0;
}

static int named(u16* name, u32 flags, u64 context) {
    u16 text[32];
    u32 neutral = 9;
    const int is_en = same(name, L"en");
    if (!is_en && !same(name, L"en-US")) { // a language or a country of another
        CALLBACK_CHECK(context == COOKIE && (flags == 0x11 || flags == 0x21) && LocaleNameToLCID(name, 0x08000000));
        CALLBACK_CHECK(GetLocaleInfoEx(name, 0x20000071, (u16*)&neutral, 2) == 2 && neutral == (u32)(flags == 0x11));
        ++others;
        return 1;
    }
    const u32 bit = is_en ? 1 : 2;
    CALLBACK_CHECK(context == COOKIE && !(name_mask & bit));
    CALLBACK_CHECK(flags == (is_en ? 0x11 : 0x21));
    CALLBACK_CHECK(LocaleNameToLCID(name, 0x08000000) == (is_en ? 9 : 0x409));
    CALLBACK_CHECK(GetLocaleInfoEx(name, 0x20000071, (u16*)&neutral, 2) == 2 && neutral == (u32)is_en);
    CALLBACK_CHECK(GetLocaleInfoEx(name, 0x6d, text, 32) && same(text, is_en ? L"" : L"en"));
    CALLBACK_CHECK(EnumSystemLocalesEx(inner, 0x20, ~COOKIE, 0));
    // The nested call must not overwrite this callback's UTF-16 string.
    CALLBACK_CHECK(same(name, is_en ? L"en" : L"en-US"));
    CALLBACK_CHECK(GetCurrencyFormatEx(name, 0, L"-999.995", 0, text, 32) && same(text, L"($1,000.00)"));
    name_mask |= bit;
    return ++names != stop_at;
}

static const u16* expected_pattern;
static u32 patterns;

static int pattern_a(char* s) {
    for (u32 i = 0;; ++i) {
        CALLBACK_CHECK(s[i] == expected_pattern[i]);
        if (!s[i]) break;
    }
    ++patterns;
    return 0;
}

static int pattern_w(u16* s) {
    CALLBACK_CHECK(same(s, expected_pattern));
    ++patterns;
    return 0;
}

static int date_a(char* s, u32 calendar) {
    CALLBACK_CHECK(calendar == 1);
    return pattern_a(s);
}
static int date_w(u16* s, u32 calendar) {
    CALLBACK_CHECK(calendar == 1);
    return pattern_w(s);
}
static int date_ex(u16* s, u32 calendar, u64 context) {
    CALLBACK_CHECK(context == COOKIE);
    return date_w(s, calendar);
}
static int time_ex(u16* s, u64 context) {
    CALLBACK_CHECK(context == COOKIE);
    return pattern_w(s);
}

static int enumerations(void) {
    CHECK(EnumSystemLocalesA(lcid_a, 0) && EnumSystemLocalesW(lcid_w, 1));
    CHECK(EnumSystemLocalesA(lcid_a, 2) && EnumSystemLocalesW(lcid_w, 5) && lcids == 4 && !others && sorts);
    CHECK(EnumSystemLocalesW(lcid_w, 2) && lcids == 5 && others > 100);
    sorts = others = 0;
    CHECK(EnumSystemLocalesW(lcid_w, 4) && lcids == 5 && sorts && !others);
    FAILS(EnumSystemLocalesA(lcid_a, 3), 1004);
    FAILS(EnumSystemLocalesW(0, 0), 87);
    FAILS(EnumSystemLocalesEx(named, 8, COOKIE, 0), 1004);
    FAILS(EnumSystemLocalesEx(named, 0, COOKIE, (void*)1), 87);
    FAILS(EnumSystemCodePagesA(page_a, 0), 1004);
    FAILS(EnumSystemCodePagesW(page_w, 3), 1004);
    FAILS(EnumSystemCodePagesW(0, 1), 87);
    FAILS(EnumSystemCodePagesA((int (*)(char*))1, 1), 998);
    CHECK(!pages && !names);
    CHECK(EnumSystemCodePagesA(page_a, 1) && pages > 40 && page_mask == 31);
    pages = page_mask = 0;
    CHECK(EnumSystemCodePagesW(page_w, 2) && pages > 40 && page_mask == 31);
    pages = page_mask = 0;
    stop_at = 2;
    CHECK(EnumSystemCodePagesW(page_w, 1) && pages == 2 && GetLastError() == 0x1234);
    stop_at = 1;
    CHECK(EnumSystemLocalesEx(named, 0, COOKIE, 0) && names == 1 && nested == 1);
    stop_at = 0;
    static const u32 filters[][2] = {{0,3}, {1,3}, {0x10,1}, {0x20,2}, {0x30,3}, {2,0}, {4,0}};
    for (u32 i = 0; i < COUNT(filters); ++i) {
        names = nested = name_mask = 0;
        CHECK(EnumSystemLocalesEx(named, filters[i][0], COOKIE, 0));
        CHECK(name_mask == filters[i][1] && names == nested);
    }
    expected_pattern = L"M/d/yyyy";
    CHECK(EnumDateFormatsA(pattern_a, 0x400, 1));
    expected_pattern = L"dddd, dd MMMM yyyy";
    CHECK(EnumDateFormatsW(pattern_w, 0x7f, 2));
    expected_pattern = L"MMMM yyyy";
    CHECK(EnumDateFormatsExA(date_a, 0x409, 8));
    expected_pattern = L"MMMM d";
    CHECK(EnumDateFormatsExW(date_w, 0x800, 0x80));
    expected_pattern = L"MM/dd/yyyy";
    CHECK(EnumDateFormatsExEx(date_ex, L"", 1, COOKIE));
    expected_pattern = L"h:mm:ss tt";
    CHECK(EnumTimeFormatsA(pattern_a, 0x409, 0x40000000));
    expected_pattern = L"HH:mm";
    CHECK(EnumTimeFormatsW(pattern_w, 0x7f, 2));
    expected_pattern = L"h:mm tt";
    CHECK(EnumTimeFormatsEx(time_ex, 0, 2, COOKIE));
    FAILS(EnumDateFormatsExEx(date_ex, L"en", 3, 0), 1004);
    FAILS(EnumTimeFormatsA(pattern_a, 0x409, 2), 1004);
    FAILS(EnumTimeFormatsEx(time_ex, (const u16*)1, 0, COOKIE), 998);
    CHECK(patterns == 8);
    return bad;
}

static int errors(void) {
    char out[64];
    u16 text[64];
    static Currency fmt = {2,1,3,".",",",1,0,"USD"};
    static const char* const malformed[] = {"", "-", ".", "-.", "+1", " 1", "1,23", "1e2",
                                            "--3", "1.2.3", "1.125x", "2-", "½"};
    for (u32 i = 0; i < COUNT(malformed); ++i)
        FAILS(GetNumberFormatA(0x409, 0, malformed[i], 0, out, 64), 87);
    FAILS(GetNumberFormatA(0x409, 1, "1", 0, out, 64), 1004);
    FAILS(GetCurrencyFormatA(0x409, 0x80000000, "1", &fmt, out, 64), 1004);
    FAILS(GetCurrencyFormatEx(L"xx", 0, L"1", 0, text, 64), 87);
    FAILS(GetNumberFormatW(0xdead, 0, L"1", 0, text, 64), 87);
    FAILS(GetNumberFormatEx(0, 0, 0, 0, text, 64), 87);
    FAILS(GetCurrencyFormatW(0x409, 0, L"1", 0, 0, 2), 87);
    FAILS(GetNumberFormatA(0x409, 0, "1", 0, out, -1), 87);
    FAILS(GetCurrencyFormatA(0x409, 0, (char*)1, 0, out, 64), 998);
    FAILS(GetNumberFormatEx(0, 0, L"1", (void*)1, text, 64), 998);
    FAILS(GetCurrencyFormatW(0x409, 0, L"1", 0, (u16*)1, 64), 998);
    CHECK(GetNumberFormatEx(L"", 0, L"1", 0, (u16*)1, 0) == 5);
    CHECK(GetNumberFormatW(0x7f, 0, L"1", 0, text, 5) == 5 && same(text, L"1.00"));
    CHECK(GetCurrencyFormatEx(0, 0, L"1", 0, text, 6) == 6 && same(text, L"$1.00"));
    fmt.digits = 10;
    FAILS(GetNumberFormatA(0x409, 0, "1", &fmt, out, 64), 87);
    fmt.digits = 2; fmt.leading = 2;
    FAILS(GetCurrencyFormatA(0x409, 0, "1", &fmt, out, 64), 87);
    fmt.leading = 1; fmt.grouping = 302; // a zero between widths is a group without digits
    CHECK(GetNumberFormatA(0x409, 0, "1", &fmt, out, 64));
    fmt.grouping = 3; fmt.negative = 5;
    FAILS(GetNumberFormatA(0x409, 0, "1", &fmt, out, 64), 87);
    fmt.negative = 16;
    FAILS(GetCurrencyFormatA(0x409, 0, "1", &fmt, out, 64), 87);
    fmt.negative = 1; fmt.positive = 4;
    FAILS(GetCurrencyFormatA(0x409, 0, "1", &fmt, out, 64), 87);
    fmt.positive = 0; fmt.symbol = (void*)1;
    FAILS(GetCurrencyFormatA(0x409, 0, "1", &fmt, out, 64), 998);
    fmt.symbol = "\xc0\xaf";
    FAILS(GetCurrencyFormatA(0x409, 0, "1", &fmt, out, 64), 1113);
    fmt.decimal = "long";
    FAILS(GetNumberFormatA(0x409, 0, "1", &fmt, out, 64), 87);
    fmt.decimal = 0;
    FAILS(GetNumberFormatA(0x409, 0, "1", &fmt, out, 64), 87);
    static const u16 broken[] = {0xd800,0};
    fmt.decimal = L"."; fmt.thousands = broken; fmt.symbol = L"$";
    FAILS(GetCurrencyFormatEx(0, 0, L"1000", &fmt, text, 64), 1113);

    u8* block = VirtualAlloc(0, 8192, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    u32 old;
    CHECK(block && VirtualProtect(block + 4096, 4096, 1, &old));
    u32* tail = (u32*)(block + 4092);
    *tail = 0xdeadbeef;
    FAILS(GetCurrencyFormatEx(0, 0, L"1", 0, (u16*)tail, 6), 998);
    CHECK(*tail == 0xdeadbeef);
    FAILS(GetNumberFormatA(0x409, 0, "1", 0, (char*)tail, 5), 998);
    CHECK(*tail == 0xdeadbeef);
    Number* edge = (Number*)(block + 4096 - sizeof(Number));
    edge->digits = 2; edge->leading = 1; edge->grouping = 3;
    edge->decimal = L"."; edge->thousands = L","; edge->negative = 1;
    CHECK(GetNumberFormatW(0x409, 0, L"-1000", edge, text, 64) && same(text, L"-1,000.00"));
    FAILS(GetCurrencyFormatW(0x409, 0, L"1", edge, text, 64), 998);
    CHECK(VirtualFree(block, 0, MEM_RELEASE));
    return 0;
}

typedef struct {
    u32 currency, digits, leading, grouping, negative, positive;
    char value[80];
} Case;
_Static_assert(sizeof(Case) == 104, "Python record");

static int format(const Case* row, u32 variant, const u16* wide, void* output, int capacity) {
    const Currency fmt = {row->digits, row->leading, row->grouping,
        variant ? (const void*)L"٫·" : (const void*)"٫·",
        variant ? (const void*)L"\u202f" : (const void*)"\u202f", row->negative, row->positive,
        variant ? (const void*)L"💶€" : (const void*)"💶€"};
    const Currency* custom = row->digits == ~0u ? 0 : &fmt;
    if (variant == 0)
        return row->currency ? GetCurrencyFormatA(0x400, 0, row->value, custom, output, capacity)
                             : GetNumberFormatA(0x400, 0, row->value, custom, output, capacity);
    if (variant == 1) {
        u32 flags = custom ? 0 : 0x80000000;
        return row->currency ? GetCurrencyFormatW(0x800, flags, wide, custom, output, capacity)
                             : GetNumberFormatW(0x800, flags, wide, custom, output, capacity);
    }
    return row->currency ? GetCurrencyFormatEx(L"EN-us", 0, wide, custom, output, capacity)
                         : GetNumberFormatEx(L"EN-us", 0, wide, custom, output, capacity);
}

static int exercise(const Case* row) {
    u16 wide[80], output[512];
    u8* bytes = (u8*)output;
    for (u32 i = 0; i < COUNT(wide); ++i) wide[i] = (u8)row->value[i];
    CHECK(!wide[79]);
    for (u32 variant = 0; variant < 3; ++variant) {
        int n = format(row, variant, wide, 0, 0);
        CHECK(n > 1 && n < (int)COUNT(output));
        u32 size = n * (variant ? 2 : 1);
        bytes[0] = bytes[size-1] = bytes[size] = 0x5a;
        FAILS(format(row, variant, wide, output, n-1), 122);
        CHECK(bytes[0] == 0x5a && bytes[size-1] == 0x5a);
        CHECK(format(row, variant, wide, output, n) == n);
        CHECK(!bytes[size-1] && bytes[size] == 0x5a);
        CHECK(print_text((const char*)bytes, size));
    }
    return 0;
}

u32 entry(void) {
    int failure = enumerations();
    if (failure) return failure;
    failure = errors();
    if (failure) return failure;
    handle file = CreateFileW(L"C:\\vectors.bin", 0x80000000, 1, 0, 3, 0, 0);
    CHECK(file != (handle)-1);
    static Case rows[32];
    u32 size;
    for (;;) {
        CHECK(ReadFile(file, rows, sizeof(rows), &size, 0) && !(size % sizeof(Case)));
        if (!size) break;
        for (u32 i = 0; i < size / sizeof(Case); ++i) {
            failure = exercise(rows + i);
            if (failure) return failure;
        }
    }
    CHECK(CloseHandle(file));
    return 0;
}
