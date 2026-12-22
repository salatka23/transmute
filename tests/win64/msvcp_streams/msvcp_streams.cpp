// MSVCP140 iostreams, locales, facets, code conversion, _Fiopen, manipulators
// and the concurrency helpers, called through their decorated exports with
// the object layouts MSVC-compiled code uses. Expected behaviour follows the
// C++ standard's iostream, locale and codecvt clauses. A failed check exits
// with its source line.
extern "C" {
#include "api.h"
void* type_identity __asm__("??_7type_info@@6B@") = nullptr;
int _fltused = 0;
IMPORT void* malloc(u64);
IMPORT void free(void*);
IMPORT int fputs(const char*, void*);
IMPORT char* fgets(char*, int, void*);
IMPORT int fclose(void*);
}

#define CHECK(test) do { if (!(test)) ExitProcess(__LINE__); } while (0)

typedef void* P;
typedef long long I64;

#define SB "?$basic_streambuf@DU?$char_traits@D@std@@@std@@"
#define SBA "?$basic_streambuf@DU?$char_traits@D@std@@@"
#define IOS "?$basic_ios@DU?$char_traits@D@std@@@std@@"
#define OS "?$basic_ostream@DU?$char_traits@D@std@@@std@@"
#define OSA "?$basic_ostream@DU?$char_traits@D@std@@@"
#define IS "?$basic_istream@DU?$char_traits@D@std@@@std@@"
#define ISA "?$basic_istream@DU?$char_traits@D@std@@@"
#define FPOS "?AV?$fpos@U_Mbstatet@@@2@"

extern P cout_slot __asm__("__imp_?cout@std@@3V" OSA "1@A");
extern P cin_slot __asm__("__imp_?cin@std@@3V" ISA "1@A");
extern P cerr_slot __asm__("__imp_?cerr@std@@3V" OSA "1@A");
extern P ctype_id_slot __asm__("__imp_?id@?$ctype@D@std@@2V0locale@2@A");

IMPORT P sb_ctor(P) __asm__("??0" SB "IEAA@XZ");
IMPORT void sb_dtor(P) __asm__("??1" SB "UEAA@XZ");
IMPORT void sb_setp(P, char*, char*) __asm__("?setp@" SB "IEAAXPEAD0@Z");
IMPORT void sb_setg(P, char*, char*, char*) __asm__("?setg@" SB "IEAAXPEAD00@Z");
IMPORT char* sb_pptr(P) __asm__("?pptr@" SB "IEBAPEADXZ");
IMPORT char* sb_gptr(P) __asm__("?gptr@" SB "IEBAPEADXZ");
IMPORT int sb_sputc(P, char) __asm__("?sputc@" SB "QEAAHD@Z");
IMPORT I64 sb_sputn(P, const char*, I64) __asm__("?sputn@" SB "QEAA_JPEBD_J@Z");
IMPORT int sb_sgetc(P) __asm__("?sgetc@" SB "QEAAHXZ");
IMPORT int sb_sbumpc(P) __asm__("?sbumpc@" SB "QEAAHXZ");
IMPORT int sb_snextc(P) __asm__("?snextc@" SB "QEAAHXZ");

IMPORT P os_ctor(P, P, bool, int) __asm__("??0" OS "QEAA@PEAV" SBA "1@_N@Z");
IMPORT void os_dtor(P) __asm__("??1" OS "UEAA@XZ");
IMPORT void ios_dtor(P) __asm__("??1" IOS "UEAA@XZ");
IMPORT P os_int(P, int) __asm__("??6" OS "QEAAAEAV01@H@Z");
IMPORT P os_long(P, long) __asm__("??6" OS "QEAAAEAV01@J@Z");
IMPORT P os_ull(P, unsigned long long) __asm__("??6" OS "QEAAAEAV01@_K@Z");
IMPORT P os_double(P, double) __asm__("??6" OS "QEAAAEAV01@N@Z");
IMPORT P os_bool(P, bool) __asm__("??6" OS "QEAAAEAV01@_N@Z");
IMPORT P os_short(P, short) __asm__("??6" OS "QEAAAEAV01@F@Z");
IMPORT P os_ptr(P, const void*) __asm__("??6" OS "QEAAAEAV01@PEBX@Z");
IMPORT P os_put(P, char) __asm__("?put@" OS "QEAAAEAV12@D@Z");
IMPORT P os_write(P, const char*, I64) __asm__("?write@" OS "QEAAAEAV12@PEBD_J@Z");
IMPORT P os_flush(P) __asm__("?flush@" OS "QEAAAEAV12@XZ");
IMPORT P os_tellp(P, P) __asm__("?tellp@" OS "QEAA" FPOS "XZ");

IMPORT int setf2(P, int, int) __asm__("?setf@ios_base@std@@QEAAHHH@Z");
IMPORT int setf1(P, int) __asm__("?setf@ios_base@std@@QEAAHH@Z");
IMPORT void unsetf(P, int) __asm__("?unsetf@ios_base@std@@QEAAXH@Z");
IMPORT I64 set_width(P, I64) __asm__("?width@ios_base@std@@QEAA_J_J@Z");
IMPORT int flags(P) __asm__("?flags@ios_base@std@@QEBAHXZ");
IMPORT bool good(P) __asm__("?good@ios_base@std@@QEBA_NXZ");
IMPORT bool fail(P) __asm__("?fail@ios_base@std@@QEBA_NXZ");
IMPORT bool eof(P) __asm__("?eof@ios_base@std@@QEBA_NXZ");
IMPORT bool bad(P) __asm__("?bad@ios_base@std@@QEBA_NXZ");
IMPORT I64 precision(P) __asm__("?precision@ios_base@std@@QEBA_JXZ");
IMPORT char set_fill(P, char) __asm__("?fill@" IOS "QEAADD@Z");
IMPORT void setstate(P, int, bool) __asm__("?setstate@" IOS "QEAAXH_N@Z");
IMPORT void clear(P, int, bool) __asm__("?clear@" IOS "QEAAXH_N@Z");
IMPORT P rdbuf(P) __asm__("?rdbuf@" IOS "QEBAPEAV" SBA "2@XZ");
IMPORT P tie(P) __asm__("?tie@" IOS "QEBAPEAV" OSA "2@XZ");

IMPORT P is_ctor(P, P, bool, int) __asm__("??0" IS "QEAA@PEAV" SBA "1@_N@Z");
IMPORT void is_dtor(P) __asm__("??1" IS "UEAA@XZ");
IMPORT P is_int(P, int*) __asm__("??5" IS "QEAAAEAV01@AEAH@Z");
IMPORT P is_uint(P, unsigned*) __asm__("??5" IS "QEAAAEAV01@AEAI@Z");
IMPORT P is_long(P, long*) __asm__("??5" IS "QEAAAEAV01@AEAJ@Z");
IMPORT P is_double(P, double*) __asm__("??5" IS "QEAAAEAV01@AEAN@Z");
IMPORT int is_get(P) __asm__("?get@" IS "QEAAHXZ");
IMPORT int is_peek(P) __asm__("?peek@" IS "QEAAHXZ");
IMPORT P is_read(P, char*, I64) __asm__("?read@" IS "QEAAAEAV12@PEAD_J@Z");
IMPORT I64 is_gcount(P) __asm__("?gcount@" IS "QEBA_JXZ");
IMPORT P is_getline(P, char*, I64) __asm__("?getline@" IS "QEAAAEAV12@PEAD_J@Z");
IMPORT P is_tellg(P, P) __asm__("?tellg@" IS "QEAA" FPOS "XZ");
IMPORT P is_seekg(P, I64, int) __asm__("?seekg@" IS "QEAAAEAV12@_JH@Z");
IMPORT P ios_ctor(P, P, int) __asm__("??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV" SBA "1@@Z");
IMPORT void iostream_dtor(P) __asm__("??1?$basic_iostream@DU?$char_traits@D@std@@@std@@UEAA@XZ");

struct Smanip { void (*function)(P, I64); I64 argument; };
IMPORT Smanip* setprecision(Smanip*, I64) __asm__("?setprecision@std@@YA?AU?$_Smanip@_J@1@_J@Z");
IMPORT Smanip* setw(Smanip*, I64) __asm__("?setw@std@@YA?AU?$_Smanip@_J@1@_J@Z");

IMPORT P classic() __asm__("?classic@locale@std@@SAAEBV12@XZ");
IMPORT P locale_init(bool) __asm__("?_Init@locale@std@@CAPEAV_Locimp@12@_N@Z");
IMPORT u64 facet_id(P) __asm__("??Bid@locale@std@@QEAA_KXZ");
IMPORT P new_locimp(bool) __asm__("?_New_Locimp@_Locimp@locale@std@@CAPEAV123@_N@Z");
IMPORT void add_facet(P, P, u64) __asm__("?_Locimp_Addfac@_Locimp@locale@std@@CAXPEAV123@PEAVfacet@23@_K@Z");
IMPORT u64 ctype_getcat(P*, P) __asm__("?_Getcat@?$ctype@D@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z");
IMPORT u64 codecvt_getcat(P*, P) __asm__("?_Getcat@?$codecvt@DDU_Mbstatet@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z");
IMPORT char ctype_tolower(P, char) __asm__("?tolower@?$ctype@D@std@@QEBADD@Z");
IMPORT char ctype_widen(P, char) __asm__("?widen@?$ctype@D@std@@QEBADD@Z");
IMPORT bool always_noconv(P) __asm__("?always_noconv@codecvt_base@std@@QEBA_NXZ");

IMPORT P info_ctor(P, const char*) __asm__("??0_Locinfo@std@@QEAA@PEBD@Z");
IMPORT void info_dtor(P) __asm__("??1_Locinfo@std@@QEAA@XZ");
IMPORT const char* info_name(P) __asm__("?_Getname@_Locinfo@std@@QEBAPEBDXZ");
struct Cvtvec { u32 page, max; int classic; u8 lead[32]; };
IMPORT Cvtvec* info_cvt(P, Cvtvec*) __asm__("?_Getcvt@_Locinfo@std@@QEBA?AU_Cvtvec@@XZ");
IMPORT const u16* info_days(P) __asm__("?_W_Getdays@_Locinfo@std@@QEBAPEBGXZ");
IMPORT P yarn_assign(P, const char*) __asm__("??4?$_Yarn@D@std@@QEAAAEAV01@PEBD@Z");
IMPORT const char* yarn_text(P) __asm__("?c_str@?$_Yarn@D@std@@QEBAPEBDXZ");
IMPORT P lockit_ctor(P, int) __asm__("??0_Lockit@std@@QEAA@H@Z");
IMPORT void lockit_dtor(P) __asm__("??1_Lockit@std@@QEAA@XZ");

IMPORT P u16cvt_ctor(P, u64) __asm__("??0?$codecvt@_SDU_Mbstatet@@@std@@QEAA@_K@Z");
IMPORT void u16cvt_dtor(P) __asm__("??1?$codecvt@_SDU_Mbstatet@@@std@@MEAA@XZ");
IMPORT int u16cvt_out(P, u64*, const u16*, const u16*, const u16**, char*, char*, char**)
    __asm__("?out@?$codecvt@_SDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEB_S1AEAPEB_SPEAD3AEAPEAD@Z");
IMPORT P wcvt_ctor(P, u64) __asm__("??0?$codecvt@_WDU_Mbstatet@@@std@@QEAA@_K@Z");
IMPORT void wcvt_dtor(P) __asm__("??1?$codecvt@_WDU_Mbstatet@@@std@@MEAA@XZ");
IMPORT int wcvt_in(P, u64*, const char*, const char*, const char**, u16*, u16*, u16**)
    __asm__("?in@?$codecvt@_WDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEA_W3AEAPEA_W@Z");

extern "C" IMPORT int _Mbrtowc(u16*, const char*, u64, u64*, const Cvtvec*);
extern "C" IMPORT int _Strcoll(const char*, const char*, const char*, const char*, const void*);
extern "C" IMPORT u64 _Strxfrm(char*, char*, const char*, const char*, const void*);
IMPORT P fiopen(const char*, int, int) __asm__("?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z");

struct Chore { P work; void (*callback)(Chore*); P data; };
IMPORT int schedule_chore(Chore*) __asm__("?_Schedule_chore@details@Concurrency@@YAHPEAU_Threadpool_chore@12@@Z");
IMPORT void release_chore(Chore*) __asm__("?_Release_chore@details@Concurrency@@YAXPEAU_Threadpool_chore@12@@Z");
IMPORT long cc_thread_id() __asm__("?GetCurrentThreadId@platform@details@Concurrency@@YAJXZ");
IMPORT P context_ctor(P) __asm__("??0task_continuation_context@Concurrency@@AEAA@XZ");
IMPORT void context_capture(P) __asm__("?_Capture@_ContextCallback@details@Concurrency@@AEAAXXZ");
IMPORT void call_in_context(P, P, bool)
    __asm__("?_CallInContext@_ContextCallback@details@Concurrency@@QEBAXV?$function@$$A6AXXZ@std@@_N@Z");

// The remaining narrow members, and the wchar_t instantiations.
#define WSB "?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@"
#define WSBA "?$basic_streambuf@_WU?$char_traits@_W@std@@@"
#define WIOS "?$basic_ios@_WU?$char_traits@_W@std@@@std@@"
#define WOS "?$basic_ostream@_WU?$char_traits@_W@std@@@std@@"
#define WIS "?$basic_istream@_WU?$char_traits@_W@std@@@std@@"
#define TIME_PUT "?$time_put@DV?$ostreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@"
extern P* ostream_vtable_slot __asm__("__imp_??_7" OS "6B@");
extern int* id_count_slot __asm__("__imp_?_Id_cnt@id@locale@std@@0HA");
IMPORT P is_float(P, float*) __asm__("??5" IS "QEAAAEAV01@AEAM@Z");
IMPORT P is_bool(P, bool*) __asm__("??5" IS "QEAAAEAV01@AEA_N@Z");
IMPORT P is_llong(P, I64*) __asm__("??5" IS "QEAAAEAV01@AEA_J@Z");
IMPORT P is_ushort(P, u16*) __asm__("??5" IS "QEAAAEAV01@AEAG@Z");
IMPORT P is_ptr(P, P*) __asm__("??5" IS "QEAAAEAV01@AEAPEAX@Z");
IMPORT P is_getchar(P, char*) __asm__("?get@" IS "QEAAAEAV12@AEAD@Z");
IMPORT P is_ignore(P, I64, int) __asm__("?ignore@" IS "QEAAAEAV12@_JH@Z");
IMPORT P is_putback(P, char) __asm__("?putback@" IS "QEAAAEAV12@D@Z");
IMPORT P is_unget(P) __asm__("?unget@" IS "QEAAAEAV12@XZ");
IMPORT void is_vbase(P) __asm__("??_D" IS "QEAAXXZ");
IMPORT P os_buf(P, P) __asm__("??6" OS "QEAAAEAV01@PEAV" SBA "1@@Z");
IMPORT P os_seekp(P, I64, int) __asm__("?seekp@" OS "QEAAAEAV12@_JH@Z");
IMPORT void os_swap(P, P) __asm__("?swap@" OS "IEAAXAEAV12@@Z");
IMPORT void os_vbase(P) __asm__("??_D" OS "QEAAXXZ");
IMPORT void sb_swap(P, P) __asm__("?swap@" SB "IEAAXAEAV12@@Z");
IMPORT I64 sb_sgetn(P, char*, I64) __asm__("?sgetn@" SB "QEAA_JPEAD_J@Z");
IMPORT I64 set_precision(P, I64) __asm__("?precision@ios_base@std@@QEAA_J_J@Z");
IMPORT int set_flags(P, int) __asm__("?flags@ios_base@std@@QEAAHH@Z");
IMPORT void set_exceptions(P, int) __asm__("?exceptions@ios_base@std@@QEAAXH@Z");
IMPORT P copyfmt(P, P) __asm__("?copyfmt@" IOS "QEAAAEAV12@AEBV12@@Z");
IMPORT long* iword(P, int) __asm__("?iword@ios_base@std@@QEAAAEAJH@Z");
IMPORT P* pword(P, int) __asm__("?pword@ios_base@std@@QEAAAEAPEAXH@Z");
IMPORT int xalloc() __asm__("?xalloc@ios_base@std@@SAHXZ");
struct Imanip { void (*function)(P, int); int argument; };
IMPORT Imanip* setbase(Imanip*, int) __asm__("?setbase@std@@YA?AU?$_Smanip@H@1@H@Z");
IMPORT Imanip* setiosflags(Imanip*, int) __asm__("?setiosflags@std@@YA?AU?$_Smanip@H@1@H@Z");
extern "C" IMPORT short _Exp(double*, double, short);
extern "C" IMPORT short _FExp(float*, float, short);
struct Tm { int sec, min, hour, mday, mon, year, wday, yday, isdst; };
struct Iterator { bool failed; P sb; };
IMPORT u64 time_put_getcat(P*, P) __asm__("?_Getcat@" TIME_PUT "SA_KPEAPEBVfacet@locale@2@PEBV42@@Z");
IMPORT Iterator* time_put(P, Iterator*, Iterator*, P, char, const Tm*, const char*, const char*)
    __asm__("?put@" TIME_PUT "QEBA?AV?$ostreambuf_iterator@DU?$char_traits@D@std@@@2@V32@AEAVios_base@2@DPEBUtm@@PEBD3@Z");
IMPORT const char** info_lconv(P) __asm__("?_Getlconv@_Locinfo@std@@QEBAPEBUlconv@@XZ");

IMPORT P wsb_ctor(P) __asm__("??0" WSB "IEAA@XZ");
IMPORT void wsb_dtor(P) __asm__("??1" WSB "UEAA@XZ");
IMPORT void wsb_setp(P, u16*, u16*) __asm__("?setp@" WSB "IEAAXPEA_W0@Z");
IMPORT void wsb_setg(P, u16*, u16*, u16*) __asm__("?setg@" WSB "IEAAXPEA_W00@Z");
IMPORT u16* wsb_pptr(P) __asm__("?pptr@" WSB "IEBAPEA_WXZ");
IMPORT u16* wsb_epptr(P) __asm__("?epptr@" WSB "IEBAPEA_WXZ");
IMPORT P wos_ctor(P, P, bool, int) __asm__("??0" WOS "QEAA@PEAV" WSBA "1@_N@Z");
IMPORT void wos_dtor(P) __asm__("??1" WOS "UEAA@XZ");
IMPORT void wios_dtor(P) __asm__("??1" WIOS "UEAA@XZ");
IMPORT P wos_int(P, int) __asm__("??6" WOS "QEAAAEAV01@H@Z");
IMPORT P wos_double(P, double) __asm__("??6" WOS "QEAAAEAV01@N@Z");
IMPORT P wos_put(P, u16) __asm__("?put@" WOS "QEAAAEAV12@_W@Z");
IMPORT P wos_write(P, const u16*, I64) __asm__("?write@" WOS "QEAAAEAV12@PEB_W_J@Z");
IMPORT u16 wset_fill(P, u16) __asm__("?fill@" WIOS "QEAA_W_W@Z");
IMPORT P wis_ctor(P, P, bool, int) __asm__("??0" WIS "QEAA@PEAV" WSBA "1@_N@Z");
IMPORT void wis_vbase(P) __asm__("??_D" WIS "QEAAXXZ");
IMPORT P wis_int(P, int*) __asm__("??5" WIS "QEAAAEAV01@AEAH@Z");
IMPORT P wis_getline(P, u16*, I64) __asm__("?getline@" WIS "QEAAAEAV12@PEA_W_J@Z");
IMPORT u16 wis_get(P) __asm__("?get@" WIS "QEAAGXZ");

// The standard exception classes thrown by the runtime, as MSVCP140 lays them out.
namespace std {
class exception {
public:
    virtual ~exception();
    virtual const char* what() const;
    const char* text;
    bool owned;
};
exception::~exception() {}
const char* exception::what() const { return text ? text : "fixture"; }
class runtime_error : public exception {};
struct error_code { int value; const void* category; };
class _System_error : public runtime_error { public: error_code code; };
class system_error : public _System_error {};
class ios_base { public: class failure; };
class ios_base::failure : public system_error {};
}

void operator delete(void* p, unsigned long long) noexcept { free(p); }

static bool same(const char* a, const char* b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}
static bool same_bytes(const char* a, const char* b, u64 n) {
    for (u64 i = 0; i < n; ++i) if (a[i] != b[i]) return false;
    return true;
}
static char* at(P object, u64 offset) { return static_cast<char*>(object) + offset; }
template<class T> static T& field(P object, u64 offset) { return *reinterpret_cast<T*>(at(object,offset)); }
template<class F> static F slot(P object, unsigned index) { return reinterpret_cast<F>((*static_cast<P**>(object))[index]); }

static NOINLINE void output() {
    alignas(16) char sb[0x68];
    alignas(16) char os[0x70];
    char area[256];
    sb_ctor(sb);
    sb_setp(sb,area,area+sizeof(area));
    os_ctor(os,sb,false,1);
    P ios = at(os,16); // ostream's vbtable places basic_ios at +16
    CHECK(field<int>(*(P*)os,4) == 16 && rdbuf(ios) == sb && !tie(ios));
    CHECK(good(ios) && flags(ios) == 0x201 && precision(ios) == 6);

    os_int(os,42); os_put(os,' '); os_long(os,-7); os_put(os,' ');
    setf2(ios,0x800,0xe00);           // hex
    setf1(ios,0x8);                   // showbase
    os_int(os,255); os_int(os,-1);
    unsetf(ios,0x8);
    setf2(ios,0x200,0xe00);           // dec
    os_put(os,' ');
    set_width(ios,6); set_fill(ios,'*');
    os_int(os,12); os_put(os,' ');
    CHECK(set_width(ios,6) == 0);     // width is consumed by each insertion
    setf2(ios,0x100,0x1c0);           // internal
    os_int(os,-5);
    setf2(ios,0,0x1c0);
    os_put(os,' ');
    os_double(os,3.5); os_put(os,' ');
    setf2(ios,0x2000,0x3000);         // fixed
    Smanip manip;
    setprecision(&manip,2)->function(ios,manip.argument);
    CHECK(precision(ios) == 2);
    os_double(os,2.0/3.0);
    setf2(ios,0x1000,0x3000);         // scientific
    os_put(os,' '); os_double(os,1234.5);
    setf2(ios,0,0x3000);
    os_put(os,' ');
    os_bool(os,true);
    setf1(ios,0x4000);                // boolalpha
    os_bool(os,false); os_put(os,' ');
    os_ull(os,18446744073709551615ull); os_put(os,' ');
    os_short(os,-2); os_put(os,' ');
    setw(&manip,3)->function(ios,manip.argument);
    setf2(ios,0x40,0x1c0);            // left
    os_int(os,7); os_put(os,'|');
    os_ptr(os,(const void*)0x1234);
    const char expected[] = "42 -7 0xff0xffffffff ****12 -****5 3.5 0.67 1.23e+03 1false 18446744073709551615 -2 "
                            "7**|0000000000001234";
    const u64 written = sb_pptr(sb) - area;
    CHECK(written == sizeof(expected)-1 && same_bytes(area,expected,written));

    // A full put area with the default overflow fails the insertion.
    sb_setp(sb,area,area+2);
    os_write(os,"abc",3);
    CHECK(bad(ios) && fail(ios) && sb_pptr(sb) == area+2 && same_bytes(area,"ab",2));
    clear(ios,0,false);
    sb_setp(sb,area,area+2);
    CHECK(good(ios) && sb_sputc(sb,'x') == 'x' && sb_sputc(sb,'y') == 'y' && sb_sputc(sb,'z') == -1);

    // The default seekoff reports failure; tellp returns pos_type(-1).
    alignas(8) I64 pos[3] = {5,5,5};
    os_tellp(os,pos);
    CHECK(pos[0] + pos[1] == -1);

    // An exception mask turns a state change into ios_base::failure.
    field<int>(ios,0x14) = 4;
    int caught = 0;
    try { setstate(ios,4,false); }
    catch (std::ios_base::failure& failure) {
        caught = same(failure.what(),"ios_base::badbit set: iostream stream error") && failure.code.value == 1 ? 1 : 2;
    }
    CHECK(caught == 1 && bad(ios));
    field<int>(ios,0x14) = 0;
    clear(ios,0,false);

    os_dtor(ios);
    ios_dtor(ios);
    sb_dtor(sb);
}

static NOINLINE void input() {
    alignas(16) char sb[0x68];
    alignas(16) char is[0x78];
    char text[] = "  123 -45 4.25e1 abc\nsecond line\nxyz";
    sb_ctor(sb);
    sb_setg(sb,text,text,text+sizeof(text)-1);
    is_ctor(is,sb,false,1);
    P ios = at(is,24);
    CHECK(field<int>(*(P*)is,4) == 24 && rdbuf(ios) == sb);
    int number = 0; long wide = 0; double real = 0;
    is_int(is,&number); is_long(is,&wide); is_double(is,&real);
    CHECK(good(ios) && number == 123 && wide == -45 && real == 42.5);
    is_int(is,&number);
    CHECK(fail(ios) && !eof(ios) && number == 0);
    clear(ios,0,false);
    char line[64];
    is_getline(is,line,sizeof(line));
    CHECK(good(ios) && same(line,"abc") && is_gcount(is) == 4);
    is_getline(is,line,5);           // four characters fit, the fifth fails
    CHECK(fail(ios) && same(line,"seco") && is_gcount(is) == 4);
    clear(ios,0,false);
    CHECK(is_peek(is) == 'n' && is_get(is) == 'n' && is_gcount(is) == 1);
    char rest[32];
    is_read(is,rest,sizeof(rest));
    CHECK(eof(ios) && fail(ios) && is_gcount(is) == 10 && same_bytes(rest,"d line\nxyz",10));
    clear(ios,0,false);
    CHECK(is_get(is) == -1 && eof(ios) && fail(ios));
    clear(ios,0,false);
    // The default streambuf cannot seek.
    alignas(8) I64 pos[3];
    is_tellg(is,pos);
    CHECK(pos[0] + pos[1] == -1);
    is_seekg(is,0,0);
    CHECK(fail(ios));
    clear(ios,0,false);

    char numbers[] = "4294967296 -1 1f 2147483648";
    sb_setg(sb,numbers,numbers,numbers+sizeof(numbers)-1);
    unsigned value = 0;
    is_uint(is,&value);
    CHECK(fail(ios) && value == 0xffffffffu);
    clear(ios,0,false);
    is_uint(is,&value);
    CHECK(good(ios) && value == 0xffffffffu);
    setf2(ios,0x800,0xe00);
    is_int(is,&number);
    CHECK(good(ios) && number == 31);
    setf2(ios,0x200,0xe00);
    is_int(is,&number);
    CHECK(fail(ios) && eof(ios) && number == 2147483647);
    clear(ios,0,false);
    is_dtor(ios);
    ios_dtor(ios);

    // Stream buffer primitives on the get area.
    char letters[] = "pq";
    sb_setg(sb,letters,letters,letters+2);
    CHECK(sb_sgetc(sb) == 'p' && sb_snextc(sb) == 'q' && sb_sbumpc(sb) == 'q' && sb_sgetc(sb) == -1);
    CHECK(sb_gptr(sb) == letters+2);
    sb_dtor(sb);
}

static NOINLINE void combined() {
    alignas(16) char sb[0x68];
    alignas(16) char s[0x80];
    char area[32];
    sb_ctor(sb);
    sb_setp(sb,area,area+sizeof(area));
    ios_ctor(s,sb,1);
    P ios = at(s,32);
    CHECK(rdbuf(ios) == sb && good(ios));
    os_int(at(s,16),2024);            // through the ostream subobject
    CHECK(sb_pptr(sb) - area == 4 && same_bytes(area,"2024",4));
    iostream_dtor(ios);
    ios_dtor(ios);
    sb_dtor(sb);
}

static NOINLINE void standard() {
    P cout = cout_slot, cin = cin_slot, cerr = cerr_slot;
    P out_ios = at(cout,16), in_ios = at(cin,24), err_ios = at(cerr,16);
    CHECK(good(out_ios) && good(in_ios) && tie(in_ios) == cout && tie(err_ios) == cout && !tie(out_ios));
    CHECK((flags(err_ios) & 2) && !(flags(out_ios) & 2) && rdbuf(out_ios) != rdbuf(err_ios));
    os_write(cout,"msvcp ",6);
    os_int(cout,140);
    os_put(cout,' ');
    sb_sputn(rdbuf(out_ios),"OK\n",3);
    os_flush(cout);
    CHECK(good(out_ios));
}

static NOINLINE void locales() {
    P locale = classic();
    P imp = field<P>(locale,8);
    CHECK(imp && same(yarn_text(at(imp,40)),"C"));
    P global = locale_init(true);
    CHECK(global == imp);
    CHECK(!slot<P(*)(P)>(global,2)(global));   // _Decref leaves other references
    const u64 id = facet_id(ctype_id_slot);
    CHECK(id && facet_id(ctype_id_slot) == id);
    P facet = nullptr;
    CHECK(ctype_getcat(&facet,locale) == 2 && facet);
    const short* table = field<const short*>(facet,24);
    CHECK((table['a'] & 2) && (table['A'] & 1) && (table['7'] & 4) && !(table['x'] & 4) && (table[' '] & 8));
    CHECK(ctype_tolower(facet,'Q') == 'q' && ctype_tolower(facet,'5') == '5' && ctype_widen(facet,'z') == 'z');
    P mine = new_locimp(false);
    add_facet(mine,facet,id);
    CHECK(field<u64>(mine,24) > id && field<P*>(mine,16)[id] == facet && field<u32>(facet,8) == 1);
    CHECK(same(yarn_text(at(mine,40)),"*"));
    // Release the last reference and delete it through its vtable, as ~locale does.
    P dead = slot<P(*)(P)>(mine,2)(mine);
    CHECK(dead == mine);
    slot<P(*)(P,int)>(dead,0)(dead,1);
    P converter = nullptr;
    codecvt_getcat(&converter,locale);
    CHECK(converter && always_noconv(converter));
    slot<P(*)(P,int)>(converter,0)(converter,1);

    alignas(16) char info[0x68];
    info_ctor(info,"C");
    CHECK(same(info_name(info),"C"));
    Cvtvec cvt;
    CHECK(info_cvt(info,&cvt) == &cvt && cvt.page == 0 && cvt.max == 1 && cvt.classic == 1);
    const u16* days = info_days(info);
    CHECK(days && days[0] == ':' && days[1] == 'S' && days[2] == 'u' && days[3] == 'n');
    info_dtor(info);

    alignas(8) char yarn[16] = {};
    yarn_assign(yarn,"hello");
    CHECK(same(yarn_text(yarn),"hello") && field<char*>(yarn,0) != nullptr);
    yarn_assign(yarn,nullptr);
    CHECK(same(yarn_text(yarn),""));

    alignas(8) int lock_a = 0, lock_b = 0;
    lockit_ctor(&lock_a,0);
    lockit_ctor(&lock_b,0);           // recursive on the owning thread
    lockit_dtor(&lock_b);
    lockit_dtor(&lock_a);
}

static NOINLINE void conversions() {
    alignas(16) char u16cvt[24];
    u16cvt_ctor(u16cvt,1);
    const u16 source[] = {'A',0xe9,0x20ac,0xd83d,0xde00};
    char bytes[16];
    const u16* from_next = nullptr;
    char* to_next = nullptr;
    u64 state = 0;
    CHECK(u16cvt_out(u16cvt,&state,source,source+5,&from_next,bytes,bytes+16,&to_next) == 0);
    CHECK(from_next == source+5 && to_next == bytes+10 &&
          same_bytes(bytes,"A\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80",10));
    const u16 split[] = {'B',0xd83d};
    CHECK(u16cvt_out(u16cvt,&state,split,split+2,&from_next,bytes,bytes+16,&to_next) == 1);
    CHECK(from_next == split+1 && to_next == bytes+1);
    CHECK(u16cvt_out(u16cvt,&state,source+2,source+3,&from_next,bytes,bytes+2,&to_next) == 1 && from_next == source+2);
    u16cvt_dtor(u16cvt);

    alignas(16) char wcvt[64];
    wcvt_ctor(wcvt,1);
    const char narrow[] = "hi\xe9";
    const char* narrow_next = nullptr;
    u16 wide[8];
    u16* wide_next = nullptr;
    CHECK(wcvt_in(wcvt,&state,narrow,narrow+3,&narrow_next,wide,wide+8,&wide_next) == 0);
    CHECK(narrow_next == narrow+3 && wide_next == wide+3 && wide[0] == 'h' && wide[2] == 0xe9);
    wcvt_dtor(wcvt);

    Cvtvec utf8 = {65001,4,0,{}};
    u64 mb = 0;
    u16 wc = 0;
    CHECK(_Mbrtowc(&wc,"\xe2\x82",2,&mb,&utf8) == -2);
    CHECK(_Mbrtowc(&wc,"\xac",1,&mb,&utf8) == 1 && wc == 0x20ac && mb == 0);
    CHECK(_Mbrtowc(&wc,"\xff",1,&mb,&utf8) == -1);
    Cvtvec plain = {0,1,1,{}};
    CHECK(_Mbrtowc(&wc,"\xe9",1,&mb,&plain) == 1 && wc == 0xe9);
    CHECK(_Mbrtowc(&wc,"",1,&mb,&plain) == 0 && wc == 0);

    const char abc[] = "abc", abd[] = "abd";
    CHECK(_Strcoll(abc,abc+3,abd,abd+3,nullptr) < 0 && _Strcoll(abd,abd+3,abc,abc+3,nullptr) > 0);
    CHECK(_Strcoll(abc,abc+2,abc,abc+3,nullptr) < 0 && _Strcoll(abc,abc+3,abc,abc+3,nullptr) == 0);
    const char xyz[] = "xyz";
    char out[8] = {};
    CHECK(_Strxfrm(out,out+8,xyz,xyz+3,nullptr) == 3 && same_bytes(out,"xyz",3));
    char tiny[2] = {'-','-'};
    CHECK(_Strxfrm(tiny,tiny+2,xyz,xyz+3,nullptr) == 3 && tiny[0] == '-');
}

static NOINLINE void files() {
    const char* name = "msvcp_fiopen.txt";
    P file = fiopen(name,0x02|0x10,0x40);   // out|trunc
    CHECK(file && fputs("line one\n",file) >= 0 && fclose(file) == 0);
    file = fiopen(name,0x01,0x40);           // in
    char line[32];
    CHECK(file && fgets(line,sizeof(line),file) && same(line,"line one\n"));
    fclose(file);
    CHECK(!fiopen(name,0x02|0x80,0x40));     // out|_Noreplace on an existing file
    CHECK(!fiopen("msvcp_missing.txt",0x02|0x40,0x40)); // out|_Nocreate on a missing file
    CHECK(!fiopen(name,0x10,0x40));          // trunc alone is not a valid mode
    file = fiopen(name,0x08|0x20,0x40);      // app|binary
    CHECK(file && fputs("line two\n",file) >= 0 && fclose(file) == 0);
    file = fiopen(name,0x01|0x04,0x40);      // in|ate: positioned at the end
    CHECK(file && !fgets(line,sizeof(line),file));
    fclose(file);
}

static void chore_callback(Chore* chore) { SetEvent(chore->data); }

static int called, deleted;
static void function_copy() {}
static void function_call(P) { ++called; }
static void function_target() {}
static void function_delete(P, bool deallocate) { deleted = deallocate ? 2 : 1; }
static P function_vtable[] = {(P)function_copy,(P)function_copy,(P)function_call,(P)function_target,
                              (P)function_delete};

static NOINLINE void concurrency() {
    CHECK(cc_thread_id() == (long)GetCurrentThreadId());
    Chore chore = {nullptr,chore_callback,CreateEventW(nullptr,1,0,nullptr)};
    CHECK(chore.data && schedule_chore(&chore) == 0 && chore.work);
    CHECK(WaitForSingleObject(chore.data,10000) == 0);
    release_chore(&chore);
    CHECK(!chore.work);
    CloseHandle(chore.data);

    alignas(8) char context[16];
    context_ctor(context);
    CHECK(field<u64>(context,0) == 0 && context[8] == 0);
    context_capture(context);
    CHECK(field<u64>(context,0) == 1);
    // std::function<void()> with its callable stored in place: _Impl at +56.
    alignas(16) P function[8] = {};
    function[0] = function_vtable;
    function[7] = function;
    call_in_context(context,function,false);
    CHECK(called == 1 && deleted == 1 && !function[7]);
}

static bool close(double a, double b) { const double d = a > b ? a - b : b - a; return d <= 1e-14 * (b < 0 ? -b : b); }

static NOINLINE void more_output() {
    alignas(16) char sb[0x68], other[0x68], os[0x70], second[0x70];
    char area[64], spare[64];
    sb_ctor(sb); sb_ctor(other);
    sb_setp(sb,area,area+sizeof(area));
    sb_setp(other,spare,spare+sizeof(spare));
    os_ctor(os,sb,false,1); os_ctor(second,other,false,1);
    P ios = at(os,16), ios2 = at(second,16);
    CHECK(*(P**)ios == ostream_vtable_slot);
    Imanip manip;
    setbase(&manip,16)->function(ios,manip.argument);
    setiosflags(&manip,0x8)->function(ios,manip.argument);
    CHECK(flags(ios) == (0x1|0x800|0x8));
    os_int(os,48);
    CHECK(set_flags(ios,0x201) == (0x1|0x800|0x8) && set_precision(ios,3) == 6);
    os_double(os,3.14159);
    CHECK(sb_pptr(sb)-area == 8 && same_bytes(area,"0x303.14",8));

    // copyfmt copies the format, storage and exception mask, not the state.
    const int index = xalloc();
    CHECK(xalloc() == index+1);
    *iword(ios,index) = 77; *pword(ios,index+1) = area;
    CHECK(*iword(ios,index) == 77 && *pword(ios,index+1) == area && *iword(ios,index+9) == 0);
    set_fill(ios,'#');
    copyfmt(ios2,ios);
    CHECK(precision(ios2) == 3 && *iword(ios2,index) == 77 && *pword(ios2,index+1) == area && rdbuf(ios2) == other);
    *iword(ios2,index) = 1;
    CHECK(*iword(ios,index) == 77);
    set_width(ios2,4); os_int(second,5);
    CHECK(sb_pptr(other)-spare == 4 && same_bytes(spare,"###5",4));

    // Inserting a stream buffer copies all of it; an empty one sets failbit.
    char text[] = "copied";
    sb_setg(other,text,text,text+6);
    os_buf(os,other);
    CHECK(good(ios) && same_bytes(area+8,"copied",6));
    os_buf(os,other);
    CHECK(fail(ios) && !bad(ios));
    clear(ios,0,false);
    os_buf(os,nullptr);
    CHECK(bad(ios));
    clear(ios,0,false);
    os_seekp(os,0,0);                 // the default buffer cannot seek
    CHECK(fail(ios));
    clear(ios,0,false);

    // Stream swap exchanges the state but not the buffers.
    set_precision(ios,9);
    setstate(ios2,1,false);
    os_swap(os,second);
    CHECK(precision(ios) == 3 && precision(ios2) == 9 && eof(ios) && good(ios2) && rdbuf(ios) == sb);
    clear(ios,0,false);
    const auto before = sb_pptr(sb);
    sb_swap(sb,other);
    CHECK(sb_pptr(other) == before && sb_pptr(sb) == spare+4 && sb_gptr(sb) == text+6);

    // Setting a mask that covers the current state throws at once.
    setstate(ios,2,false);
    int caught = 0;
    try { set_exceptions(ios,2); } catch (std::ios_base::failure&) { caught = 1; }
    CHECK(caught == 1);
    set_exceptions(ios,0);
    os_vbase(os); os_vbase(second);
    sb_dtor(sb); sb_dtor(other);
}

static NOINLINE void more_input() {
    alignas(16) char sb[0x68], is[0x78];
    char text[] = "1.5 true 0 2 -9000000000 70000 1F2e3d skip;rest";
    sb_ctor(sb);
    sb_setg(sb,text,text,text+sizeof(text)-1);
    is_ctor(is,sb,false,1);
    P ios = at(is,24);
    float real = 0; bool flag = false; I64 big = 0; u16 small = 0; P pointer = nullptr;
    is_float(is,&real);
    CHECK(good(ios) && real == 1.5f);
    setf1(ios,0x4000);
    is_bool(is,&flag);
    CHECK(good(ios) && flag);
    unsetf(ios,0x4000);
    is_bool(is,&flag);
    CHECK(good(ios) && !flag);
    is_bool(is,&flag);                // 2 is not a bool: true with failbit
    CHECK(fail(ios) && flag);
    clear(ios,0,false);
    is_llong(is,&big);
    CHECK(good(ios) && big == -9000000000ll);
    is_ushort(is,&small);
    CHECK(fail(ios) && small == 0xffff);
    clear(ios,0,false);
    is_ptr(is,&pointer);
    CHECK(good(ios) && pointer == (P)0x1f2e3d);
    is_ignore(is,100,';');
    CHECK(good(ios) && is_gcount(is) == 6);
    char ch = 0;
    is_getchar(is,&ch);
    CHECK(ch == 'r' && is_gcount(is) == 1);
    is_unget(is);
    CHECK(good(ios) && is_get(is) == 'r');
    is_putback(is,'r');
    CHECK(good(ios) && is_peek(is) == 'r');
    is_putback(is,'x');               // does not match, and the buffer refuses it
    CHECK(bad(ios));
    clear(ios,0,false);
    char rest[8] = {};
    CHECK(sb_sgetn(sb,rest,8) == 4 && same(rest,"rest"));
    is_ignore(is,0x7fffffffffffffffll,-1);
    CHECK(eof(ios) && !fail(ios) && is_gcount(is) == 0);
    is_vbase(is);
    sb_dtor(sb);
}

static NOINLINE void wide_streams() {
    alignas(16) char sb[0x68], os[0x70], is[0x78];
    u16 area[32];
    wsb_ctor(sb);
    wsb_setp(sb,area,area+32);
    CHECK(wsb_epptr(sb) == area+32);
    wos_ctor(os,sb,false,1);
    P ios = at(os,16);
    CHECK(good(ios) && flags(ios) == 0x201);
    set_width(ios,5);
    CHECK(wset_fill(ios,0x2603) == ' ');
    wos_int(os,-42); wos_put(os,0x20ac);
    wos_double(os,0.25);
    const u16 word[] = {'o','k'};
    wos_write(os,word,2);
    const u16 expected[] = {0x2603,0x2603,'-','4','2',0x20ac,'0','.','2','5','o','k'};
    CHECK(good(ios) && wsb_pptr(sb) == area+12);
    for (int i = 0; i < 12; ++i) CHECK(area[i] == expected[i]);
    wsb_setp(sb,area,area+1);
    wos_write(os,word,2);
    CHECK(bad(ios) && area[0] == 'o');
    wos_dtor(ios); wios_dtor(ios);

    u16 text[] = {0x3000,' ','1','7','\n',0x4e2d,0xffee,'\n'};
    wsb_setg(sb,text,text,text+8);
    wis_ctor(is,sb,false,1);
    ios = at(is,24);
    int number = 0;
    wis_int(is,&number);              // skips the ideographic space
    CHECK(good(ios) && number == 17 && wis_get(is) == '\n');
    u16 line[8];
    wis_getline(is,line,8);
    CHECK(good(ios) && line[0] == 0x4e2d && line[1] == 0xffee && !line[2] && is_gcount(is) == 3);
    CHECK(wis_get(is) == 0xffff && eof(ios));
    wis_vbase(is);
    wsb_dtor(sb);
}

static NOINLINE void helpers() {
    alignas(16) char sb[0x68];
    char area[64];
    sb_ctor(sb);
    sb_setp(sb,area,area+sizeof(area));
    alignas(16) char os[0x70];
    os_ctor(os,sb,false,1);
    P facet = nullptr;
    CHECK(time_put_getcat(&facet,classic()) == 5 && facet);
    const Tm when = {5,4,3,22,11,126,2,355,0};
    const char format[] = "<%Y-%m-%d %H:%M:%S %a>%";
    Iterator from = {false,sb}, to = {true,nullptr};
    CHECK(time_put(facet,&to,&from,at(os,16),' ',&when,format,format+sizeof(format)-1) == &to);
    CHECK(!to.failed && to.sb == sb && same_bytes(area,"<2026-12-22 03:04:05 Tue>%",26) && sb_pptr(sb) == area+26);
    os_vbase(os);
    sb_dtor(sb);

    double x = 1;
    CHECK(_Exp(&x,2,3) == -1 && close(x,43.49250925534472));
    x = 709.9;
    CHECK(_Exp(&x,0.5,0) == -1 && close(x,1.010701028059782e+308));
    x = 800;
    CHECK(_Exp(&x,1,0) == 1 && x > 1.7e308);
    float f = 0;
    CHECK(_FExp(&f,3,1) == -1 && f == 6);

    CHECK(*id_count_slot > 0);
    alignas(16) char info[0x70];
    info_ctor(info,"C");
    CHECK(same(info_lconv(info)[0],"."));
    info_dtor(info);
}

extern "C" void entry() {
    output();
    input();
    combined();
    locales();
    conversions();
    files();
    concurrency();
    more_output();
    more_input();
    wide_streams();
    helpers();
    standard();
    ExitProcess(0);
}
