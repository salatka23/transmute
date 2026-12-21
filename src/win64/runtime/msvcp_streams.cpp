// MSVCP140 iostreams, locales, facets, concurrency helpers and the C
// collation/conversion helpers.
//
// Guest code compiled against the Microsoft C++ headers inlines most of the
// standard library and calls the exported members below directly or
// through vtables. Objects therefore keep the MSVC x64 layouts the inline
// code expects (documented in runtime notes and verified against shipped
// binaries): basic_streambuf reaches its get/put areas through pointer
// cells, ios_base/basic_ios hold state, flags, width, precision, locale,
// stream buffer, tie and fill at fixed offsets, and istream/ostream reach
// their virtual basic_ios base through a vbtable. Classes defined by the
// runtime (the standard streams' stdio buffers, the locale implementation
// and the ctype/codecvt facets) have vtables in the synthetic C++ image
// built by cxx_support.cpp; their slots are services handled here.
#include "win64/runtime/runtime.hpp"
#include "win64/abi/cxx_eh.hpp"
#include "win64/runtime/text.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <unordered_map>

namespace transmute::win64 {

namespace {

using Name = std::string_view;
using I32 = std::int32_t;
using U32 = std::uint32_t;
using I64 = std::int64_t;
using U64 = std::uint64_t;

enum class K : unsigned {
    // basic_streambuf<char> virtuals (exported and synthetic slots)
    SbSdtor, SbLock, SbUnlock, SbOverflow, SbPbackfail, SbShowmanyc, SbUnderflow, SbUflow, SbXsgetn,
    SbXsputn, SbSeekoff, SbSeekpos, SbSetbuf, SbSync, SbImbue,
    // stdio buffer of the standard streams
    FileOverflow, FilePbackfail, FileUnderflow, FileUflow, FileXsgetn, FileXsputn, FileSeekoff,
    FileSeekpos, FileSync,
    // basic_streambuf<char> members
    SbCtor, SbCopy, SbDtor, SbSputn, SbSputc, SbPninc, SbSetg, SbPptr, SbGptr, SbGbump, SbEpptr, SbEgptr,
    SbEback, SbSetp2, SbSetp3, SbPbase, SbPbump, SbGetloc, SbPnavail, SbInit0, SbInit6, SbGninc, SbGndec,
    SbGnavail, SbSnextc, SbSgetc, SbSbumpc, SbSgetn, SbSungetc, SbSputbackc, SbSwap, SbPubsync,
    SbPubimbue, SbInAvail,
    // basic_ios / ios_base
    IosSetstate, IosDtor, IosCtor, IosRdbuf, IosTie, IosFill, IosWiden, IosImbue, IosClear, IosSetRdbuf,
    IosInit, IosSetFill, IosSdtor, IosSetTie, IosNarrow, IosCopyfmt, IosSwap,
    BaseWidth, BaseSetWidth, BaseGood, BaseFlags, BaseBool, BaseNot, BaseFail, BaseEof, BaseBad, BaseSetf2,
    BaseSetf1, BaseUnsetf, BaseRdstate, BasePrecision, BaseGetloc, BaseClear, BaseInit, BaseAddstd, BaseDtor,
    BaseCtor, BaseSdtor, BaseSetFlags, BaseSetPrecision, BaseExceptions, BaseSetExceptions, BaseSetstate,
    BaseCopyfmt, BaseIword, BasePword, BaseXalloc, BaseRegister, BaseImbue, BaseSwap,
    // basic_ostream
    OsFlush, OsOsfx, OsDtor, OsCtor, OsPut, OsWrite, OsTellp, OsSeekp, OsManip, OsIosManip, OsInt, OsUInt,
    OsLong, OsULong, OsLLong, OsULLong, OsShort, OsUShort, OsBool, OsDouble, OsFloat, OsPtr, OsVdtor,
    OsBuf, OsSeekp2, OsVbase, OsSwap, OsOpfx,
    // basic_istream / basic_iostream
    IsDtor, IsCtor, IsIpfx, IsRead, IsPeek, IsGet, IsGcount, IsTellg, IsSeekg2, IsSeekgPos, IsGetline,
    IsIosManip, IsDouble, IsFloat, IsUInt, IsULLong, IsLong, IsInt, IsVdtor, IosmDtor, IosmCtor, IosmVdtor,
    IsLLong, IsShort, IsUShort, IsULong, IsBool, IsPtr, IsBuf, IsGetChar, IsGetN, IsGetNDelim, IsGetlineDelim,
    IsIgnore, IsPutback, IsUnget, IsReadsome, IsSync, IsVbase, IsSwap, IosmVbase, IosmSwap,
    // locale
    LocId, LocInit, LocGlobal, LocClassic, LocSetGlobal, LocimpNewCopy, LocimpNewBool, LocimpAddfac, LocimpMakeloc,
    LocimpSdtor, FacetIncref, FacetDecref, FacetDtor, FacetCtor, FacetSdtor, LockitCtor, LockitDtor,
    InitLocksCtor, InitLocksDtor, InfoGetcvt, InfoWMonths, InfoWDays, InfoDtor, InfoCtor, InfoCtorCat,
    InfoGetcoll, InfoTrue, InfoFalse, InfoName, InfoLconv, YarnAssign, WYarnAssign, YarnCstr,
    // ctype<char>
    CtypeGetcat, CtypeTolowerFn, CtypeTolowerRangeFn, CtypeWidenRangeFn, CtypeWidenFn, CtypeTolower,
    CtypeTolowerRange, CtypeToupper, CtypeToupperRange, CtypeWiden, CtypeWidenRange, CtypeNarrow,
    CtypeNarrowRange, CtypeToupperFn, CtypeToupperRangeFn, CtypeNarrowFn, CtypeNarrowRangeFn,
    // ctype<wchar_t>
    WctypeTolowerFn, WctypeTolowerRangeFn, WctypeIsFn, WctypeGetcat, WctypeIsRange, WctypeIs, WctypeScanIs,
    WctypeScanNot, WctypeTolower, WctypeTolowerRange, WctypeToupper, WctypeToupperRange, WctypeWiden,
    WctypeWidenRange, WctypeNarrow, WctypeNarrowRange,
    // codecvt
    CvtUnshiftFn, CvtOutFn, CvtInFn, CvtGetcat, CvtAlwaysNoconvFn, WCvtDtor, WCvtCtor, U16CvtDtor,
    U16CvtCtor, U32CvtDtor, U32CvtCtor, CvtNoconvTrue, CvtNoconvFalse, CvtOne, CvtZero, CvtNoconv,
    CvtUnshiftNoconv, CvtUnshiftOk, CvtCharLength, CvtWideMax, CvtWideEncoding, CvtWideIn, CvtWideOut,
    CvtWideLength, CvtUtfMax, CvtU16In, CvtU16Out, CvtU16Length, CvtU32In, CvtU32Out, CvtU32Length,
    // time_put<char>
    TimePutGetcat, TimePut, TimeDoPut,
    // miscellaneous
    Fiopen, WFiopen, Setw, Setprecision, Resetiosflags, Setiosflags, Setbase, ManipWidth, ManipPrecision, ManipResetflags,
    ManipSetflags, ManipBase, RandomDevice, Exp, FExp, NewHandler,
    CcThreadId, CcSchedule, CcRelease, CcChoreCallback, CcLog, CcContextCtor, CcCapture, CcReset,
    CcCallInContext, CcUnobserved, CcUnhandled, Mbrtowc, Strcoll, Strxfrm, Wcscoll, Wcsxfrm,
};

// `wide` selects the wchar_t instantiation of a stream member.
struct Entry { Name name; K key; bool wide = false; };
struct Service { K key; bool wide; };

#define SB "?$basic_streambuf@DU?$char_traits@D@std@@@std@@"
#define WSB "?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@"
#define IOS "?$basic_ios@DU?$char_traits@D@std@@@std@@"
#define WIOS "?$basic_ios@_WU?$char_traits@_W@std@@@std@@"
#define OS "?$basic_ostream@DU?$char_traits@D@std@@@std@@"
#define WOS "?$basic_ostream@_WU?$char_traits@_W@std@@@std@@"
#define IS "?$basic_istream@DU?$char_traits@D@std@@@std@@"
#define WIS "?$basic_istream@_WU?$char_traits@_W@std@@@std@@"
#define IOSM "?$basic_iostream@DU?$char_traits@D@std@@@std@@"
#define FPOS "?AV?$fpos@U_Mbstatet@@@2@"
// The same templates as argument types, before their namespace back-reference.
#define SBA "?$basic_streambuf@DU?$char_traits@D@std@@@"
#define WSBA "?$basic_streambuf@_WU?$char_traits@_W@std@@@"
#define OSA "?$basic_ostream@DU?$char_traits@D@std@@@"
#define WOSA "?$basic_ostream@_WU?$char_traits@_W@std@@@"
#define ISA "?$basic_istream@DU?$char_traits@D@std@@@"
#define IOSA "?$basic_ios@DU?$char_traits@D@std@@@"
#define IOSMA "?$basic_iostream@DU?$char_traits@D@std@@@"

constexpr Entry exports[]{
    {"?xsputn@" SB "MEAA_JPEBD_J@Z",K::SbXsputn},
    {"?xsgetn@" SB "MEAA_JPEAD_J@Z",K::SbXsgetn},
    {"?showmanyc@" SB "MEAA_JXZ",K::SbShowmanyc},
    {"?uflow@" SB "MEAAHXZ",K::SbUflow},
    {"?sync@" SB "MEAAHXZ",K::SbSync},
    {"?imbue@" SB "MEAAXAEBVlocale@2@@Z",K::SbImbue},
    {"?_Unlock@" SB "UEAAXXZ",K::SbUnlock},
    {"?_Lock@" SB "UEAAXXZ",K::SbLock},
    {"?setbuf@" SB "MEAAPEAV12@PEAD_J@Z",K::SbSetbuf},
    {"?underflow@" SB "MEAAHXZ",K::SbUnderflow},
    {"?pbackfail@" SB "MEAAHH@Z",K::SbPbackfail},
    {"?seekpos@" SB "MEAA" FPOS "V32@H@Z",K::SbSeekpos},
    {"?seekoff@" SB "MEAA" FPOS "_JHH@Z",K::SbSeekoff},
    {"?overflow@" SB "MEAAHH@Z",K::SbOverflow},
    {"??1" SB "UEAA@XZ",K::SbDtor},
    {"??0" SB "IEAA@XZ",K::SbCtor},
    {"??0" SB "IEAA@AEBV01@@Z",K::SbCopy},
    {"?sputn@" SB "QEAA_JPEBD_J@Z",K::SbSputn},
    {"?sputc@" SB "QEAAHD@Z",K::SbSputc},
    {"?_Pninc@" SB "IEAAPEADXZ",K::SbPninc},
    {"?setg@" SB "IEAAXPEAD00@Z",K::SbSetg},
    {"?pptr@" SB "IEBAPEADXZ",K::SbPptr},
    {"?gptr@" SB "IEBAPEADXZ",K::SbGptr},
    {"?gbump@" SB "IEAAXH@Z",K::SbGbump},
    {"?epptr@" SB "IEBAPEADXZ",K::SbEpptr},
    {"?egptr@" SB "IEBAPEADXZ",K::SbEgptr},
    {"?eback@" SB "IEBAPEADXZ",K::SbEback},
    {"?setp@" SB "IEAAXPEAD0@Z",K::SbSetp2},
    {"?setp@" SB "IEAAXPEAD00@Z",K::SbSetp3},
    {"?pbase@" SB "IEBAPEADXZ",K::SbPbase},
    {"?pbump@" SB "IEAAXH@Z",K::SbPbump},
    {"?getloc@" SB "QEBA?AVlocale@2@XZ",K::SbGetloc},
    {"?_Pnavail@" SB "IEBA_JXZ",K::SbPnavail},
    {"?_Init@" SB "IEAAXXZ",K::SbInit0},
    {"?_Init@" SB "IEAAXPEAPEAD0PEAH001@Z",K::SbInit6},
    {"?_Gninc@" SB "IEAAPEADXZ",K::SbGninc},
    {"?_Gndec@" SB "IEAAPEADXZ",K::SbGndec},
    {"?_Gnavail@" SB "IEBA_JXZ",K::SbGnavail},
    {"?snextc@" SB "QEAAHXZ",K::SbSnextc},
    {"?sgetc@" SB "QEAAHXZ",K::SbSgetc},
    {"?sbumpc@" SB "QEAAHXZ",K::SbSbumpc},
    {"?sgetn@" SB "QEAA_JPEAD_J@Z",K::SbSgetn},
    {"?sungetc@" SB "QEAAHXZ",K::SbSungetc},
    {"?sputbackc@" SB "QEAAHD@Z",K::SbSputbackc},
    {"?swap@" SB "IEAAXAEAV12@@Z",K::SbSwap},
    {"?pubsync@" SB "QEAAHXZ",K::SbPubsync},
    {"?pubimbue@" SB "QEAA?AVlocale@2@AEBV32@@Z",K::SbPubimbue},
    {"?in_avail@" SB "QEAA_JXZ",K::SbInAvail},

    {"?xsputn@" WSB "MEAA_JPEB_W_J@Z",K::SbXsputn,true},
    {"?xsgetn@" WSB "MEAA_JPEA_W_J@Z",K::SbXsgetn,true},
    {"?showmanyc@" WSB "MEAA_JXZ",K::SbShowmanyc,true},
    {"?uflow@" WSB "MEAAGXZ",K::SbUflow,true},
    {"?sync@" WSB "MEAAHXZ",K::SbSync,true},
    {"?imbue@" WSB "MEAAXAEBVlocale@2@@Z",K::SbImbue,true},
    {"?_Unlock@" WSB "UEAAXXZ",K::SbUnlock,true},
    {"?_Lock@" WSB "UEAAXXZ",K::SbLock,true},
    {"?setbuf@" WSB "MEAAPEAV12@PEA_W_J@Z",K::SbSetbuf,true},
    {"?underflow@" WSB "MEAAGXZ",K::SbUnderflow,true},
    {"?pbackfail@" WSB "MEAAGG@Z",K::SbPbackfail,true},
    {"?seekpos@" WSB "MEAA" FPOS "V32@H@Z",K::SbSeekpos,true},
    {"?seekoff@" WSB "MEAA" FPOS "_JHH@Z",K::SbSeekoff,true},
    {"?overflow@" WSB "MEAAGG@Z",K::SbOverflow,true},
    {"??1" WSB "UEAA@XZ",K::SbDtor,true},
    {"??0" WSB "IEAA@XZ",K::SbCtor,true},
    {"??0" WSB "IEAA@AEBV01@@Z",K::SbCopy,true},
    {"?sputn@" WSB "QEAA_JPEB_W_J@Z",K::SbSputn,true},
    {"?sputc@" WSB "QEAAG_W@Z",K::SbSputc,true},
    {"?_Pninc@" WSB "IEAAPEA_WXZ",K::SbPninc,true},
    {"?setg@" WSB "IEAAXPEA_W00@Z",K::SbSetg,true},
    {"?pptr@" WSB "IEBAPEA_WXZ",K::SbPptr,true},
    {"?gptr@" WSB "IEBAPEA_WXZ",K::SbGptr,true},
    {"?gbump@" WSB "IEAAXH@Z",K::SbGbump,true},
    {"?epptr@" WSB "IEBAPEA_WXZ",K::SbEpptr,true},
    {"?egptr@" WSB "IEBAPEA_WXZ",K::SbEgptr,true},
    {"?eback@" WSB "IEBAPEA_WXZ",K::SbEback,true},
    {"?setp@" WSB "IEAAXPEA_W0@Z",K::SbSetp2,true},
    {"?setp@" WSB "IEAAXPEA_W00@Z",K::SbSetp3,true},
    {"?pbase@" WSB "IEBAPEA_WXZ",K::SbPbase,true},
    {"?pbump@" WSB "IEAAXH@Z",K::SbPbump,true},
    {"?getloc@" WSB "QEBA?AVlocale@2@XZ",K::SbGetloc,true},
    {"?_Pnavail@" WSB "IEBA_JXZ",K::SbPnavail,true},
    {"?_Init@" WSB "IEAAXXZ",K::SbInit0,true},
    {"?_Init@" WSB "IEAAXPEAPEA_W0PEAH001@Z",K::SbInit6,true},
    {"?_Gninc@" WSB "IEAAPEA_WXZ",K::SbGninc,true},
    {"?_Gndec@" WSB "IEAAPEA_WXZ",K::SbGndec,true},
    {"?_Gnavail@" WSB "IEBA_JXZ",K::SbGnavail,true},
    {"?snextc@" WSB "QEAAGXZ",K::SbSnextc,true},
    {"?sgetc@" WSB "QEAAGXZ",K::SbSgetc,true},
    {"?sbumpc@" WSB "QEAAGXZ",K::SbSbumpc,true},
    {"?sgetn@" WSB "QEAA_JPEA_W_J@Z",K::SbSgetn,true},
    {"?sungetc@" WSB "QEAAGXZ",K::SbSungetc,true},
    {"?sputbackc@" WSB "QEAAG_W@Z",K::SbSputbackc,true},
    {"?swap@" WSB "IEAAXAEAV12@@Z",K::SbSwap,true},
    {"?pubsync@" WSB "QEAAHXZ",K::SbPubsync,true},
    {"?pubimbue@" WSB "QEAA?AVlocale@2@AEBV32@@Z",K::SbPubimbue,true},
    {"?in_avail@" WSB "QEAA_JXZ",K::SbInAvail,true},

    {"?setstate@" IOS "QEAAXH_N@Z",K::IosSetstate},
    {"??1" IOS "UEAA@XZ",K::IosDtor},
    {"??0" IOS "IEAA@XZ",K::IosCtor},
    {"?rdbuf@" IOS "QEBAPEAV" SBA "2@XZ",K::IosRdbuf},
    {"?tie@" IOS "QEBAPEAV" OSA "2@XZ",K::IosTie},
    {"?fill@" IOS "QEBADXZ",K::IosFill},
    {"?widen@" IOS "QEBADD@Z",K::IosWiden},
    {"?imbue@" IOS "QEAA?AVlocale@2@AEBV32@@Z",K::IosImbue},
    {"?clear@" IOS "QEAAXH_N@Z",K::IosClear},
    {"?rdbuf@" IOS "QEAAPEAV" SBA "2@PEAV32@@Z",K::IosSetRdbuf},
    {"?init@" IOS "IEAAXPEAV" SBA "2@_N@Z",K::IosInit},
    {"?fill@" IOS "QEAADD@Z",K::IosSetFill},
    {"?tie@" IOS "QEAAPEAV" OSA "2@PEAV32@@Z",K::IosSetTie},
    {"?narrow@" IOS "QEBADDD@Z",K::IosNarrow},
    {"?copyfmt@" IOS "QEAAAEAV12@AEBV12@@Z",K::IosCopyfmt},
    {"?swap@" IOS "IEAAXAEAV12@@Z",K::IosSwap},

    {"?setstate@" WIOS "QEAAXH_N@Z",K::IosSetstate,true},
    {"??1" WIOS "UEAA@XZ",K::IosDtor,true},
    {"??0" WIOS "IEAA@XZ",K::IosCtor,true},
    {"?rdbuf@" WIOS "QEBAPEAV" WSBA "2@XZ",K::IosRdbuf,true},
    {"?tie@" WIOS "QEBAPEAV" WOSA "2@XZ",K::IosTie,true},
    {"?fill@" WIOS "QEBA_WXZ",K::IosFill,true},
    {"?widen@" WIOS "QEBA_WD@Z",K::IosWiden,true},
    {"?imbue@" WIOS "QEAA?AVlocale@2@AEBV32@@Z",K::IosImbue,true},
    {"?clear@" WIOS "QEAAXH_N@Z",K::IosClear,true},
    {"?rdbuf@" WIOS "QEAAPEAV" WSBA "2@PEAV32@@Z",K::IosSetRdbuf,true},
    {"?init@" WIOS "IEAAXPEAV" WSBA "2@_N@Z",K::IosInit,true},
    {"?fill@" WIOS "QEAA_W_W@Z",K::IosSetFill,true},
    {"?tie@" WIOS "QEAAPEAV" WOSA "2@PEAV32@@Z",K::IosSetTie,true},
    {"?narrow@" WIOS "QEBAD_WD@Z",K::IosNarrow,true},
    {"?copyfmt@" WIOS "QEAAAEAV12@AEBV12@@Z",K::IosCopyfmt,true},
    {"?swap@" WIOS "IEAAXAEAV12@@Z",K::IosSwap,true},

    {"?width@ios_base@std@@QEBA_JXZ",K::BaseWidth},
    {"?width@ios_base@std@@QEAA_J_J@Z",K::BaseSetWidth},
    {"?good@ios_base@std@@QEBA_NXZ",K::BaseGood},
    {"?flags@ios_base@std@@QEBAHXZ",K::BaseFlags},
    {"??Bios_base@std@@QEBA_NXZ",K::BaseBool},
    {"??7ios_base@std@@QEBA_NXZ",K::BaseNot},
    {"?fail@ios_base@std@@QEBA_NXZ",K::BaseFail},
    {"?eof@ios_base@std@@QEBA_NXZ",K::BaseEof},
    {"?bad@ios_base@std@@QEBA_NXZ",K::BaseBad},
    {"?setf@ios_base@std@@QEAAHHH@Z",K::BaseSetf2},
    {"?setf@ios_base@std@@QEAAHH@Z",K::BaseSetf1},
    {"?unsetf@ios_base@std@@QEAAXH@Z",K::BaseUnsetf},
    {"?rdstate@ios_base@std@@QEBAHXZ",K::BaseRdstate},
    {"?precision@ios_base@std@@QEBA_JXZ",K::BasePrecision},
    {"?getloc@ios_base@std@@QEBA?AVlocale@2@XZ",K::BaseGetloc},
    {"?clear@ios_base@std@@QEAAXH_N@Z",K::BaseClear},
    {"?_Init@ios_base@std@@IEAAXXZ",K::BaseInit},
    {"?_Addstd@ios_base@std@@SAXPEAV12@@Z",K::BaseAddstd},
    {"??1ios_base@std@@UEAA@XZ",K::BaseDtor},
    {"??0ios_base@std@@IEAA@XZ",K::BaseCtor},
    {"?flags@ios_base@std@@QEAAHH@Z",K::BaseSetFlags},
    {"?precision@ios_base@std@@QEAA_J_J@Z",K::BaseSetPrecision},
    {"?exceptions@ios_base@std@@QEBAHXZ",K::BaseExceptions},
    {"?exceptions@ios_base@std@@QEAAXH@Z",K::BaseSetExceptions},
    {"?setstate@ios_base@std@@QEAAXH_N@Z",K::BaseSetstate},
    {"?copyfmt@ios_base@std@@QEAAAEAV12@AEBV12@@Z",K::BaseCopyfmt},
    {"?iword@ios_base@std@@QEAAAEAJH@Z",K::BaseIword},
    {"?pword@ios_base@std@@QEAAAEAPEAXH@Z",K::BasePword},
    {"?xalloc@ios_base@std@@SAHXZ",K::BaseXalloc},
    {"?register_callback@ios_base@std@@QEAAXP6AXW4event@12@AEAV12@H@ZH@Z",K::BaseRegister},
    {"?imbue@ios_base@std@@QEAA?AVlocale@2@AEBV32@@Z",K::BaseImbue},
    {"?swap@ios_base@std@@QEAAXAEAV12@@Z",K::BaseSwap},

    {"?flush@" OS "QEAAAEAV12@XZ",K::OsFlush},
    {"?_Osfx@" OS "QEAAXXZ",K::OsOsfx},
    {"??1" OS "UEAA@XZ",K::OsDtor},
    {"??0" OS "QEAA@PEAV" SBA "1@_N@Z",K::OsCtor},
    {"?put@" OS "QEAAAEAV12@D@Z",K::OsPut},
    {"?write@" OS "QEAAAEAV12@PEBD_J@Z",K::OsWrite},
    {"?tellp@" OS "QEAA" FPOS "XZ",K::OsTellp},
    {"?seekp@" OS "QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z",K::OsSeekp},
    {"??6" OS "QEAAAEAV01@P6AAEAV01@AEAV01@@Z@Z",K::OsManip},
    {"??6" OS "QEAAAEAV01@P6AAEAVios_base@1@AEAV21@@Z@Z",K::OsIosManip},
    {"??6" OS "QEAAAEAV01@H@Z",K::OsInt},
    {"??6" OS "QEAAAEAV01@I@Z",K::OsUInt},
    {"??6" OS "QEAAAEAV01@J@Z",K::OsLong},
    {"??6" OS "QEAAAEAV01@K@Z",K::OsULong},
    {"??6" OS "QEAAAEAV01@_J@Z",K::OsLLong},
    {"??6" OS "QEAAAEAV01@_K@Z",K::OsULLong},
    {"??6" OS "QEAAAEAV01@F@Z",K::OsShort},
    {"??6" OS "QEAAAEAV01@G@Z",K::OsUShort},
    {"??6" OS "QEAAAEAV01@_N@Z",K::OsBool},
    {"??6" OS "QEAAAEAV01@N@Z",K::OsDouble},
    {"??6" OS "QEAAAEAV01@M@Z",K::OsFloat},
    {"??6" OS "QEAAAEAV01@O@Z",K::OsDouble}, // long double is binary64
    {"??6" OS "QEAAAEAV01@PEBX@Z",K::OsPtr},
    {"??6" OS "QEAAAEAV01@PEAV" SBA "1@@Z",K::OsBuf},
    {"??6" OS "QEAAAEAV01@P6AAEAV" IOSA "1@AEAV21@@Z@Z",K::OsIosManip},
    {"?seekp@" OS "QEAAAEAV12@_JH@Z",K::OsSeekp2},
    {"??_D" OS "QEAAXXZ",K::OsVbase},
    {"?swap@" OS "IEAAXAEAV12@@Z",K::OsSwap},
    {"?opfx@" OS "QEAA_NXZ",K::OsOpfx},
    {"?osfx@" OS "QEAAXXZ",K::OsOsfx},

    {"?flush@" WOS "QEAAAEAV12@XZ",K::OsFlush,true},
    {"?_Osfx@" WOS "QEAAXXZ",K::OsOsfx,true},
    {"??1" WOS "UEAA@XZ",K::OsDtor,true},
    {"??0" WOS "QEAA@PEAV" WSBA "1@_N@Z",K::OsCtor,true},
    {"?put@" WOS "QEAAAEAV12@_W@Z",K::OsPut,true},
    {"?write@" WOS "QEAAAEAV12@PEB_W_J@Z",K::OsWrite,true},
    {"?tellp@" WOS "QEAA" FPOS "XZ",K::OsTellp,true},
    {"?seekp@" WOS "QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z",K::OsSeekp,true},
    {"??6" WOS "QEAAAEAV01@P6AAEAV01@AEAV01@@Z@Z",K::OsManip,true},
    {"??6" WOS "QEAAAEAV01@P6AAEAVios_base@1@AEAV21@@Z@Z",K::OsIosManip,true},
    {"??6" WOS "QEAAAEAV01@H@Z",K::OsInt,true},
    {"??6" WOS "QEAAAEAV01@I@Z",K::OsUInt,true},
    {"??6" WOS "QEAAAEAV01@J@Z",K::OsLong,true},
    {"??6" WOS "QEAAAEAV01@K@Z",K::OsULong,true},
    {"??6" WOS "QEAAAEAV01@_J@Z",K::OsLLong,true},
    {"??6" WOS "QEAAAEAV01@_K@Z",K::OsULLong,true},
    {"??6" WOS "QEAAAEAV01@F@Z",K::OsShort,true},
    {"??6" WOS "QEAAAEAV01@G@Z",K::OsUShort,true},
    {"??6" WOS "QEAAAEAV01@_N@Z",K::OsBool,true},
    {"??6" WOS "QEAAAEAV01@N@Z",K::OsDouble,true},
    {"??6" WOS "QEAAAEAV01@O@Z",K::OsDouble,true},
    {"??6" WOS "QEAAAEAV01@M@Z",K::OsFloat,true},
    {"??6" WOS "QEAAAEAV01@PEBX@Z",K::OsPtr,true},
    {"??6" WOS "QEAAAEAV01@PEAV" WSBA "1@@Z",K::OsBuf,true},
    {"?seekp@" WOS "QEAAAEAV12@_JH@Z",K::OsSeekp2,true},
    {"??_D" WOS "QEAAXXZ",K::OsVbase,true},
    {"?swap@" WOS "IEAAXAEAV12@@Z",K::OsSwap,true},

    {"??1" IS "UEAA@XZ",K::IsDtor},
    {"??0" IS "QEAA@PEAV" SBA "1@_N@Z",K::IsCtor},
    {"?_Ipfx@" IS "QEAA_N_N@Z",K::IsIpfx},
    {"?read@" IS "QEAAAEAV12@PEAD_J@Z",K::IsRead},
    {"?peek@" IS "QEAAHXZ",K::IsPeek},
    {"?get@" IS "QEAAHXZ",K::IsGet},
    {"?gcount@" IS "QEBA_JXZ",K::IsGcount},
    {"?tellg@" IS "QEAA" FPOS "XZ",K::IsTellg},
    {"?seekg@" IS "QEAAAEAV12@_JH@Z",K::IsSeekg2},
    {"?seekg@" IS "QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z",K::IsSeekgPos},
    {"?getline@" IS "QEAAAEAV12@PEAD_J@Z",K::IsGetline},
    {"??5" IS "QEAAAEAV01@P6AAEAVios_base@1@AEAV21@@Z@Z",K::IsIosManip},
    {"??5" IS "QEAAAEAV01@AEAN@Z",K::IsDouble},
    {"??5" IS "QEAAAEAV01@AEAM@Z",K::IsFloat},
    {"??5" IS "QEAAAEAV01@AEAI@Z",K::IsUInt},
    {"??5" IS "QEAAAEAV01@AEA_K@Z",K::IsULLong},
    {"??5" IS "QEAAAEAV01@AEAJ@Z",K::IsLong},
    {"??5" IS "QEAAAEAV01@AEAH@Z",K::IsInt},
    {"??5" IS "QEAAAEAV01@AEA_J@Z",K::IsLLong},
    {"??5" IS "QEAAAEAV01@AEAF@Z",K::IsShort},
    {"??5" IS "QEAAAEAV01@AEAG@Z",K::IsUShort},
    {"??5" IS "QEAAAEAV01@AEAK@Z",K::IsULong},
    {"??5" IS "QEAAAEAV01@AEA_N@Z",K::IsBool},
    {"??5" IS "QEAAAEAV01@AEAO@Z",K::IsDouble},
    {"??5" IS "QEAAAEAV01@AEAPEAX@Z",K::IsPtr},
    {"??5" IS "QEAAAEAV01@PEAV" SBA "1@@Z",K::IsBuf},
    {"??5" IS "QEAAAEAV01@P6AAEAV01@AEAV01@@Z@Z",K::OsManip},
    {"?get@" IS "QEAAAEAV12@AEAD@Z",K::IsGetChar},
    {"?get@" IS "QEAAAEAV12@PEAD_J@Z",K::IsGetN},
    {"?get@" IS "QEAAAEAV12@PEAD_JD@Z",K::IsGetNDelim},
    {"?getline@" IS "QEAAAEAV12@PEAD_JD@Z",K::IsGetlineDelim},
    {"?ignore@" IS "QEAAAEAV12@_JH@Z",K::IsIgnore},
    {"?putback@" IS "QEAAAEAV12@D@Z",K::IsPutback},
    {"?unget@" IS "QEAAAEAV12@XZ",K::IsUnget},
    {"?readsome@" IS "QEAA_JPEAD_J@Z",K::IsReadsome},
    {"?sync@" IS "QEAAHXZ",K::IsSync},
    {"??_D" IS "QEAAXXZ",K::IsVbase},
    {"?swap@" IS "IEAAXAEAV12@@Z",K::IsSwap},

    {"??1" WIS "UEAA@XZ",K::IsDtor,true},
    {"??0" WIS "QEAA@PEAV" WSBA "1@_N@Z",K::IsCtor,true},
    {"?_Ipfx@" WIS "QEAA_N_N@Z",K::IsIpfx,true},
    {"?read@" WIS "QEAAAEAV12@PEA_W_J@Z",K::IsRead,true},
    {"?peek@" WIS "QEAAGXZ",K::IsPeek,true},
    {"?get@" WIS "QEAAGXZ",K::IsGet,true},
    {"?gcount@" WIS "QEBA_JXZ",K::IsGcount,true},
    {"?tellg@" WIS "QEAA" FPOS "XZ",K::IsTellg,true},
    {"?seekg@" WIS "QEAAAEAV12@_JH@Z",K::IsSeekg2,true},
    {"?seekg@" WIS "QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z",K::IsSeekgPos,true},
    {"?getline@" WIS "QEAAAEAV12@PEA_W_J@Z",K::IsGetline,true},
    {"??5" WIS "QEAAAEAV01@P6AAEAVios_base@1@AEAV21@@Z@Z",K::IsIosManip,true},
    {"??5" WIS "QEAAAEAV01@AEAN@Z",K::IsDouble,true},
    {"??5" WIS "QEAAAEAV01@AEAM@Z",K::IsFloat,true},
    {"??5" WIS "QEAAAEAV01@AEAI@Z",K::IsUInt,true},
    {"??5" WIS "QEAAAEAV01@AEA_K@Z",K::IsULLong,true},
    {"??5" WIS "QEAAAEAV01@AEAJ@Z",K::IsLong,true},
    {"??5" WIS "QEAAAEAV01@AEAH@Z",K::IsInt,true},
    {"??5" WIS "QEAAAEAV01@AEA_J@Z",K::IsLLong,true},
    {"??5" WIS "QEAAAEAV01@AEAF@Z",K::IsShort,true},
    {"??5" WIS "QEAAAEAV01@AEAG@Z",K::IsUShort,true},
    {"??5" WIS "QEAAAEAV01@AEAK@Z",K::IsULong,true},
    {"??5" WIS "QEAAAEAV01@AEA_N@Z",K::IsBool,true},
    {"??5" WIS "QEAAAEAV01@AEAO@Z",K::IsDouble,true},
    {"??5" WIS "QEAAAEAV01@AEAPEAX@Z",K::IsPtr,true},
    {"??5" WIS "QEAAAEAV01@PEAV" WSBA "1@@Z",K::IsBuf,true},
    {"??5" WIS "QEAAAEAV01@P6AAEAV01@AEAV01@@Z@Z",K::OsManip,true},
    {"?get@" WIS "QEAAAEAV12@AEA_W@Z",K::IsGetChar,true},
    {"?get@" WIS "QEAAAEAV12@PEA_W_J@Z",K::IsGetN,true},
    {"?get@" WIS "QEAAAEAV12@PEA_W_J_W@Z",K::IsGetNDelim,true},
    {"?getline@" WIS "QEAAAEAV12@PEA_W_J_W@Z",K::IsGetlineDelim,true},
    {"?ignore@" WIS "QEAAAEAV12@_JG@Z",K::IsIgnore,true},
    {"?putback@" WIS "QEAAAEAV12@_W@Z",K::IsPutback,true},
    {"?unget@" WIS "QEAAAEAV12@XZ",K::IsUnget,true},
    {"?readsome@" WIS "QEAA_JPEA_W_J@Z",K::IsReadsome,true},
    {"?sync@" WIS "QEAAHXZ",K::IsSync,true},
    {"??_D" WIS "QEAAXXZ",K::IsVbase,true},
    {"?swap@" WIS "IEAAXAEAV12@@Z",K::IsSwap,true},

    {"??_D" IOSM "QEAAXXZ",K::IosmVbase},
    {"?swap@" IOSM "IEAAXAEAV12@@Z",K::IosmSwap},
    {"??1" IOSM "UEAA@XZ",K::IosmDtor},
    {"??0" IOSM "QEAA@PEAV" SBA "1@@Z",K::IosmCtor},

    {"??Bid@locale@std@@QEAA_KXZ",K::LocId},
    {"?_Init@locale@std@@CAPEAV_Locimp@12@_N@Z",K::LocInit},
    {"?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ",K::LocGlobal},
    {"?classic@locale@std@@SAAEBV12@XZ",K::LocClassic},
    {"?global@locale@std@@SA?AV12@AEBV12@@Z",K::LocSetGlobal},
    {"?_New_Locimp@_Locimp@locale@std@@CAPEAV123@AEBV123@@Z",K::LocimpNewCopy},
    {"?_New_Locimp@_Locimp@locale@std@@CAPEAV123@_N@Z",K::LocimpNewBool},
    {"?_Locimp_Addfac@_Locimp@locale@std@@CAXPEAV123@PEAVfacet@23@_K@Z",K::LocimpAddfac},
    {"?_Makeloc@_Locimp@locale@std@@CAPEAV123@AEBV_Locinfo@3@HPEAV123@PEBV23@@Z",K::LocimpMakeloc},
    {"?_Incref@facet@locale@std@@UEAAXXZ",K::FacetIncref},
    {"?_Decref@facet@locale@std@@UEAAPEAV_Facet_base@3@XZ",K::FacetDecref},
    {"??1facet@locale@std@@MEAA@XZ",K::FacetDtor},
    {"??0facet@locale@std@@IEAA@_K@Z",K::FacetCtor},
    {"??0_Lockit@std@@QEAA@H@Z",K::LockitCtor},
    {"??1_Lockit@std@@QEAA@XZ",K::LockitDtor},
    {"??0_Init_locks@std@@QEAA@XZ",K::InitLocksCtor},
    {"??1_Init_locks@std@@QEAA@XZ",K::InitLocksDtor},
    {"?_Getcvt@_Locinfo@std@@QEBA?AU_Cvtvec@@XZ",K::InfoGetcvt},
    {"?_W_Getmonths@_Locinfo@std@@QEBAPEBGXZ",K::InfoWMonths},
    {"?_W_Getdays@_Locinfo@std@@QEBAPEBGXZ",K::InfoWDays},
    {"??1_Locinfo@std@@QEAA@XZ",K::InfoDtor},
    {"??0_Locinfo@std@@QEAA@PEBD@Z",K::InfoCtor},
    {"??0_Locinfo@std@@QEAA@HPEBD@Z",K::InfoCtorCat},
    {"?_Getcoll@_Locinfo@std@@QEBA?AU_Collvec@@XZ",K::InfoGetcoll},
    {"?_Gettrue@_Locinfo@std@@QEBAPEBDXZ",K::InfoTrue},
    {"?_Getfalse@_Locinfo@std@@QEBAPEBDXZ",K::InfoFalse},
    {"?_Getname@_Locinfo@std@@QEBAPEBDXZ",K::InfoName},
    {"?_Getlconv@_Locinfo@std@@QEBAPEBUlconv@@XZ",K::InfoLconv},
    {"??4?$_Yarn@D@std@@QEAAAEAV01@PEBD@Z",K::YarnAssign},
    {"??4?$_Yarn@_W@std@@QEAAAEAV01@PEB_W@Z",K::WYarnAssign},
    {"?c_str@?$_Yarn@D@std@@QEBAPEBDXZ",K::YarnCstr},

    {"?_Getcat@?$ctype@D@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z",K::CtypeGetcat},
    {"?tolower@?$ctype@D@std@@QEBADD@Z",K::CtypeTolowerFn},
    {"?toupper@?$ctype@D@std@@QEBADD@Z",K::CtypeToupperFn},
    {"?toupper@?$ctype@D@std@@QEBAPEBDPEADPEBD@Z",K::CtypeToupperRangeFn},
    {"?narrow@?$ctype@D@std@@QEBADDD@Z",K::CtypeNarrowFn},
    {"?narrow@?$ctype@D@std@@QEBAPEBDPEBD0DPEAD@Z",K::CtypeNarrowRangeFn},
    {"?tolower@?$ctype@D@std@@QEBAPEBDPEADPEBD@Z",K::CtypeTolowerRangeFn},
    {"?widen@?$ctype@D@std@@QEBAPEBDPEBD0PEAD@Z",K::CtypeWidenRangeFn},
    {"?widen@?$ctype@D@std@@QEBADD@Z",K::CtypeWidenFn},
    {"?tolower@?$ctype@_W@std@@QEBA_W_W@Z",K::WctypeTolowerFn},
    {"?tolower@?$ctype@_W@std@@QEBAPEB_WPEA_WPEB_W@Z",K::WctypeTolowerRangeFn},
    {"?is@?$ctype@_W@std@@QEBA_NF_W@Z",K::WctypeIsFn},
    {"?_Getcat@?$ctype@_W@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z",K::WctypeGetcat},

    {"?unshift@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEAD1AEAPEAD@Z",K::CvtUnshiftFn},
    {"?out@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z",K::CvtOutFn},
    {"?in@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z",K::CvtInFn},
    {"?_Getcat@?$codecvt@DDU_Mbstatet@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z",K::CvtGetcat},
    {"?always_noconv@codecvt_base@std@@QEBA_NXZ",K::CvtAlwaysNoconvFn},
    {"??1?$codecvt@_WDU_Mbstatet@@@std@@MEAA@XZ",K::WCvtDtor},
    {"??0?$codecvt@_WDU_Mbstatet@@@std@@QEAA@_K@Z",K::WCvtCtor},
    {"?in@?$codecvt@_WDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEA_W3AEAPEA_W@Z",K::CvtInFn},
    {"?out@?$codecvt@_WDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEB_W1AEAPEB_WPEAD3AEAPEAD@Z",K::CvtOutFn},
    {"?out@?$codecvt@_UDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEB_U1AEAPEB_UPEAD3AEAPEAD@Z",K::CvtOutFn},
    {"?out@?$codecvt@_SDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEB_S1AEAPEB_SPEAD3AEAPEAD@Z",K::CvtOutFn},
    {"??1?$codecvt@_UDU_Mbstatet@@@std@@MEAA@XZ",K::U32CvtDtor},
    {"??1?$codecvt@_SDU_Mbstatet@@@std@@MEAA@XZ",K::U16CvtDtor},
    {"??0?$codecvt@_UDU_Mbstatet@@@std@@QEAA@_K@Z",K::U32CvtCtor},
    {"??0?$codecvt@_SDU_Mbstatet@@@std@@QEAA@_K@Z",K::U16CvtCtor},

    {"?_Getcat@?$time_put@DV?$ostreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@"
     "SA_KPEAPEBVfacet@locale@2@PEBV42@@Z",K::TimePutGetcat},
    {"?put@?$time_put@DV?$ostreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@"
     "QEBA?AV?$ostreambuf_iterator@DU?$char_traits@D@std@@@2@V32@AEAVios_base@2@DPEBUtm@@PEBD3@Z",K::TimePut},

    {"?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z",K::Fiopen},
    {"?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z",K::WFiopen},
    {"?setw@std@@YA?AU?$_Smanip@_J@1@_J@Z",K::Setw},
    {"?setprecision@std@@YA?AU?$_Smanip@_J@1@_J@Z",K::Setprecision},
    {"?resetiosflags@std@@YA?AU?$_Smanip@H@1@H@Z",K::Resetiosflags},
    {"?setiosflags@std@@YA?AU?$_Smanip@H@1@H@Z",K::Setiosflags},
    {"?setbase@std@@YA?AU?$_Smanip@H@1@H@Z",K::Setbase},
    {"?_Random_device@std@@YAIXZ",K::RandomDevice},
    {"?get_new_handler@std@@YAP6AXXZXZ",K::NewHandler},
    {"_Exp",K::Exp},
    {"_LExp",K::Exp},
    {"_FExp",K::FExp},

    {"?GetCurrentThreadId@platform@details@Concurrency@@YAJXZ",K::CcThreadId},
    {"?_Schedule_chore@details@Concurrency@@YAHPEAU_Threadpool_chore@12@@Z",K::CcSchedule},
    {"?_Release_chore@details@Concurrency@@YAXPEAU_Threadpool_chore@12@@Z",K::CcRelease},
    {"?_LogWorkItemStarted@_TaskEventLogger@details@Concurrency@@QEAAXXZ",K::CcLog},
    {"?_LogWorkItemCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ",K::CcLog},
    {"?_LogTaskExecutionCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ",K::CcLog},
    {"?_LogTaskCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ",K::CcLog},
    {"?_LogScheduleTask@_TaskEventLogger@details@Concurrency@@QEAAX_N@Z",K::CcLog},
    {"?_LogCancelTask@_TaskEventLogger@details@Concurrency@@QEAAXXZ",K::CcLog},
    {"??0task_continuation_context@Concurrency@@AEAA@XZ",K::CcContextCtor},
    {"?_Capture@_ContextCallback@details@Concurrency@@AEAAXXZ",K::CcCapture},
    {"?_Reset@_ContextCallback@details@Concurrency@@AEAAXXZ",K::CcReset},
    {"?_CallInContext@_ContextCallback@details@Concurrency@@QEBAXV?$function@$$A6AXXZ@std@@_N@Z",
     K::CcCallInContext},
    {"?_ReportUnobservedException@details@Concurrency@@YAXXZ",K::CcUnobserved},
    {"?ReportUnhandledError@_ExceptionHolder@details@Concurrency@@AEAAXXZ",K::CcUnhandled},

    {"_Mbrtowc",K::Mbrtowc},
    {"_Strcoll",K::Strcoll},
    {"_Strxfrm",K::Strxfrm},
    {"_Wcscoll",K::Wcscoll},
    {"_Wcsxfrm",K::Wcsxfrm},
};

// Services that implement vtable slots of runtime-defined classes and
// function pointers handed to the guest.
constexpr Entry slots[]{
    {"msvcp.sb.sdtor",K::SbSdtor},{"msvcp.sb.lock",K::SbLock},{"msvcp.sb.unlock",K::SbUnlock},
    {"msvcp.sb.overflow",K::SbOverflow},{"msvcp.sb.pbackfail",K::SbPbackfail},
    {"msvcp.sb.showmanyc",K::SbShowmanyc},{"msvcp.sb.underflow",K::SbUnderflow},{"msvcp.sb.uflow",K::SbUflow},
    {"msvcp.sb.xsgetn",K::SbXsgetn},{"msvcp.sb.xsputn",K::SbXsputn},{"msvcp.sb.seekoff",K::SbSeekoff},
    {"msvcp.sb.seekpos",K::SbSeekpos},{"msvcp.sb.setbuf",K::SbSetbuf},{"msvcp.sb.sync",K::SbSync},
    {"msvcp.sb.imbue",K::SbImbue},
    {"msvcp.file.overflow",K::FileOverflow},{"msvcp.file.pbackfail",K::FilePbackfail},
    {"msvcp.file.underflow",K::FileUnderflow},{"msvcp.file.uflow",K::FileUflow},
    {"msvcp.file.xsgetn",K::FileXsgetn},{"msvcp.file.xsputn",K::FileXsputn},
    {"msvcp.file.seekoff",K::FileSeekoff},{"msvcp.file.seekpos",K::FileSeekpos},{"msvcp.file.sync",K::FileSync},
    {"msvcp.ios_base.sdtor",K::BaseSdtor},{"msvcp.ios.sdtor",K::IosSdtor},
    {"msvcp.wsb.sdtor",K::SbSdtor,true},
    {"msvcp.wsb.lock",K::SbLock,true},
    {"msvcp.wsb.unlock",K::SbUnlock,true},
    {"msvcp.wsb.overflow",K::SbOverflow,true},
    {"msvcp.wsb.pbackfail",K::SbPbackfail,true},
    {"msvcp.wsb.showmanyc",K::SbShowmanyc,true},
    {"msvcp.wsb.underflow",K::SbUnderflow,true},
    {"msvcp.wsb.uflow",K::SbUflow,true},
    {"msvcp.wsb.xsgetn",K::SbXsgetn,true},
    {"msvcp.wsb.xsputn",K::SbXsputn,true},
    {"msvcp.wsb.seekoff",K::SbSeekoff,true},
    {"msvcp.wsb.seekpos",K::SbSeekpos,true},
    {"msvcp.wsb.setbuf",K::SbSetbuf,true},
    {"msvcp.wsb.sync",K::SbSync,true},
    {"msvcp.wsb.imbue",K::SbImbue,true},
    {"msvcp.wios.sdtor",K::IosSdtor,true},{"msvcp.wistream.vdtor",K::IsVdtor,true},
    {"msvcp.wostream.vdtor",K::OsVdtor,true},{"msvcp.time_put.do_put",K::TimeDoPut},
    {"msvcp.istream.vdtor",K::IsVdtor},{"msvcp.ostream.vdtor",K::OsVdtor},{"msvcp.iostream.vdtor",K::IosmVdtor},
    {"msvcp.facet.sdtor",K::FacetSdtor},{"msvcp.facet.incref",K::FacetIncref},
    {"msvcp.facet.decref",K::FacetDecref},{"msvcp.locimp.sdtor",K::LocimpSdtor},
    {"msvcp.ctype.tolower_range",K::CtypeTolowerRange},{"msvcp.ctype.tolower",K::CtypeTolower},
    {"msvcp.ctype.toupper_range",K::CtypeToupperRange},{"msvcp.ctype.toupper",K::CtypeToupper},
    {"msvcp.ctype.widen_range",K::CtypeWidenRange},{"msvcp.ctype.widen",K::CtypeWiden},
    {"msvcp.ctype.narrow_range",K::CtypeNarrowRange},{"msvcp.ctype.narrow",K::CtypeNarrow},
    {"msvcp.wctype.is_range",K::WctypeIsRange},{"msvcp.wctype.is",K::WctypeIs},
    {"msvcp.wctype.scan_is",K::WctypeScanIs},{"msvcp.wctype.scan_not",K::WctypeScanNot},
    {"msvcp.wctype.tolower_range",K::WctypeTolowerRange},{"msvcp.wctype.tolower",K::WctypeTolower},
    {"msvcp.wctype.toupper_range",K::WctypeToupperRange},{"msvcp.wctype.toupper",K::WctypeToupper},
    {"msvcp.wctype.widen_range",K::WctypeWidenRange},{"msvcp.wctype.widen",K::WctypeWiden},
    {"msvcp.wctype.narrow_range",K::WctypeNarrowRange},{"msvcp.wctype.narrow",K::WctypeNarrow},
    {"msvcp.cvt.noconv_true",K::CvtNoconvTrue},{"msvcp.cvt.noconv_false",K::CvtNoconvFalse},
    {"msvcp.cvt.one",K::CvtOne},{"msvcp.cvt.zero",K::CvtZero},{"msvcp.cvt.noconv",K::CvtNoconv},
    {"msvcp.cvt.unshift_noconv",K::CvtUnshiftNoconv},{"msvcp.cvt.unshift_ok",K::CvtUnshiftOk},
    {"msvcp.cvt.char_length",K::CvtCharLength},{"msvcp.cvt.wide_max",K::CvtWideMax},
    {"msvcp.cvt.wide_encoding",K::CvtWideEncoding},{"msvcp.cvt.wide_in",K::CvtWideIn},
    {"msvcp.cvt.wide_out",K::CvtWideOut},{"msvcp.cvt.wide_length",K::CvtWideLength},
    {"msvcp.cvt.utf_max",K::CvtUtfMax},{"msvcp.cvt.u16_in",K::CvtU16In},{"msvcp.cvt.u16_out",K::CvtU16Out},
    {"msvcp.cvt.u16_length",K::CvtU16Length},{"msvcp.cvt.u32_in",K::CvtU32In},
    {"msvcp.cvt.u32_out",K::CvtU32Out},{"msvcp.cvt.u32_length",K::CvtU32Length},
    {"msvcp.manip.width",K::ManipWidth},{"msvcp.manip.precision",K::ManipPrecision},
    {"msvcp.manip.resetflags",K::ManipResetflags},{"msvcp.manip.setflags",K::ManipSetflags},
    {"msvcp.manip.base",K::ManipBase},{"msvcp.chore.callback",K::CcChoreCallback},
};

// Data exports and their offsets in the static block.
struct DataEntry { Name name; Va offset; };
constexpr Va block_size = 0x1000;
constexpr Va table_offset = 0, vb_ostream = 0x200, vb_istream = 0x208, vb_iostream_is = 0x210,
             vb_iostream_os = 0x218, classic_offset = 0x240, raise_offset = 0x2a0, id_count = 0x2a8, cout_offset = 0x300,
             cin_offset = 0x380, cerr_offset = 0x400, clog_offset = 0x480, filebuf_offset = 0x500;
constexpr Va id_ctype = 0x260, id_codecvt = 0x268, id_wcodecvt = 0x270, id_collate = 0x278,
             id_numpunct = 0x280, id_wctype = 0x288, id_wcollate = 0x290, id_timeput = 0x298,
             xalloc_index = 0x2ac;
constexpr DataEntry data_exports[]{
    {"?id@?$ctype@D@std@@2V0locale@2@A",id_ctype},
    {"?id@?$codecvt@DDU_Mbstatet@@@std@@2V0locale@2@A",id_codecvt},
    {"?id@?$codecvt@_WDU_Mbstatet@@@std@@2V0locale@2@A",id_wcodecvt},
    {"?id@?$collate@D@std@@2V0locale@2@A",id_collate},
    {"?id@?$numpunct@D@std@@2V0locale@2@A",id_numpunct},
    {"?id@?$ctype@_W@std@@2V0locale@2@A",id_wctype},
    {"?id@?$collate@_W@std@@2V0locale@2@A",id_wcollate},
    {"?id@?$time_put@DV?$ostreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@2V0locale@2@A",id_timeput},
    {"?_Index@ios_base@std@@0HA",xalloc_index},
    {"?_Raise_handler@std@@3P6AXAEBVexception@stdext@@@ZEA",raise_offset},
    {"?_Id_cnt@id@locale@std@@0HA",id_count},
    {"?cout@std@@3V" OSA "1@A",cout_offset},
    {"?cin@std@@3V" ISA "1@A",cin_offset},
    {"?cerr@std@@3V" OSA "1@A",cerr_offset},
    {"?clog@std@@3V" OSA "1@A",clog_offset},
};
// Exported vtables: the export is the address of the first slot.
struct VtableEntry { Name name, type; };
constexpr VtableEntry vtable_exports[]{
    {"??_7" SB "6B@","std::basic_streambuf<char>"},{"??_7" WSB "6B@","std::basic_streambuf<wchar_t>"},
    {"??_7" IOS "6B@","std::basic_ios<char>"},{"??_7" WIOS "6B@","std::basic_ios<wchar_t>"},
    {"??_7" OS "6B@","std::basic_ostream<char>"},{"??_7" WOS "6B@","std::basic_ostream<wchar_t>"},
    {"??_7" IS "6B@","std::basic_istream<char>"},{"??_7" WIS "6B@","std::basic_istream<wchar_t>"},
    {"??_7" IOSM "6B@","std::basic_iostream<char>"},{"??_7ios_base@std@@6B@","std::ios_base"},
};
// Virtual-base tables of the streams.
constexpr DataEntry vbtable_exports[]{
    {"??_8" OS "7B@",vb_ostream},{"??_8" WOS "7B@",vb_ostream},
    {"??_8" IS "7B@",vb_istream},{"??_8" WIS "7B@",vb_istream},
};

#undef SB
#undef WSB
#undef IOS
#undef WIOS
#undef OS
#undef WOS
#undef IS
#undef FPOS
#undef WIS
#undef IOSM
#undef IOSA
#undef IOSMA
#undef SBA
#undef WSBA
#undef OSA
#undef WOSA
#undef ISA

const std::unordered_map<Name,Service>& export_keys() {
    static const auto table = [] {
        std::unordered_map<Name,Service> keys;
        for (const auto& e : exports) keys.emplace(e.name,Service{e.key,e.wide});
        return keys;
    }();
    return table;
}

const std::unordered_map<Name,Service>& slot_keys() {
    static const auto table = [] {
        std::unordered_map<Name,Service> keys;
        for (const auto& e : slots) keys.emplace(e.name,Service{e.key,e.wide});
        return keys;
    }();
    return table;
}

// Arguments beyond the four register slots are read from the caller's
// stack only for functions that take them; a callback entered at the top
// of a fresh thread stack has nothing mapped above its home area.
unsigned arity(K key) {
    switch (key) {
    case K::SbInit6: return 7;
    case K::CvtInFn: case K::CvtOutFn: case K::CvtNoconv: case K::CvtWideIn: case K::CvtWideOut:
    case K::CvtU16In: case K::CvtU16Out: case K::CvtU32In: case K::CvtU32Out: return 8;
    case K::CvtUnshiftFn: case K::CvtUnshiftNoconv: case K::CvtUnshiftOk: case K::CvtCharLength:
    case K::CvtWideLength: case K::CvtU16Length: case K::CvtU32Length: case K::CtypeNarrowRange:
    case K::WctypeNarrowRange: case K::SbSeekoff: case K::FileSeekoff: case K::Mbrtowc: case K::Strcoll:
    case K::Strxfrm: case K::Wcscoll: case K::Wcsxfrm: case K::CtypeNarrowRangeFn: return 5;
    case K::TimePut: case K::TimeDoPut: return 8;
    default: return 4;
    }
}

std::optional<Service> key_of(Name name) {
    const auto& table = name.starts_with("msvcp.") ? slot_keys() : export_keys();
    const auto found = table.find(name);
    if (found == table.end()) return std::nullopt;
    return found->second;
}

// ios_base / basic_ios fields.
constexpr Va f_stdstr = 0x08, f_state = 0x10, f_except = 0x14, f_flags = 0x18, f_prec = 0x20, f_width = 0x28,
             f_arr = 0x30, f_calls = 0x38, f_ploc = 0x40, f_sb = 0x48, f_tie = 0x50, f_fill = 0x58;
// basic_streambuf indirection cells and locale pointer.
constexpr Va c_gfirst = 0x18, c_pfirst = 0x20, c_gnext = 0x38, c_pnext = 0x40, c_gcount = 0x50, c_pcount = 0x58,
             f_plocale = 0x60, f_file = 0x68;
// _Locimp fields.
constexpr Va l_refs = 8, l_vec = 16, l_count = 24, l_catmask = 32, l_xparent = 36, l_name = 40, locimp_size = 56;

constexpr I32 goodbit = 0, eofbit = 1, failbit = 2, badbit = 4, statmask = 0x17;
constexpr I32 fl_skipws = 1, fl_unitbuf = 2, fl_uppercase = 4, fl_showbase = 8, fl_showpoint = 0x10,
              fl_showpos = 0x20, fl_left = 0x40, fl_internal = 0x100, fl_dec = 0x200, fl_oct = 0x400,
              fl_hex = 0x800, fl_scientific = 0x1000, fl_fixed = 0x2000, fl_boolalpha = 0x4000,
              fl_adjust = 0x1c0, fl_base = 0xe00, fl_float = 0x3000;
constexpr I32 eof = -1;
constexpr int r_ok = 0, r_partial = 1, r_error = 2, r_noconv = 3;

// Classic "C" locale masks of ctype_base.
constexpr std::uint16_t m_upper = 1, m_lower = 2, m_digit = 4, m_space = 8, m_punct = 0x10, m_cntrl = 0x20,
                        m_blank = 0x40, m_xdigit = 0x80, m_alpha = 0x100;

std::uint16_t classic_mask(unsigned ch) {
    if (ch >= 128) return 0;
    std::uint16_t mask = 0;
    if (ch < 32 || ch == 127) mask |= m_cntrl;
    if (ch == ' ' || (ch >= 9 && ch <= 13)) mask |= m_space;
    if (ch == ' ' || ch == '\t') mask |= m_blank;
    if (ch >= 'A' && ch <= 'Z') mask |= m_upper | m_alpha;
    if (ch >= 'a' && ch <= 'z') mask |= m_lower | m_alpha;
    if (ch >= '0' && ch <= '9') mask |= m_digit | m_xdigit;
    if ((ch >= 'A' && ch <= 'F') || (ch >= 'a' && ch <= 'f')) mask |= m_xdigit;
    if (ch > 32 && ch < 127 && !(mask & (m_alpha | m_digit))) mask |= m_punct;
    return mask;
}

// wchar_t classification uses the runtime's Unicode tables, whose C1 bits
// are the ctype_base masks.
std::uint16_t wide_mask(unsigned ch) {
    if (ch < 128) return classic_mask(ch);
    return static_cast<std::uint16_t>(Text::character_flags(static_cast<char16_t>(ch)) & 0x1ff);
}

unsigned ascii_lower(unsigned ch) { return ch >= 'A' && ch <= 'Z' ? ch + 32 : ch; }
unsigned ascii_upper(unsigned ch) { return ch >= 'a' && ch <= 'z' ? ch - 32 : ch; }

// UTF-8 decoding of one scalar value.
struct Decoded { int status; char32_t value; unsigned length; };
Decoded decode_utf8(const std::uint8_t* p, std::size_t n) {
    if (!n) return {r_partial,0,0};
    const unsigned b0 = p[0];
    if (b0 < 0x80) return {r_ok,b0,1};
    unsigned length = b0 >= 0xc2 && b0 <= 0xdf ? 2 : b0 >= 0xe0 && b0 <= 0xef ? 3 : b0 >= 0xf0 && b0 <= 0xf4 ? 4 : 0;
    if (!length) return {r_error,0,0};
    char32_t value = b0 & (0x7f >> length);
    for (unsigned i = 1; i < length; ++i) {
        if (i >= n) return {r_partial,0,0};
        if ((p[i] & 0xc0) != 0x80) return {r_error,0,0};
        value = (value << 6) | (p[i] & 0x3f);
    }
    if ((length == 3 && value < 0x800) || (length == 4 && value < 0x10000) || value > 0x10ffff ||
        (value >= 0xd800 && value <= 0xdfff)) return {r_error,0,0};
    return {r_ok,value,length};
}

unsigned encode_utf8(char32_t v, std::uint8_t* out) {
    if (v < 0x80) { out[0] = static_cast<std::uint8_t>(v); return 1; }
    if (v < 0x800) {
        out[0] = static_cast<std::uint8_t>(0xc0 | (v >> 6));
        out[1] = static_cast<std::uint8_t>(0x80 | (v & 0x3f));
        return 2;
    }
    if (v < 0x10000) {
        out[0] = static_cast<std::uint8_t>(0xe0 | (v >> 12));
        out[1] = static_cast<std::uint8_t>(0x80 | ((v >> 6) & 0x3f));
        out[2] = static_cast<std::uint8_t>(0x80 | (v & 0x3f));
        return 3;
    }
    out[0] = static_cast<std::uint8_t>(0xf0 | (v >> 18));
    out[1] = static_cast<std::uint8_t>(0x80 | ((v >> 12) & 0x3f));
    out[2] = static_cast<std::uint8_t>(0x80 | ((v >> 6) & 0x3f));
    out[3] = static_cast<std::uint8_t>(0x80 | (v & 0x3f));
    return 4;
}

// A standard exception to raise from the calling service.
struct Raise { Name type; Name text; bool io; };
// A rethrow of the exception being handled (ios_base::clear with reraise).
struct Rethrow {};

std::string digits(U64 value, unsigned base, bool upper) {
    if (!value) return "0";
    const char* set = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    std::string text;
    for (; value; value /= base) text.push_back(set[value % base]);
    std::reverse(text.begin(),text.end());
    return text;
}

} // namespace

struct MsvcpOps {
    Runtime& r;
    Memory& m;
    Call* c;
    GuestThread* t;
    Va teb;

    template<class T> T rd(Va address) const { return m.read<T>(address); }
    template<class T> void wr(Va address, T value) { m.write<T>(address,value); }

    // ---------------------------------------------------- nested services
    Va heap(Name op, std::initializer_list<Va> values) {
        std::vector<Va> args(values);
        Call proxy(m,args);
        return r.vm_.dispatch(op,proxy).value_or(0);
    }
    Va stdio(Name op, std::initializer_list<Va> values) {
        std::vector<Va> args(values);
        Call proxy(m,args);
        return r.streams_.dispatch(op,proxy,teb).value_or(~Va{});
    }
    Va threads(Name op, std::initializer_list<Va> values) {
        std::vector<Va> args(values);
        Call proxy(m,args);
        return r.threads_.dispatch(op,proxy).value_or(0);
    }
    Va allocate(Va size) {
        const auto block = heap("malloc",{size ? size : 1});
        if (!block) throw Raise{"std::bad_alloc","text:bad_alloc",false};
        return block;
    }
    void release(Va block) { if (block) heap("free",{block}); }
    Va duplicate(const std::string& text) {
        const auto block = allocate(text.size()+1);
        m.write(block,text.c_str(),text.size()+1);
        return block;
    }
    std::string narrow(Va address) const {
        std::string text;
        for (Va i = 0; i < 65536; ++i) {
            const auto ch = rd<char>(address+i);
            if (!ch) break;
            text.push_back(ch);
        }
        return text;
    }
    void copy_guest(Va to, Va from, Va size) {
        if (!size) return;
        std::vector<std::uint8_t> bytes(size);
        m.read(from,bytes.data(),bytes.size());
        m.write(to,bytes.data(),bytes.size());
    }

    // Services owned by this file, reached directly instead of through a
    // guest callback when a vtable slot or function pointer names one.
    Va own_service(Name name) {
        {
            std::lock_guard lock(r.extra_.mutex);
            const auto found = r.extra_.msvcp_services.find(name);
            if (found != r.extra_.msvcp_services.end()) return found->second;
        }
        const auto address = r.register_service("msvcp140.dll",name);
        std::lock_guard lock(r.extra_.mutex);
        const auto [found,inserted] = r.extra_.msvcp_services.emplace(std::string(name),address);
        if (inserted) r.extra_.msvcp_slots.emplace(address,std::string(name));
        return found->second;
    }
    std::optional<Service> own(Va target) {
        std::lock_guard lock(r.extra_.mutex);
        const auto found = r.extra_.msvcp_slots.find(target);
        if (found == r.extra_.msvcp_slots.end()) return std::nullopt;
        return key_of(found->second);
    }
    Va call_function(Va target, std::span<const Va> args) {
        if (const auto service = own(target)) return invoke(service->key,args,service->wide);
        if (!c) throw std::logic_error("MSVCP callback outside guest execution");
        return c->callback(target,args);
    }
    Va vcall(Va object, unsigned slot, std::initializer_list<Va> extra = {}) {
        std::array<Va,10> args{};
        args[0] = object;
        std::copy(extra.begin(),extra.end(),args.begin()+1);
        return call_function(rd<Va>(rd<Va>(object)+8*slot),std::span(args.data(),1+extra.size()));
    }

    // ---------------------------------------------------- static data
    Va block() {
        std::call_once(r.extra_.msvcp_block_once,[&] {
            const auto base = r.vm_.allocate(block_size,true);
            if (!base) throw std::runtime_error("MSVCP data allocation failed");
            std::array<std::uint16_t,256> table{};
            for (unsigned ch = 0; ch < 256; ++ch) table[ch] = classic_mask(ch);
            m.write(base+table_offset,table.data(),sizeof(table));
            m.write(base+vb_ostream,std::array<I32,2>{0,16});
            m.write(base+vb_istream,std::array<I32,2>{0,24});
            m.write(base+vb_iostream_is,std::array<I32,2>{0,32});
            m.write(base+vb_iostream_os,std::array<I32,2>{0,16});
            std::lock_guard lock(r.extra_.mutex);
            r.extra_.msvcp_block = base;
        });
        std::lock_guard lock(r.extra_.mutex);
        return r.extra_.msvcp_block;
    }
    Va vtable(Name key) { return r.cxx_symbol(std::string("vtable:")+std::string(key)); }

    // ---------------------------------------------------- _Lockit
    void lock(I32 kind) {
        if (kind < 0 || kind >= 8) return;
        const Va owner = teb ? teb : 1;
        std::unique_lock lock(r.extra_.mutex);
        auto& entry = r.extra_.locks[kind];
        r.extra_.lock_wait.wait(lock,[&] { return !entry.owner || entry.owner == owner; });
        entry.owner = owner;
        ++entry.depth;
    }
    void unlock(I32 kind) {
        if (kind < 0 || kind >= 8) return;
        const Va owner = teb ? teb : 1;
        std::lock_guard lock(r.extra_.mutex);
        auto& entry = r.extra_.locks[kind];
        if (entry.owner != owner || !entry.depth) return;
        if (!--entry.depth) {
            entry.owner = 0;
            r.extra_.lock_wait.notify_all();
        }
    }
    struct Lockit {
        MsvcpOps& o; I32 kind;
        Lockit(MsvcpOps& ops, I32 k) : o(ops), kind(k) { o.lock(kind); }
        ~Lockit() { o.unlock(kind); }
    };

    // ---------------------------------------------------- locales
    void incref(Va facet) {
        std::lock_guard lock(r.extra_.mutex);
        wr<U32>(facet+l_refs,rd<U32>(facet+l_refs)+1);
    }
    U32 decref(Va facet) {
        std::lock_guard lock(r.extra_.mutex);
        const auto refs = rd<U32>(facet+l_refs)-1;
        wr<U32>(facet+l_refs,refs);
        return refs;
    }
    std::string yarn(Va y) {
        const auto text = rd<Va>(y);
        return text ? narrow(text) : std::string();
    }
    void set_yarn(Va y, const std::string& text) {
        release(rd<Va>(y));
        wr<Va>(y,duplicate(text));
    }
    Va new_locimp(bool transparent, const std::string& name) {
        const auto p = allocate(locimp_size);
        const std::array<std::uint8_t,locimp_size> zero{};
        m.write(p,zero.data(),zero.size());
        wr<Va>(p,vtable("std::locale::_Locimp"));
        wr<U32>(p+l_refs,1);
        wr<std::uint8_t>(p+l_xparent,transparent);
        wr<Va>(p+l_name,duplicate(name));
        return p;
    }
    void destroy_locimp(Va p, bool free_self) {
        const auto vec = rd<Va>(p+l_vec);
        const auto count = rd<Va>(p+l_count);
        for (Va i = 0; i < count; ++i) {
            const auto facet = rd<Va>(vec+8*i);
            if (!facet) continue;
            if (const auto dead = vcall(facet,2)) vcall(dead,0,{1});
        }
        release(vec);
        release(rd<Va>(p+l_name));
        wr<Va>(p+l_vec,0);
        wr<Va>(p+l_count,0);
        wr<Va>(p+l_name,0);
        if (free_self) release(p);
    }
    void release_locimp(Va p) {
        if (p && decref(p) == 0) destroy_locimp(p,true);
    }
    Va global_locale(bool reference) {
        const auto base = block();
        Va global;
        {
            std::lock_guard lock(r.extra_.mutex);
            global = r.extra_.global_locimp;
        }
        if (!global) {
            const auto p = new_locimp(false,"C");
            wr<I32>(p+l_catmask,0x3f);
            std::lock_guard lock(r.extra_.mutex);
            if (!r.extra_.global_locimp) {
                // One reference for the global pointer, one for classic().
                wr<U32>(p+l_refs,2);
                r.extra_.global_locimp = r.extra_.classic_locimp = p;
                wr<Va>(base+classic_offset+8,p);
            } else {
                // Lost a race; nothing else references the new object.
                release(rd<Va>(p+l_name));
                release(p);
            }
            global = r.extra_.global_locimp;
        }
        if (reference) incref(global);
        return global;
    }
    Va new_locale() {
        const auto p = allocate(16);
        wr<Va>(p,0);
        wr<Va>(p+8,global_locale(true));
        return p;
    }
    void delete_locale(Va p) {
        if (!p) return;
        release_locimp(rd<Va>(p+8));
        release(p);
    }
    void copy_locale(Va out, Va from_ptr) {
        incref(from_ptr);
        wr<Va>(out,0);
        wr<Va>(out+8,from_ptr);
    }
    Va facet_id(Va id) {
        if (const auto value = rd<Va>(id)) return value;
        // locale::id's conversion is inline in every module, so the counter
        // is shared with guest code under the locale lock.
        const auto counter = block()+id_count;
        Lockit guard(*this,0);
        auto value = rd<Va>(id);
        if (!value) {
            value = rd<U32>(counter)+1;
            wr<U32>(counter,static_cast<U32>(value));
            wr<Va>(id,value);
        }
        return value;
    }
    void add_facet(Va p, Va facet, Va id) {
        Lockit guard(*this,0);
        auto count = rd<Va>(p+l_count);
        auto vec = rd<Va>(p+l_vec);
        if (id >= count) {
            const auto grown = std::max<Va>(id+1,40);
            const auto fresh = allocate(8*grown);
            std::vector<std::uint8_t> zero(8*grown);
            m.write(fresh,zero.data(),zero.size());
            copy_guest(fresh,vec,8*count);
            release(vec);
            vec = fresh;
            count = grown;
            wr<Va>(p+l_vec,vec);
            wr<Va>(p+l_count,count);
        }
        vcall(facet,1);
        if (const auto old = rd<Va>(vec+8*id)) {
            if (const auto dead = vcall(old,2)) vcall(dead,0,{1});
        }
        wr<Va>(vec+8*id,facet);
    }
    Va make_facet(Name type, Va size, U32 refs) {
        const auto p = allocate(size);
        std::vector<std::uint8_t> zero(size);
        m.write(p,zero.data(),zero.size());
        wr<Va>(p,vtable(type));
        wr<U32>(p+8,refs);
        return p;
    }
    void write_cvtvec(Va out, U32 page) {
        std::array<std::uint8_t,0x2c> cvt{};
        const U32 maximum = page == 65001 ? 4 : 1;
        const I32 classic = page == 0;
        std::memcpy(cvt.data(),&page,4);
        std::memcpy(cvt.data()+4,&maximum,4);
        std::memcpy(cvt.data()+8,&classic,4);
        m.write(out,cvt.data(),cvt.size());
    }
    Va make_ctype(U32 refs) {
        const auto p = make_facet("std::ctype<char>",48,refs);
        wr<Va>(p+24,block()+table_offset);
        return p;
    }
    Va make_wctype(U32 refs) {
        const auto p = make_facet("std::ctype<wchar_t>",96,refs);
        wr<Va>(p+24,block()+table_offset);
        write_cvtvec(p+48,0);
        return p;
    }
    Va make_wcodecvt(U32 refs) {
        const auto p = make_facet("std::codecvt<wchar_t,char>",64,refs);
        write_cvtvec(p+16,0);
        return p;
    }
    static U32 code_page(const std::string& name) {
        if (name.empty() || name == "C" || name == "*") return 0;
        std::string lower;
        for (char ch : name) lower.push_back(static_cast<char>(ascii_lower(static_cast<unsigned char>(ch))));
        if (lower.find("utf8") != std::string::npos || lower.find("utf-8") != std::string::npos ||
            lower.find(".65001") != std::string::npos) return 65001;
        const auto dot = lower.rfind('.');
        if (dot != std::string::npos) {
            const auto page = std::strtoul(lower.c_str()+dot+1,nullptr,10);
            if (page > 0 && page < 65536) return static_cast<U32>(page);
        }
        return 0;
    }
    // The locale name _Locinfo reports: "C" stays "C"; other names resolve
    // through the C runtime's setlocale, which is restored afterwards.
    std::string resolve_locale(Va name) {
        const auto text = narrow(name);
        if (text == "C") return "C";
        if (!c || !t) return "*";
        auto set = [&](Va value) {
            std::vector<Va> args{0,value};
            Call proxy(m,args);
            return r.crt_locale_.dispatch("setlocale",proxy,r.streams_,teb).value_or(0);
        };
        const auto previous = set(0);
        const std::string saved = previous ? narrow(previous) : std::string("C");
        const auto result = set(name);
        std::string resolved = result ? narrow(result) : std::string("*");
        if (result) {
            const auto copy = duplicate(saved);
            set(copy);
            release(copy);
        }
        return resolved;
    }

    // ---------------------------------------------------- ios_base / basic_ios
    Va ios_of(Va stream) { return stream + rd<I32>(rd<Va>(stream)+4); }
    I32 state(Va ios) { return rd<I32>(ios+f_state); }
    I32 flags(Va ios) { return rd<I32>(ios+f_flags); }
    bool good(Va ios) { return state(ios) == 0; }
    bool failed(Va ios) { return (state(ios) & (failbit | badbit)) != 0; }
    void base_clear(Va ios, I32 value, bool reraise) {
        value &= statmask;
        wr<I32>(ios+f_state,value);
        const I32 hit = value & rd<I32>(ios+f_except);
        if (!hit) return;
        if (reraise) throw Rethrow{};
        throw Raise{"std::ios_base::failure",hit & badbit ? "text:badbit" : hit & failbit ? "text:failbit" : "text:eofbit",
                    true};
    }
    void clear(Va ios, I32 value, bool reraise = false) {
        base_clear(ios,value | (rd<Va>(ios+f_sb) ? goodbit : badbit),reraise);
    }
    void setstate(Va ios, I32 value, bool reraise = false) { clear(ios,state(ios) | value,reraise); }
    void callfns(Va ios, I32 event) {
        for (auto entry = rd<Va>(ios+f_calls); entry; entry = rd<Va>(entry)) {
            const std::array<Va,3> args{static_cast<Va>(event),ios,static_cast<Va>(rd<I32>(entry+8))};
            call_function(rd<Va>(entry+16),args);
        }
    }
    void base_init(Va ios) {
        wr<Va>(ios+f_ploc,0);
        wr<I64>(ios+f_stdstr,0);
        wr<I32>(ios+f_except,0);
        wr<I32>(ios+f_flags,fl_skipws | fl_dec);
        wr<I64>(ios+f_prec,6);
        wr<I64>(ios+f_width,0);
        wr<Va>(ios+f_arr,0);
        wr<Va>(ios+f_calls,0);
        base_clear(ios,goodbit,false);
        wr<Va>(ios+f_ploc,new_locale());
    }
    void addstd(Va ios) {
        std::lock_guard lock(r.extra_.mutex);
        auto& streams = r.extra_.standard_streams;
        I64 index = 1;
        while (index < 7 && streams[index] && streams[index] != ios) ++index;
        streams[index] = ios;
        ++r.extra_.standard_opens[index];
        wr<I64>(ios+f_stdstr,index);
    }
    void ios_init(Va ios, Va sb, bool standard) {
        base_init(ios);
        wr<Va>(ios+f_sb,sb);
        wr<Va>(ios+f_tie,0);
        wr<std::uint16_t>(ios+f_fill,' ');
        if (!sb) setstate(ios,badbit);
        if (standard) addstd(ios);
    }
    void base_dtor(Va ios) {
        const auto index = rd<I64>(ios+f_stdstr);
        if (index > 0 && index < 8) {
            std::lock_guard lock(r.extra_.mutex);
            if (0 < --r.extra_.standard_opens[index]) return;
        }
        callfns(ios,0);
        for (auto entry = rd<Va>(ios+f_calls); entry; ) {
            const auto next = rd<Va>(entry);
            release(entry);
            entry = next;
        }
        for (auto entry = rd<Va>(ios+f_arr); entry; ) {
            const auto next = rd<Va>(entry);
            release(entry);
            entry = next;
        }
        wr<Va>(ios+f_calls,0);
        wr<Va>(ios+f_arr,0);
        delete_locale(rd<Va>(ios+f_ploc));
        wr<Va>(ios+f_ploc,0);
    }
    Va complete_object(Va ios, I64 offset) { return ios - offset - rd<I32>(ios-4); }

    // ---------------------------------------------------- basic_streambuf
    Va cell(Va sb, Va offset) { return rd<Va>(sb+offset); }
    Va gptr(Va sb) { return rd<Va>(cell(sb,c_gnext)); }
    Va pptr(Va sb) { return rd<Va>(cell(sb,c_pnext)); }
    I64 gnavail(Va sb) { return gptr(sb) ? rd<I32>(cell(sb,c_gcount)) : 0; }
    I64 pnavail(Va sb) { return pptr(sb) ? rd<I32>(cell(sb,c_pcount)) : 0; }
    void gbump(Va sb, I64 n, unsigned size = 1) {
        wr<I32>(cell(sb,c_gcount),static_cast<I32>(rd<I32>(cell(sb,c_gcount)) - n));
        wr<Va>(cell(sb,c_gnext),gptr(sb) + n*size);
    }
    void pbump(Va sb, I64 n, unsigned size = 1) {
        wr<I32>(cell(sb,c_pcount),static_cast<I32>(rd<I32>(cell(sb,c_pcount)) - n));
        wr<Va>(cell(sb,c_pnext),pptr(sb) + n*size);
    }
    static I32 int_result(Va value, unsigned size) {
        return size == 1 ? static_cast<I32>(value) : static_cast<I32>(static_cast<std::uint16_t>(value));
    }
    I32 element(Va at, unsigned size) {
        return size == 1 ? rd<std::uint8_t>(at) : rd<std::uint16_t>(at);
    }
    // char_traits::eof() as the runtime returns it: -1, or WEOF for wchar_t.
    static I32 end_of(unsigned size) { return size == 1 ? eof : 0xffff; }
    void put_element(Va at, unsigned value, unsigned size) {
        if (size == 1) wr<std::uint8_t>(at,static_cast<std::uint8_t>(value));
        else wr<std::uint16_t>(at,static_cast<std::uint16_t>(value));
    }
    // Steps back over the character before gptr; with `expected`, only when
    // it matches. The buffer's pbackfail decides everything else.
    I32 sputbackc(Va sb, const I32* expected, unsigned size) {
        const auto next = gptr(sb);
        if (next && rd<Va>(cell(sb,c_gfirst)) < next) {
            const auto ch = element(next-size,size);
            if (!expected || *expected == ch) {
                gbump(sb,-1,size);
                return ch;
            }
        }
        const auto meta = static_cast<U32>(expected ? *expected : end_of(size));
        return int_result(vcall(sb,4,{size == 1 ? Va{meta} : Va{meta & 0xffff}}),size);
    }
    I64 in_avail(Va sb) {
        const auto count = gnavail(sb);
        return count > 0 ? count : static_cast<I64>(vcall(sb,5));
    }
    I32 sgetc(Va sb, unsigned size = 1) {
        if (gnavail(sb) > 0) return element(gptr(sb),size);
        return int_result(vcall(sb,6),size);
    }
    I32 sbumpc(Va sb, unsigned size = 1) {
        if (gnavail(sb) > 0) {
            const auto ch = element(gptr(sb),size);
            gbump(sb,1,size);
            return ch;
        }
        return int_result(vcall(sb,7),size);
    }
    I32 snextc(Va sb, unsigned size = 1) {
        if (gnavail(sb) > 1) {
            gbump(sb,1,size);
            return element(gptr(sb),size);
        }
        const I32 end = end_of(size);
        if (sbumpc(sb,size) == end) return end;
        return sgetc(sb,size);
    }
    I32 sputc(Va sb, unsigned ch, unsigned size = 1) {
        const unsigned value = size == 1 ? ch & 0xff : ch & 0xffff;
        if (pnavail(sb) > 0) {
            if (size == 1) wr<std::uint8_t>(pptr(sb),static_cast<std::uint8_t>(value));
            else wr<std::uint16_t>(pptr(sb),static_cast<std::uint16_t>(value));
            pbump(sb,1,size);
            return static_cast<I32>(value);
        }
        return int_result(vcall(sb,3,{value}),size);
    }
    I64 sputn(Va sb, Va text, I64 count) { return static_cast<I64>(vcall(sb,9,{text,static_cast<Va>(count)})); }
    I64 sgetn(Va sb, Va text, I64 count) { return static_cast<I64>(vcall(sb,8,{text,static_cast<Va>(count)})); }
    I32 pubsync(Va sb) { return static_cast<I32>(vcall(sb,13)); }
    void write_fpos(Va out, I64 offset) {
        wr<I64>(out,offset);
        wr<I64>(out+8,0);
        wr<I64>(out+16,0);
    }
    I64 fpos_offset(Va pos) { return rd<I64>(pos) + rd<I64>(pos+8); }
    void sb_init(Va sb) {
        wr<Va>(sb+c_gfirst,sb+0x08);
        wr<Va>(sb+c_pfirst,sb+0x10);
        wr<Va>(sb+c_gnext,sb+0x28);
        wr<Va>(sb+c_pnext,sb+0x30);
        wr<Va>(sb+c_gcount,sb+0x48);
        wr<Va>(sb+c_pcount,sb+0x4c);
        setp(sb,0,0,0);
        setg(sb,0,0,0);
    }
    void setg(Va sb, Va first, Va next, Va last, unsigned size = 1) {
        wr<Va>(cell(sb,c_gfirst),first);
        wr<Va>(cell(sb,c_gnext),next);
        wr<I32>(cell(sb,c_gcount),static_cast<I32>(static_cast<I64>(last - next) / I32(size)));
    }
    void setp(Va sb, Va first, Va next, Va last, unsigned size = 1) {
        wr<Va>(cell(sb,c_pfirst),first);
        wr<Va>(cell(sb,c_pnext),next);
        wr<I32>(cell(sb,c_pcount),static_cast<I32>(static_cast<I64>(last - next) / I32(size)));
    }
    static Name sb_type(unsigned size) {
        return size == 1 ? "std::basic_streambuf<char>" : "std::basic_streambuf<wchar_t>";
    }
    static Name ios_type(unsigned size) { return size == 1 ? "std::basic_ios<char>" : "std::basic_ios<wchar_t>"; }
    static Name os_type(unsigned size) { return size == 1 ? "std::basic_ostream<char>" : "std::basic_ostream<wchar_t>"; }
    static Name is_type(unsigned size) { return size == 1 ? "std::basic_istream<char>" : "std::basic_istream<wchar_t>"; }
    void sb_ctor(Va sb, unsigned size = 1) {
        wr<Va>(sb,vtable(sb_type(size)));
        wr<Va>(sb+f_plocale,new_locale());
        sb_init(sb);
    }
    void sb_dtor(Va sb, unsigned size = 1) {
        wr<Va>(sb,vtable(sb_type(size)));
        delete_locale(rd<Va>(sb+f_plocale));
        wr<Va>(sb+f_plocale,0);
    }

    // Writes host text through a stream buffer: straight into its put area
    // when it has room, otherwise through xsputn from a guest buffer (the
    // thread's scratch cells unless a nested call already uses them).
    // Formatted text is ASCII apart from the fill, which `pad` marks, so a
    // wide stream can widen it here.
    static constexpr char fill_mark = '\x01';
    bool put_wide_text(Va sb, const std::string& text, std::uint16_t fill) {
        for (const char ch : text) {
            const unsigned unit = ch == fill_mark ? fill : static_cast<unsigned char>(ch);
            if (sputc(sb,unit,2) == end_of(2)) return false;
        }
        return true;
    }
    bool put_text(Va sb, const std::string& text) {
        if (text.empty()) return true;
        if (pnavail(sb) >= static_cast<I64>(text.size())) {
            m.write(pptr(sb),text.data(),text.size());
            pbump(sb,static_cast<I64>(text.size()));
            return true;
        }
        constexpr Va scratch_flag = 5120, scratch = 5128, scratch_size = 8192 - scratch;
        Va buffer = 0, flag = 0;
        if (teb) {
            flag = r.crt_extra_cells(teb) + scratch_flag;
            if (!rd<Va>(flag)) {
                wr<Va>(flag,1);
                buffer = flag - scratch_flag + scratch;
            } else flag = 0;
        }
        const Va capacity = buffer ? scratch_size : std::min<Va>(text.size(),65536);
        if (!buffer) buffer = allocate(capacity);
        struct Release {
            MsvcpOps& o; Va flag, buffer;
            ~Release() { if (flag) o.wr<Va>(flag,0); else o.release(buffer); }
        } cleanup{*this,flag,buffer};
        for (std::size_t at = 0; at < text.size(); ) {
            const auto chunk = std::min<std::size_t>(capacity,text.size()-at);
            m.write(buffer,text.data()+at,chunk);
            if (sputn(sb,buffer,static_cast<I64>(chunk)) != static_cast<I64>(chunk)) return false;
            at += chunk;
        }
        return true;
    }

    // ---------------------------------------------------- sentries
    struct BufferLock {
        MsvcpOps& o; Va sb;
        BufferLock(MsvcpOps& ops, Va buffer) : o(ops), sb(buffer) { if (sb) o.vcall(sb,1); }
        ~BufferLock() noexcept(false) { if (sb && !std::uncaught_exceptions()) o.vcall(sb,2); }
    };
    struct OutputSentry {
        MsvcpOps& o; Va os, ios;
        BufferLock lock;
        bool ok;
        OutputSentry(MsvcpOps& ops, Va stream)
            : o(ops), os(stream), ios(ops.ios_of(stream)), lock(ops,ops.rd<Va>(ios+f_sb)) {
            const auto tie = o.rd<Va>(ios+f_tie);
            if (o.good(ios) && tie && tie != os) o.flush(tie);
            ok = o.good(ios);
        }
        ~OutputSentry() noexcept(false) { if (!std::uncaught_exceptions()) o.osfx(os); }
    };
    void flush(Va os) {
        const auto ios = ios_of(os);
        const auto sb = rd<Va>(ios+f_sb);
        if (!sb) return;
        I32 st = goodbit;
        {
            OutputSentry sentry(*this,os);
            if (sentry.ok && pubsync(sb) == -1) st |= badbit;
        }
        setstate(ios,st);
    }
    void osfx(Va os) {
        const auto ios = ios_of(os);
        if (!good(ios) || !(flags(ios) & fl_unitbuf)) return;
        const auto sb = rd<Va>(ios+f_sb);
        // Failures here are swallowed, as the sentry destructor must not throw.
        if (sb && pubsync(sb) == -1) wr<I32>(ios+f_state,state(ios) | badbit);
    }
    bool ipfx(Va is, bool noskip, unsigned size) {
        const auto ios = ios_of(is);
        if (good(ios)) {
            if (const auto tie = rd<Va>(ios+f_tie)) flush(tie);
            if (!noskip && (flags(ios) & fl_skipws)) {
                const auto sb = rd<Va>(ios+f_sb);
                I32 st = goodbit;
                for (I32 ch = sgetc(sb,size); ; ch = snextc(sb,size)) {
                    if (ch == end_of(size)) { st |= eofbit; break; }
                    const auto unit = static_cast<unsigned>(ch);
                    if (!((size == 1 ? classic_mask(unit) : wide_mask(unit)) & m_space)) break;
                }
                setstate(ios,st);
            }
            if (good(ios)) return true;
        }
        setstate(ios,failbit);
        return false;
    }
    struct InputSentry {
        MsvcpOps& o; Va ios;
        BufferLock lock;
        bool ok;
        InputSentry(MsvcpOps& ops, Va is, bool noskip, unsigned size)
            : o(ops), ios(ops.ios_of(is)), lock(ops,ops.rd<Va>(ios+f_sb)) { ok = o.ipfx(is,noskip,size); }
    };

    // ---------------------------------------------------- formatting
    bool wide_text{};
    std::string pad(Va ios, std::string text, bool numeric) {
        const auto width = rd<I64>(ios+f_width);
        wr<I64>(ios+f_width,0);
        if (width <= 0 || static_cast<std::size_t>(width) <= text.size()) return text;
        const auto count = static_cast<std::size_t>(width) - text.size();
        const char fill = wide_text ? fill_mark : rd<char>(ios+f_fill);
        const auto adjust = flags(ios) & fl_adjust;
        if (adjust == fl_left) return text + std::string(count,fill);
        if (adjust == fl_internal && numeric) {
            std::size_t prefix = 0;
            if (!text.empty() && (text[0] == '+' || text[0] == '-')) prefix = 1;
            else if (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) prefix = 2;
            return text.substr(0,prefix) + std::string(count,fill) + text.substr(prefix);
        }
        return std::string(count,fill) + text;
    }
    std::string format_integer(Va ios, U64 bits, bool is_signed, unsigned width) {
        const auto f = flags(ios);
        const auto base = f & fl_base;
        const U64 mask = width == 64 ? ~U64{} : (U64{1} << width) - 1;
        std::string text;
        if (base == fl_oct || base == fl_hex || !is_signed) {
            const U64 value = bits & mask;
            const unsigned radix = base == fl_oct ? 8 : base == fl_hex ? 16 : 10;
            text = digits(value,radix,(f & fl_uppercase) != 0);
            if ((f & fl_showbase) && value) {
                if (radix == 8) text.insert(0,"0");
                else if (radix == 16) text.insert(0,f & fl_uppercase ? "0X" : "0x");
            }
        } else {
            const auto shift = 64 - width;
            const auto value = static_cast<I64>(bits << shift) >> shift;
            const U64 magnitude = value < 0 ? U64{0} - static_cast<U64>(value) : static_cast<U64>(value);
            text = digits(magnitude,10,false);
            if (value < 0) text.insert(0,"-");
            else if (f & fl_showpos) text.insert(0,"+");
        }
        return pad(ios,std::move(text),true);
    }
    std::string format_double(Va ios, double value) {
        const auto f = flags(ios);
        const auto field = f & fl_float;
        const bool upper = (f & fl_uppercase) != 0;
        std::string text;
        if (!std::isfinite(value)) {
            const auto bits = std::bit_cast<U64>(value);
            text = std::isinf(value) ? "inf" : bits == 0xfff8000000000000ull ? "nan(ind)" :
                   (bits & (U64{1} << 51)) ? "nan" : "nan(snan)";
            if (upper) for (auto& ch : text) ch = static_cast<char>(ascii_upper(static_cast<unsigned char>(ch)));
            if (bits >> 63) text.insert(0,"-");
        } else {
            auto precision = rd<I64>(ios+f_prec);
            if (precision <= 0 && !(f & fl_fixed)) precision = 6;
            const int p = static_cast<int>(std::min<I64>(precision,4096));
            const bool alt = (f & fl_showpoint) != 0;
            auto print = [&](auto format, int digits_after) {
                const int n = std::snprintf(nullptr,0,format,digits_after,value);
                std::string out(static_cast<std::size_t>(std::max(n,0))+1,'\0');
                std::snprintf(out.data(),out.size(),format,digits_after,value);
                out.resize(static_cast<std::size_t>(std::max(n,0)));
                return out;
            };
            if (field == fl_fixed) text = alt ? print("%#.*f",p) : print("%.*f",p);
            else if (field == fl_scientific)
                text = upper ? (alt ? print("%#.*E",p) : print("%.*E",p)) : (alt ? print("%#.*e",p) : print("%.*e",p));
            else if (field == (fl_fixed | fl_scientific))
                text = upper ? (alt ? print("%#.*A",13) : print("%.*A",13)) : (alt ? print("%#.*a",13) : print("%.*a",13));
            else text = upper ? (alt ? print("%#.*G",p) : print("%.*G",p)) : (alt ? print("%#.*g",p) : print("%.*g",p));
        }
        if ((f & fl_showpos) && !text.empty() && text[0] != '-') text.insert(0,"+");
        return pad(ios,std::move(text),true);
    }
    template<class Make> Va insert(Va os, unsigned size, Make make) {
        const auto ios = ios_of(os);
        I32 st = goodbit;
        {
            OutputSentry sentry(*this,os);
            if (sentry.ok) {
                const auto fill = rd<std::uint16_t>(ios+f_fill);
                const auto sb = rd<Va>(ios+f_sb);
                wide_text = size == 2;
                const std::string text = make(ios);
                if (!(size == 2 ? put_wide_text(sb,text,fill) : put_text(sb,text))) st |= badbit;
            }
        }
        setstate(ios,st);
        return os;
    }

    // ---------------------------------------------------- parsing
    // Stage 2 of num_get for integers: optional sign, base prefix and digits.
    struct Field { bool negative{}, valid{}, overflow{}; U64 magnitude{}; };
    Field scan_integer(I32 f, Va sb, unsigned size, I32& st) {
        unsigned base = f == fl_oct ? 8 : f == fl_hex ? 16 : f == 0 ? 0 : 10;
        Field field;
        I32 ch = sgetc(sb,size);
        auto next = [&] { ch = snextc(sb,size); };
        if (ch == '+' || ch == '-') { field.negative = ch == '-'; next(); }
        if ((base == 0 || base == 16) && ch == '0') {
            field.valid = true;
            next();
            if (ch == 'x' || ch == 'X') { base = 16; next(); }
            else if (base == 0) base = 8;
        }
        if (base == 0) base = 10;
        for (;;) {
            unsigned value;
            if (ch >= '0' && ch <= '9') value = static_cast<unsigned>(ch - '0');
            else if (ch >= 'a' && ch <= 'f') value = static_cast<unsigned>(ch - 'a' + 10);
            else if (ch >= 'A' && ch <= 'F') value = static_cast<unsigned>(ch - 'A' + 10);
            else break;
            if (value >= base) break;
            field.valid = true;
            if (field.magnitude > (~U64{} - value) / base) field.overflow = true;
            else field.magnitude = field.magnitude * base + value;
            next();
        }
        if (ch == end_of(size)) st |= eofbit;
        if (!field.valid) st |= failbit;
        return field;
    }
    // Converts a field to a signed or unsigned integer of the given width,
    // saturating with failbit on overflow as C++11 num_get requires.
    U64 integer_value(const Field& field, bool is_signed, unsigned width, I32& st) {
        if (!field.valid) return 0;
        if (is_signed) {
            const U64 limit = U64{1} << (width - 1);
            if (field.overflow || field.magnitude > (field.negative ? limit : limit - 1)) {
                st |= failbit;
                return field.negative ? static_cast<U64>(-static_cast<I64>(limit-1)-1) : limit - 1;
            }
            return field.negative ? U64{0} - field.magnitude : field.magnitude;
        }
        const U64 max = width == 64 ? ~U64{} : (U64{1} << width) - 1;
        if (field.overflow || field.magnitude > max) { st |= failbit; return max; }
        return (field.negative ? U64{0} - field.magnitude : field.magnitude) & max;
    }
    template<class T> Va extract_integer(Va is, Va out, bool is_signed, unsigned size, I32 base = -1) {
        const auto ios = ios_of(is);
        I32 st = goodbit;
        {
            InputSentry sentry(*this,is,false,size);
            if (sentry.ok) {
                const auto field = scan_integer(base < 0 ? flags(ios) & fl_base : base,rd<Va>(ios+f_sb),size,st);
                wr<T>(out,static_cast<T>(integer_value(field,is_signed,8*sizeof(T),st)));
            }
        }
        setstate(ios,st);
        return is;
    }
    // A bool is 0 or 1, or with boolalpha the longest match of "true" or "false".
    Va extract_bool(Va is, Va out, unsigned size) {
        const auto ios = ios_of(is);
        I32 st = goodbit;
        {
            InputSentry sentry(*this,is,false,size);
            if (sentry.ok) {
                const auto sb = rd<Va>(ios+f_sb);
                bool value = false;
                if (flags(ios) & fl_boolalpha) {
                    I32 ch = sgetc(sb,size);
                    const Name word = ch == 't' ? "true" : "false";
                    std::size_t matched = 0;
                    while (matched < word.size() && ch == word[matched]) {
                        ch = ++matched < word.size() ? snextc(sb,size) : (sbumpc(sb,size),0);
                    }
                    if (matched == word.size()) value = word == "true";
                    else {
                        st |= failbit;
                        if (ch == end_of(size)) st |= eofbit;
                    }
                } else {
                    const auto field = scan_integer(flags(ios) & fl_base,sb,size,st);
                    value = field.valid && (field.magnitude != 0 || field.overflow);
                    if (field.valid && (field.negative || field.overflow || field.magnitude > 1)) st |= failbit;
                }
                wr<std::uint8_t>(out,value);
            }
        }
        setstate(ios,st);
        return is;
    }
    Va extract_real(Va is, Va out, bool single, unsigned size) {
        const auto ios = ios_of(is);
        I32 st = goodbit;
        {
            InputSentry sentry(*this,is,false,size);
            if (sentry.ok) {
                const auto sb = rd<Va>(ios+f_sb);
                std::string text;
                bool digits_seen = false, valid = true;
                I32 ch = sgetc(sb,size);
                auto take = [&] { text.push_back(static_cast<char>(ch)); ch = snextc(sb,size); };
                if (ch == '+' || ch == '-') take();
                while (ch >= '0' && ch <= '9') { digits_seen = true; take(); }
                if (ch == '.') {
                    take();
                    while (ch >= '0' && ch <= '9') { digits_seen = true; take(); }
                }
                if (digits_seen && (ch == 'e' || ch == 'E')) {
                    take();
                    if (ch == '+' || ch == '-') take();
                    bool exponent = false;
                    while (ch >= '0' && ch <= '9') { exponent = true; take(); }
                    valid = exponent;
                }
                if (ch == end_of(size)) st |= eofbit;
                double value = 0;
                if (!digits_seen || !valid) st |= failbit;
                else {
                    errno = 0;
                    value = single ? std::strtof(text.c_str(),nullptr) : std::strtod(text.c_str(),nullptr);
                    if (errno == ERANGE && std::isinf(value)) {
                        st |= failbit;
                        const auto limit = single ? double(std::numeric_limits<float>::max())
                                                  : std::numeric_limits<double>::max();
                        value = std::copysign(limit,value);
                    }
                }
                if (single) wr<float>(out,static_cast<float>(value));
                else wr<double>(out,value);
            }
        }
        setstate(ios,st);
        return is;
    }

    // ---------------------------------------------------- streams
    void ios_ctor(Va ios, unsigned size = 1) { wr<Va>(ios,vtable(ios_type(size))); }
    Va ostream_ctor(Va os, Va sb, bool standard, bool most_derived, unsigned size = 1) {
        if (most_derived) {
            wr<Va>(os,block()+vb_ostream);
            ios_ctor(os+16,size);
        }
        const auto ios = ios_of(os);
        wr<Va>(ios,vtable(os_type(size)));
        wr<I32>(ios-4,static_cast<I32>(ios - os) - 16);
        ios_init(ios,sb,standard);
        return os;
    }
    Va istream_ctor(Va is, Va sb, bool standard, bool most_derived, unsigned size = 1) {
        if (most_derived) {
            wr<Va>(is,block()+vb_istream);
            ios_ctor(is+24,size);
        }
        wr<I64>(is+8,0);
        const auto ios = ios_of(is);
        wr<Va>(ios,vtable(is_type(size)));
        wr<I32>(ios-4,static_cast<I32>(ios - is) - 24);
        ios_init(ios,sb,standard);
        return is;
    }
    Va iostream_ctor(Va s, Va sb, bool most_derived) {
        if (most_derived) {
            wr<Va>(s,block()+vb_iostream_is);
            wr<Va>(s+16,block()+vb_iostream_os);
            ios_ctor(s+32);
        }
        wr<I64>(s+8,0);
        const auto ios = ios_of(s);
        ios_init(ios,sb,false);
        wr<Va>(ios,vtable("std::basic_iostream<char>"));
        wr<I32>(ios-4,static_cast<I32>(ios - s) - 32);
        return s;
    }
    Va stream_vdtor(Va ios, I64 offset, Va flags_value, unsigned size) {
        const auto object = complete_object(ios,offset);
        wr<Va>(ios,vtable(ios_type(size)));
        base_dtor(ios);
        if (flags_value & 1) release(object);
        return object;
    }
    // The "vbase destructor": the stream, then its virtual base.
    void vbase_dtor(Va stream, unsigned size) {
        const auto ios = ios_of(stream);
        wr<Va>(ios,vtable(ios_type(size)));
        base_dtor(ios);
    }
    template<class T> void swap_field(Va a, Va b) {
        const auto x = rd<T>(a), y = rd<T>(b);
        wr<T>(a,y);
        wr<T>(b,x);
    }
    void base_swap(Va a, Va b) {
        if (a == b) return;
        for (const Va field : {f_state,f_except,f_flags}) swap_field<U32>(a+field,b+field);
        for (const Va field : {f_prec,f_width,f_arr,f_calls,f_ploc}) swap_field<Va>(a+field,b+field);
    }
    void ios_swap(Va a, Va b) {
        if (a == b) return;
        base_swap(a,b);
        swap_field<Va>(a+f_tie,b+f_tie);
        swap_field<std::uint16_t>(a+f_fill,b+f_fill);
    }
    // iword/pword storage: {next, int index, long value, void* pointer}.
    Va array_cell(Va ios, I32 index) {
        for (auto entry = rd<Va>(ios+f_arr); entry; entry = rd<Va>(entry))
            if (rd<I32>(entry+8) == index) return entry;
        const auto entry = allocate(24);
        wr<Va>(entry,rd<Va>(ios+f_arr));
        wr<I32>(entry+8,index);
        wr<I32>(entry+12,0);
        wr<Va>(entry+16,0);
        wr<Va>(ios+f_arr,entry);
        return entry;
    }
    void free_list(Va ios, Va field) {
        for (auto entry = rd<Va>(ios+field); entry; ) {
            const auto next = rd<Va>(entry);
            release(entry);
            entry = next;
        }
        wr<Va>(ios+field,0);
    }
    // Copies a list of 24-byte nodes in order.
    void copy_list(Va to, Va from, Va field) {
        Va link = to+field;
        for (auto entry = rd<Va>(from+field); entry; entry = rd<Va>(entry)) {
            const auto copy = allocate(24);
            copy_guest(copy,entry,24);
            wr<Va>(copy,0);
            wr<Va>(link,copy);
            link = copy;
        }
    }
    void base_copyfmt(Va to, Va from) {
        if (to == from) return;
        callfns(to,0); // erase_event
        free_list(to,f_arr);
        free_list(to,f_calls);
        const auto ploc = rd<Va>(to+f_ploc), fresh = rd<Va>(rd<Va>(from+f_ploc)+8), old = rd<Va>(ploc+8);
        incref(fresh);
        wr<Va>(ploc+8,fresh);
        release_locimp(old);
        wr<I32>(to+f_flags,flags(from));
        wr<Va>(to+f_prec,rd<Va>(from+f_prec));
        wr<Va>(to+f_width,rd<Va>(from+f_width));
        copy_list(to,from,f_arr);
        copy_list(to,from,f_calls);
        callfns(to,2); // copyfmt_event
        set_exceptions(to,rd<I32>(from+f_except));
    }
    void set_exceptions(Va ios, I32 mask) {
        wr<I32>(ios+f_except,mask & statmask);
        base_clear(ios,state(ios),false);
    }
    // Copies characters between two buffers until the source ends or the
    // destination refuses one.
    bool pump(Va from, Va to, unsigned size) {
        bool copied = false;
        for (I32 ch = sgetc(from,size); ch != end_of(size); ch = snextc(from,size)) {
            if (sputc(to,static_cast<unsigned>(ch),size) == end_of(size)) break;
            copied = true;
        }
        return copied;
    }
    // y * e^x * 2^shift without overflow in the intermediate exponential.
    // The result is the classification of the new value.
    static I32 scaled_exp(double& x, double y, I32 shift) {
        if (std::isnan(x) || std::isnan(y)) { x = std::numeric_limits<double>::quiet_NaN(); return 2; }
        if (y == 0 || x == -std::numeric_limits<double>::infinity()) { x = std::copysign(0.0,y); return 0; }
        if (std::isinf(x)) { x = std::copysign(x,y); return 1; }
        constexpr double ln2_high = 0x1.62e42fefa39efp-1, ln2_low = 0x1.abc9e3b39803fp-56;
        const double count = std::rint(std::clamp(x,-1e6,1e6)/ln2_high);
        const double reduced = std::abs(x) >= 1e6 ? 0.0 : std::fma(-count,ln2_low,std::fma(-count,ln2_high,x));
        x = std::scalbn(std::exp(reduced)*y,static_cast<int>(count)+shift);
        switch (std::fpclassify(x)) {
        case FP_ZERO: return 0;
        case FP_SUBNORMAL: return -2;
        case FP_INFINITE: return 1;
        case FP_NAN: return 2;
        default: return -1;
        }
    }
    void iterator_put(Va iterator, unsigned ch) {
        const auto sb = rd<Va>(iterator+8);
        if (!sb || sputc(sb,ch) == eof) wr<std::uint8_t>(iterator,1);
    }
    Va standard_object(Va offset) {
        const auto base = block();
        std::call_once(r.extra_.msvcp_streams_once,[&] {
            const auto iob = r.crt_data("_iob");
            const Va files[4]{iob,iob+48,iob+96,iob+96};
            for (unsigned i = 0; i < 4; ++i) {
                const auto fb = base + filebuf_offset + 0x80*i;
                sb_ctor(fb);
                wr<Va>(fb,vtable("std::basic_filebuf<char>"));
                wr<Va>(fb+f_file,files[i]);
            }
            const auto cout = base + cout_offset, cin = base + cin_offset, cerr = base + cerr_offset,
                       clog = base + clog_offset;
            ostream_ctor(cout,base+filebuf_offset+0x80,true,true);
            istream_ctor(cin,base+filebuf_offset,true,true);
            ostream_ctor(cerr,base+filebuf_offset+0x100,true,true);
            ostream_ctor(clog,base+filebuf_offset+0x180,true,true);
            wr<Va>(ios_of(cin)+f_tie,cout);
            wr<Va>(ios_of(cerr)+f_tie,cout);
            wr<I32>(ios_of(cerr)+f_flags,flags(ios_of(cerr)) | fl_unitbuf);
        });
        return base + offset;
    }

    // ---------------------------------------------------- codecvt helpers
    // Arguments: (this, state, from, from_end, from_next&, to, to_end, to_next&).
    template<class Convert> Va convert(std::span<const Va> a, unsigned in_size, unsigned out_size, Convert step) {
        const Va from = a[2], from_end = a[3], to = a[5], to_end = a[6];
        const Va in_count = from_end > from ? (from_end - from) / in_size : 0;
        const Va out_count = to_end > to ? (to_end - to) / out_size : 0;
        std::vector<std::uint8_t> input(in_count*in_size), output(out_count*out_size);
        if (!input.empty()) m.read(from,input.data(),input.size());
        std::size_t consumed = 0, produced = 0;
        int result = r_ok;
        while (consumed < in_count) {
            const auto status = step(input.data(),in_count,consumed,output.data(),out_count,produced);
            if (status != r_ok) { result = status; break; }
        }
        if (produced) m.write(to,output.data(),produced*out_size);
        wr<Va>(a[4],from + consumed*in_size);
        wr<Va>(a[7],to + produced*out_size);
        return static_cast<Va>(result);
    }
    static std::uint16_t unit16(const std::uint8_t* p, std::size_t i) {
        std::uint16_t v;
        std::memcpy(&v,p+2*i,2);
        return v;
    }
    static void put16(std::uint8_t* p, std::size_t i, std::uint16_t v) { std::memcpy(p+2*i,&v,2); }
    Va utf8_to_utf16(std::span<const Va> a) {
        return convert(a,1,2,[](const std::uint8_t* in, std::size_t n, std::size_t& i, std::uint8_t* out,
                                std::size_t capacity, std::size_t& o) {
            const auto d = decode_utf8(in+i,n-i);
            if (d.status != r_ok) return d.status;
            const std::size_t need = d.value > 0xffff ? 2 : 1;
            if (capacity - o < need) return r_partial;
            if (need == 1) put16(out,o++,static_cast<std::uint16_t>(d.value));
            else {
                const auto v = d.value - 0x10000;
                put16(out,o++,static_cast<std::uint16_t>(0xd800 | (v >> 10)));
                put16(out,o++,static_cast<std::uint16_t>(0xdc00 | (v & 0x3ff)));
            }
            i += d.length;
            return r_ok;
        });
    }
    Va utf16_to_utf8(std::span<const Va> a) {
        return convert(a,2,1,[](const std::uint8_t* in, std::size_t n, std::size_t& i, std::uint8_t* out,
                                std::size_t capacity, std::size_t& o) {
            char32_t value = unit16(in,i);
            std::size_t used = 1;
            if (value >= 0xd800 && value <= 0xdbff) {
                if (i + 1 >= n) return r_partial;
                const auto low = unit16(in,i+1);
                if (low < 0xdc00 || low > 0xdfff) return r_error;
                value = 0x10000 + ((value - 0xd800) << 10) + (low - 0xdc00);
                used = 2;
            } else if (value >= 0xdc00 && value <= 0xdfff) return r_error;
            std::uint8_t bytes[4];
            const auto length = encode_utf8(value,bytes);
            if (capacity - o < length) return r_partial;
            std::memcpy(out+o,bytes,length);
            o += length;
            i += used;
            return r_ok;
        });
    }
    Va utf8_to_utf32(std::span<const Va> a) {
        return convert(a,1,4,[](const std::uint8_t* in, std::size_t n, std::size_t& i, std::uint8_t* out,
                                std::size_t capacity, std::size_t& o) {
            const auto d = decode_utf8(in+i,n-i);
            if (d.status != r_ok) return d.status;
            if (o >= capacity) return r_partial;
            const U32 value = d.value;
            std::memcpy(out+4*o++,&value,4);
            i += d.length;
            return r_ok;
        });
    }
    Va utf32_to_utf8(std::span<const Va> a) {
        return convert(a,4,1,[](const std::uint8_t* in, std::size_t, std::size_t& i, std::uint8_t* out,
                                std::size_t capacity, std::size_t& o) {
            U32 value;
            std::memcpy(&value,in+4*i,4);
            if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) return r_error;
            std::uint8_t bytes[4];
            const auto length = encode_utf8(value,bytes);
            if (capacity - o < length) return r_partial;
            std::memcpy(out+o,bytes,length);
            o += length;
            ++i;
            return r_ok;
        });
    }
    // Arguments: (this, state, first, last, count): bytes forming at most
    // `count` internal characters.
    Va utf8_length(std::span<const Va> a, bool sixteen) {
        const Va first = a[2], last = a[3];
        const auto budget = a[4];
        std::vector<std::uint8_t> input(last > first ? last - first : 0);
        if (!input.empty()) m.read(first,input.data(),input.size());
        std::size_t at = 0;
        Va used = 0;
        while (at < input.size()) {
            const auto d = decode_utf8(input.data()+at,input.size()-at);
            if (d.status != r_ok) break;
            const Va units = sixteen && d.value > 0xffff ? 2 : 1;
            if (used + units > budget) break;
            used += units;
            at += d.length;
        }
        return at;
    }

    // ---------------------------------------------------- dispatcher
    Va invoke(K key, std::span<const Va> a, bool wide);
};

Va MsvcpOps::invoke(K key, std::span<const Va> args, bool wide) {
    auto A = [&](unsigned i) -> Va { return i < args.size() ? args[i] : 0; };
    auto I = [&](unsigned i) { return static_cast<I32>(A(i)); };
    auto B = [&](unsigned i) { return static_cast<std::uint8_t>(A(i)) != 0; };
    const Va self = A(0);
    const unsigned n = wide ? 2 : 1; // character size of a stream member
    const I32 end = end_of(n);
    switch (key) {
    // ------------------------------------------------ streambuf defaults
    case K::SbSdtor:
        sb_dtor(self,n);
        if (A(1) & 1) release(self);
        return self;
    case K::SbLock: case K::SbUnlock: case K::SbImbue: case K::CcLog: case K::InitLocksCtor:
    case K::InitLocksDtor: case K::CcUnhandled:
        return self;
    case K::SbOverflow: case K::SbPbackfail: case K::SbUnderflow:
        return static_cast<Va>(static_cast<U32>(end));
    case K::SbShowmanyc: case K::SbSync:
        return 0;
    case K::SbUflow: {
        if (int_result(vcall(self,6),n) == end || gnavail(self) <= 0) return static_cast<U32>(end);
        const auto ch = element(gptr(self),n);
        gbump(self,1,n);
        return static_cast<Va>(ch);
    }
    case K::SbXsgetn: {
        Va to = A(1);
        auto count = static_cast<I64>(A(2));
        I64 copied = 0;
        while (count > 0) {
            if (const auto available = gnavail(self); available > 0) {
                const auto size = std::min(available,count);
                copy_guest(to,gptr(self),static_cast<Va>(size)*n);
                to += static_cast<Va>(size)*n; copied += size; count -= size;
                gbump(self,size,n);
            } else {
                const auto meta = int_result(vcall(self,7),n);
                if (meta == end) break;
                put_element(to,static_cast<unsigned>(meta),n);
                to += n;
                ++copied; --count;
            }
        }
        return static_cast<Va>(copied);
    }
    case K::SbXsputn: {
        Va from = A(1);
        auto count = static_cast<I64>(A(2));
        I64 copied = 0;
        while (count > 0) {
            if (const auto available = pnavail(self); available > 0) {
                const auto size = std::min(available,count);
                copy_guest(pptr(self),from,static_cast<Va>(size)*n);
                from += static_cast<Va>(size)*n; copied += size; count -= size;
                pbump(self,size,n);
            } else if (int_result(vcall(self,3,{static_cast<Va>(element(from,n))}),n) == end) break;
            else { from += n; ++copied; --count; }
        }
        return static_cast<Va>(copied);
    }
    case K::SbSeekoff: case K::SbSeekpos:
        write_fpos(A(1),-1);
        return A(1);
    case K::SbSetbuf:
        return self;

    // ------------------------------------------------ stdio buffer
    case K::FileOverflow: {
        if (I(1) == eof) return 0;
        const auto result = stdio("fputc",{A(1) & 0xff,rd<Va>(self+f_file)});
        return static_cast<I32>(result) == eof ? static_cast<U32>(eof) : (A(1) & 0xff);
    }
    case K::FilePbackfail: {
        if (I(1) == eof) return static_cast<U32>(eof);
        const auto result = stdio("ungetc",{A(1) & 0xff,rd<Va>(self+f_file)});
        return static_cast<I32>(result) == eof ? static_cast<U32>(eof) : (A(1) & 0xff);
    }
    case K::FileUnderflow: {
        const auto file = rd<Va>(self+f_file);
        const auto ch = static_cast<I32>(stdio("fgetc",{file}));
        if (ch == eof) return static_cast<U32>(eof);
        stdio("ungetc",{static_cast<Va>(ch),file});
        return static_cast<Va>(ch);
    }
    case K::FileUflow:
        return static_cast<U32>(static_cast<I32>(stdio("fgetc",{rd<Va>(self+f_file)})));
    case K::FileXsgetn:
        if (static_cast<I64>(A(2)) <= 0) return 0;
        return stdio("fread",{A(1),1,A(2),rd<Va>(self+f_file)});
    case K::FileXsputn:
        if (static_cast<I64>(A(2)) <= 0) return 0;
        return stdio("fwrite",{A(1),1,A(2),rd<Va>(self+f_file)});
    case K::FileSeekoff: case K::FileSeekpos: {
        const auto file = rd<Va>(self+f_file);
        const bool absolute = key == K::FileSeekpos;
        const Va offset = absolute ? static_cast<Va>(fpos_offset(A(2))) : A(2);
        const Va origin = absolute ? 0 : static_cast<Va>(I(3));
        if (static_cast<I32>(stdio("_fseeki64",{file,offset,origin})) != 0) write_fpos(A(1),-1);
        else write_fpos(A(1),static_cast<I64>(stdio("_ftelli64",{file})));
        return A(1);
    }
    case K::FileSync:
        return static_cast<I32>(stdio("fflush",{rd<Va>(self+f_file)})) == 0 ? 0 : static_cast<U32>(eof);

    // ------------------------------------------------ streambuf members
    case K::SbCtor:
        sb_ctor(self,n);
        return self;
    case K::SbCopy: {
        const auto right = A(1);
        wr<Va>(self,vtable(sb_type(n)));
        const auto locale = allocate(16);
        copy_locale(locale,rd<Va>(rd<Va>(right+f_plocale)+8));
        wr<Va>(self+f_plocale,locale);
        sb_init(self);
        const auto pcount = rd<I32>(cell(right,c_pcount)), gcount = rd<I32>(cell(right,c_gcount));
        setp(self,rd<Va>(cell(right,c_pfirst)),pptr(right),pptr(right)+I64(pcount)*n,n);
        setg(self,rd<Va>(cell(right,c_gfirst)),gptr(right),gptr(right)+I64(gcount)*n,n);
        return self;
    }
    case K::SbDtor:
        sb_dtor(self,n);
        return 0;
    case K::SbSputn:
        return vcall(self,9,{A(1),A(2)});
    case K::SbSputc:
        return static_cast<U32>(sputc(self,static_cast<unsigned>(A(1)),n));
    case K::SbSgetn:
        return vcall(self,8,{A(1),A(2)});
    case K::SbSungetc:
        return static_cast<U32>(sputbackc(self,nullptr,n));
    case K::SbSputbackc: {
        const I32 ch = n == 1 ? I(1) & 0xff : I(1) & 0xffff;
        return static_cast<U32>(sputbackc(self,&ch,n));
    }
    case K::SbPubsync:
        return static_cast<U32>(pubsync(self));
    case K::SbInAvail:
        return static_cast<Va>(in_avail(self));
    case K::SbPubimbue: {
        // The old locale's reference moves to the returned object.
        vcall(self,14,{A(2)});
        const auto plocale = rd<Va>(self+f_plocale), fresh = rd<Va>(A(2)+8);
        wr<Va>(A(1),0);
        wr<Va>(A(1)+8,rd<Va>(plocale+8));
        incref(fresh);
        wr<Va>(plocale+8,fresh);
        return A(1);
    }
    case K::SbSwap: {
        const auto right = A(1);
        if (right == self) return 0;
        struct Area { Va first, next; I32 count; };
        auto area = [&](Va sb, Va first, Va next, Va count) {
            return Area{rd<Va>(cell(sb,first)),rd<Va>(cell(sb,next)),rd<I32>(cell(sb,count))};
        };
        const auto get = area(self,c_gfirst,c_gnext,c_gcount), put = area(self,c_pfirst,c_pnext,c_pcount);
        const auto other_get = area(right,c_gfirst,c_gnext,c_gcount), other_put = area(right,c_pfirst,c_pnext,c_pcount);
        auto store = [&](Va sb, const Area& g, const Area& p) {
            setg(sb,g.first,g.next,g.next + I64(g.count)*n,n);
            setp(sb,p.first,p.next,p.next + I64(p.count)*n,n);
        };
        store(self,other_get,other_put);
        store(right,get,put);
        swap_field<Va>(self+f_plocale,right+f_plocale);
        return 0;
    }
    case K::SbPninc: {
        const auto at = pptr(self);
        pbump(self,1,n);
        return at;
    }
    case K::SbGninc: {
        const auto at = gptr(self);
        gbump(self,1,n);
        return at;
    }
    case K::SbGndec:
        gbump(self,-1,n);
        return gptr(self);
    case K::SbSetg:
        setg(self,A(1),A(2),A(3),n);
        return 0;
    case K::SbSetp2:
        setp(self,A(1),A(1),A(2),n);
        return 0;
    case K::SbSetp3:
        setp(self,A(1),A(2),A(3),n);
        return 0;
    case K::SbPptr: return pptr(self);
    case K::SbGptr: return gptr(self);
    case K::SbEback: return rd<Va>(cell(self,c_gfirst));
    case K::SbPbase: return rd<Va>(cell(self,c_pfirst));
    case K::SbEgptr: return gptr(self) + I64(rd<I32>(cell(self,c_gcount)))*n;
    case K::SbEpptr: return pptr(self) + I64(rd<I32>(cell(self,c_pcount)))*n;
    case K::SbGbump: gbump(self,I(1),n); return 0;
    case K::SbPbump: pbump(self,I(1),n); return 0;
    case K::SbGnavail: return static_cast<Va>(gnavail(self));
    case K::SbPnavail: return static_cast<Va>(pnavail(self));
    case K::SbGetloc:
        copy_locale(A(1),rd<Va>(rd<Va>(self+f_plocale)+8));
        return A(1);
    case K::SbInit0:
        sb_init(self);
        return 0;
    case K::SbInit6:
        wr<Va>(self+c_gfirst,A(1));
        wr<Va>(self+c_gnext,A(2));
        wr<Va>(self+c_gcount,A(3));
        wr<Va>(self+c_pfirst,A(4));
        wr<Va>(self+c_pnext,A(5));
        wr<Va>(self+c_pcount,A(6));
        return 0;
    case K::SbSgetc: return static_cast<U32>(sgetc(self,n));
    case K::SbSbumpc: return static_cast<U32>(sbumpc(self,n));
    case K::SbSnextc: return static_cast<U32>(snextc(self,n));

    // ------------------------------------------------ basic_ios / ios_base
    case K::IosSetstate:
        setstate(self,I(1),B(2));
        return 0;
    case K::IosClear:
        clear(self,I(1),B(2));
        return 0;
    case K::BaseClear:
        base_clear(self,I(1),B(2));
        return 0;
    case K::IosCtor:
        ios_ctor(self,n);
        return self;
    case K::IosDtor:
        wr<Va>(self,vtable(ios_type(n)));
        base_dtor(self);
        return 0;
    case K::IosSdtor: case K::BaseSdtor:
        base_dtor(self);
        if (A(1) & 1) release(self);
        return self;
    case K::IosRdbuf: return rd<Va>(self+f_sb);
    case K::IosTie: return rd<Va>(self+f_tie);
    case K::IosFill: return static_cast<U32>(element(self+f_fill,n));
    case K::IosSetFill: {
        const auto old = element(self+f_fill,n);
        put_element(self+f_fill,static_cast<unsigned>(A(1)),n);
        return static_cast<U32>(old);
    }
    case K::IosSetTie: {
        const auto old = rd<Va>(self+f_tie);
        wr<Va>(self+f_tie,A(1));
        return old;
    }
    case K::IosNarrow: return !wide || (A(1) & 0xffff) < 256 ? A(1) & 0xff : A(2) & 0xff;
    case K::IosCopyfmt:
        if (const auto right = A(1); right != self) {
            wr<Va>(self+f_tie,rd<Va>(right+f_tie));
            wr<std::uint16_t>(self+f_fill,rd<std::uint16_t>(right+f_fill));
            base_copyfmt(self,right);
        }
        return self;
    case K::IosSwap: ios_swap(self,A(1)); return 0;
    case K::IosWiden: return A(1) & 0xff;
    case K::IosSetRdbuf: {
        const auto old = rd<Va>(self+f_sb);
        wr<Va>(self+f_sb,A(1));
        clear(self,goodbit);
        return old;
    }
    case K::IosInit:
        ios_init(self,A(1),B(2));
        return 0;
    case K::IosImbue: case K::BaseImbue: case K::BaseGetloc: {
        const auto out = A(1);
        const auto ploc = rd<Va>(self+f_ploc);
        if (key == K::BaseGetloc) {
            copy_locale(out,rd<Va>(ploc+8));
            return out;
        }
        // The old locale's reference moves to the returned object.
        const auto fresh = rd<Va>(A(2)+8);
        wr<Va>(out,0);
        wr<Va>(out+8,rd<Va>(ploc+8));
        incref(fresh);
        wr<Va>(ploc+8,fresh);
        callfns(self,1);
        if (key == K::BaseImbue) return out;
        if (const auto sb = rd<Va>(self+f_sb)) {
            vcall(sb,14,{A(2)});
            const auto plocale = rd<Va>(sb+f_plocale);
            const auto previous = rd<Va>(plocale+8);
            incref(fresh);
            wr<Va>(plocale+8,fresh);
            release_locimp(previous);
        }
        return out;
    }
    case K::BaseWidth: return rd<Va>(self+f_width);
    case K::BaseSetWidth: {
        const auto old = rd<Va>(self+f_width);
        wr<Va>(self+f_width,A(1));
        return old;
    }
    case K::BasePrecision: return rd<Va>(self+f_prec);
    case K::BaseSetPrecision: {
        const auto old = rd<Va>(self+f_prec);
        wr<Va>(self+f_prec,A(1));
        return old;
    }
    case K::BaseSetFlags: {
        const auto old = flags(self);
        wr<I32>(self+f_flags,I(1) & 0xffff);
        return static_cast<U32>(old);
    }
    case K::BaseExceptions: return rd<U32>(self+f_except);
    case K::BaseSetExceptions: set_exceptions(self,I(1)); return 0;
    case K::BaseSetstate: base_clear(self,state(self) | I(1),B(2)); return 0;
    case K::BaseCopyfmt: base_copyfmt(self,A(1)); return self;
    case K::BaseSwap: base_swap(self,A(1)); return 0;
    case K::BaseIword: return array_cell(self,I(1)) + 12;
    case K::BasePword: return array_cell(self,I(1)) + 16;
    case K::BaseXalloc: {
        Lockit guard(*this,2);
        const auto counter = block() + xalloc_index;
        const auto index = rd<U32>(counter);
        wr<U32>(counter,index+1);
        return index;
    }
    case K::BaseRegister: {
        const auto entry = allocate(24);
        wr<Va>(entry,rd<Va>(self+f_calls));
        wr<Va>(entry+8,static_cast<U32>(A(2)));
        wr<Va>(entry+16,A(1));
        wr<Va>(self+f_calls,entry);
        return 0;
    }
    case K::BaseGood: return good(self);
    case K::BaseBool: return !failed(self);
    case K::BaseNot: case K::BaseFail: return failed(self);
    case K::BaseEof: return (state(self) & eofbit) != 0;
    case K::BaseBad: return (state(self) & badbit) != 0;
    case K::BaseRdstate: return static_cast<U32>(state(self));
    case K::BaseFlags: return static_cast<U32>(flags(self));
    case K::BaseSetf1: {
        const auto old = flags(self);
        wr<I32>(self+f_flags,old | I(1));
        return static_cast<U32>(old);
    }
    case K::BaseSetf2: {
        const auto old = flags(self);
        wr<I32>(self+f_flags,(old & ~I(2)) | (I(1) & I(2)));
        return static_cast<U32>(old);
    }
    case K::BaseUnsetf:
        wr<I32>(self+f_flags,flags(self) & ~I(1));
        return 0;
    case K::BaseInit:
        base_init(self);
        return 0;
    case K::BaseAddstd:
        addstd(self);
        return 0;
    case K::BaseCtor:
        wr<Va>(self,vtable("std::ios_base"));
        return self;
    case K::BaseDtor:
        wr<Va>(self,vtable("std::ios_base"));
        base_dtor(self);
        return 0;

    // ------------------------------------------------ basic_ostream
    case K::OsFlush:
        flush(self);
        return self;
    case K::OsOsfx:
        osfx(self);
        return 0;
    case K::OsDtor:
        wr<Va>(self,vtable(os_type(n)));
        return 0;
    case K::OsCtor:
        return ostream_ctor(self,A(1),B(2),I(3) != 0,n);
    case K::OsVdtor:
        return stream_vdtor(self,16,A(1),n);
    case K::OsPut: {
        const auto ios = ios_of(self);
        I32 st = goodbit;
        {
            OutputSentry sentry(*this,self);
            if (!sentry.ok) st |= badbit;
            else if (sputc(rd<Va>(ios+f_sb),static_cast<unsigned>(A(1)),n) == end) st |= badbit;
        }
        setstate(ios,st);
        return self;
    }
    case K::OsWrite: {
        const auto ios = ios_of(self);
        I32 st = goodbit;
        {
            OutputSentry sentry(*this,self);
            if (!sentry.ok) st |= badbit;
            else if (sputn(rd<Va>(ios+f_sb),A(1),static_cast<I64>(A(2))) != static_cast<I64>(A(2))) st |= badbit;
        }
        setstate(ios,st);
        return self;
    }
    case K::OsTellp: {
        const auto ios = ios_of(self);
        OutputSentry sentry(*this,self);
        if (failed(ios)) write_fpos(A(1),-1);
        else vcall(rd<Va>(ios+f_sb),10,{A(1),0,1,2});
        return A(1);
    }
    case K::OsSeekp: case K::OsSeekp2: {
        const auto ios = ios_of(self);
        bool fail = false;
        {
            OutputSentry sentry(*this,self);
            if (!failed(ios)) {
                const auto result = allocate(24);
                if (key == K::OsSeekp) vcall(rd<Va>(ios+f_sb),11,{result,A(1),2});
                else vcall(rd<Va>(ios+f_sb),10,{result,A(1),static_cast<Va>(I(2)),2});
                fail = fpos_offset(result) == -1;
                release(result);
            }
        }
        if (fail) setstate(ios,failbit);
        return self;
    }
    case K::OsOpfx: {
        const auto ios = ios_of(self);
        const auto tie = rd<Va>(ios+f_tie);
        if (good(ios) && tie && tie != self) flush(tie);
        return good(ios);
    }
    case K::OsBuf: {
        const auto ios = ios_of(self);
        I32 st = goodbit;
        {
            OutputSentry sentry(*this,self);
            if (!A(1)) st |= badbit;
            else if (sentry.ok && !pump(A(1),rd<Va>(ios+f_sb),n)) st |= failbit;
        }
        wr<Va>(ios+f_width,0);
        setstate(ios,st);
        return self;
    }
    case K::OsVbase: case K::IsVbase: case K::IosmVbase:
        vbase_dtor(self,n);
        return 0;
    case K::OsSwap:
        ios_swap(ios_of(self),ios_of(A(1)));
        return 0;
    case K::IsSwap: case K::IosmSwap:
        if (self == A(1)) return 0;
        ios_swap(ios_of(self),ios_of(A(1)));
        swap_field<Va>(self+8,A(1)+8);
        return 0;
    case K::OsManip: {
        const std::array<Va,1> call_args{self};
        return call_function(A(1),call_args);
    }
    case K::OsIosManip: case K::IsIosManip: {
        const std::array<Va,1> call_args{ios_of(self)};
        call_function(A(1),call_args);
        return self;
    }
    case K::OsInt: return insert(self,n,[&](Va ios) { return format_integer(ios,A(1),true,32); });
    case K::OsLong: return insert(self,n,[&](Va ios) { return format_integer(ios,A(1),true,32); });
    case K::OsUInt: return insert(self,n,[&](Va ios) { return format_integer(ios,A(1),false,32); });
    case K::OsULong: return insert(self,n,[&](Va ios) { return format_integer(ios,A(1),false,32); });
    case K::OsLLong: return insert(self,n,[&](Va ios) { return format_integer(ios,A(1),true,64); });
    case K::OsULLong: return insert(self,n,[&](Va ios) { return format_integer(ios,A(1),false,64); });
    case K::OsShort: return insert(self,n,[&](Va ios) { return format_integer(ios,A(1),true,16); });
    case K::OsUShort: return insert(self,n,[&](Va ios) { return format_integer(ios,A(1),false,16); });
    case K::OsBool:
        return insert(self,n,[&](Va ios) {
            if (!(flags(ios) & fl_boolalpha)) return format_integer(ios,B(1),true,32);
            return pad(ios,B(1) ? "true" : "false",false);
        });
    case K::OsDouble: {
        const double value = c ? c->fp<double>(1) : 0.0;
        return insert(self,n,[&](Va ios) { return format_double(ios,value); });
    }
    case K::OsFloat: {
        const double value = c ? static_cast<double>(c->fp<float>(1)) : 0.0;
        return insert(self,n,[&](Va ios) { return format_double(ios,value); });
    }
    case K::OsPtr:
        return insert(self,n,[&](Va ios) {
            char text[24];
            std::snprintf(text,sizeof(text),"%016llX",static_cast<unsigned long long>(A(1)));
            return pad(ios,text,true);
        });

    // ------------------------------------------------ basic_istream
    case K::IsDtor:
        wr<Va>(self,vtable(is_type(n)));
        return 0;
    case K::IsCtor:
        return istream_ctor(self,A(1),B(2),I(3) != 0,n);
    case K::IsVdtor:
        return stream_vdtor(self,24,A(1),n);
    case K::IosmDtor:
        wr<Va>(self,vtable("std::basic_iostream<char>"));
        return 0;
    case K::IosmCtor:
        return iostream_ctor(self,A(1),I(2) != 0);
    case K::IosmVdtor:
        return stream_vdtor(self,32,A(1),n);
    case K::IsIpfx: return ipfx(self,B(1),n);
    case K::IsGcount: return rd<Va>(self+8);
    case K::IsGet: case K::IsPeek: case K::IsGetChar: {
        const auto ios = ios_of(self);
        wr<I64>(self+8,0);
        I32 st = goodbit, meta = end;
        {
            InputSentry sentry(*this,self,true,n);
            if (sentry.ok) {
                const auto sb = rd<Va>(ios+f_sb);
                if (key == K::IsPeek) {
                    meta = sgetc(sb,n);
                    if (meta == end) st |= eofbit;
                } else {
                    meta = sbumpc(sb,n);
                    if (meta == end) st |= eofbit | failbit;
                    else wr<I64>(self+8,1);
                }
            }
        }
        if (key == K::IsGetChar && meta != end) put_element(A(1),static_cast<unsigned>(meta),n);
        setstate(ios,st);
        return key == K::IsGetChar ? self : static_cast<U32>(meta);
    }
    case K::IsRead: {
        const auto ios = ios_of(self);
        wr<I64>(self+8,0);
        I32 st = goodbit;
        {
            InputSentry sentry(*this,self,true,n);
            const auto count = static_cast<I64>(A(2));
            if (sentry.ok && count > 0) {
                const auto got = sgetn(rd<Va>(ios+f_sb),A(1),count);
                wr<I64>(self+8,got);
                if (got != count) st |= eofbit | failbit;
            }
        }
        setstate(ios,st);
        return self;
    }
    case K::IsGetline: case K::IsGetlineDelim: case K::IsGetN: case K::IsGetNDelim: {
        // getline extracts and drops the delimiter; get leaves it.
        const bool line = key == K::IsGetline || key == K::IsGetlineDelim;
        const I32 delimiter = key == K::IsGetline || key == K::IsGetN ? '\n' : I(3) & (wide ? 0xffff : 0xff);
        const auto ios = ios_of(self);
        Va out = A(1);
        const auto count = static_cast<I64>(A(2));
        wr<I64>(self+8,0);
        I32 st = goodbit;
        I64 extracted = 0;
        {
            InputSentry sentry(*this,self,true,n);
            if (sentry.ok && count > 0) {
                const auto sb = rd<Va>(ios+f_sb);
                I64 stored = 0;
                for (I32 meta = sgetc(sb,n); ; ) {
                    if (!line && stored >= count - 1) break;
                    if (meta == end) { st |= eofbit; break; }
                    if (meta == delimiter) {
                        if (line) { ++extracted; sbumpc(sb,n); }
                        break;
                    }
                    if (stored >= count - 1) { st |= failbit; break; }
                    put_element(out,static_cast<unsigned>(meta),n);
                    out += n;
                    ++stored;
                    ++extracted;
                    meta = snextc(sb,n);
                }
            }
            if (count > 0) put_element(out,0,n);
        }
        wr<I64>(self+8,extracted);
        if (!extracted) st |= failbit;
        setstate(ios,st);
        return self;
    }
    case K::IsIgnore: {
        const auto ios = ios_of(self);
        auto count = static_cast<I64>(A(1));
        const I32 delimiter = wide ? I(2) & 0xffff : I(2);
        wr<I64>(self+8,0);
        I32 st = goodbit;
        {
            InputSentry sentry(*this,self,true,n);
            if (sentry.ok && count > 0) {
                const auto sb = rd<Va>(ios+f_sb);
                I64 extracted = 0;
                // The maximum count means "no limit".
                const bool unlimited = count == std::numeric_limits<I64>::max();
                while (unlimited || count-- > 0) {
                    const auto meta = sbumpc(sb,n);
                    if (meta == end) { st |= eofbit; break; }
                    ++extracted;
                    if (meta == delimiter) break;
                }
                wr<I64>(self+8,extracted);
            }
        }
        setstate(ios,st);
        return self;
    }
    case K::IsPutback: case K::IsUnget: {
        const auto ios = ios_of(self);
        wr<I64>(self+8,0);
        clear(ios,state(ios) & ~eofbit);
        I32 st = goodbit;
        {
            InputSentry sentry(*this,self,true,n);
            if (sentry.ok) {
                const I32 ch = I(1) & (wide ? 0xffff : 0xff);
                if (sputbackc(rd<Va>(ios+f_sb),key == K::IsPutback ? &ch : nullptr,n) == end) st |= badbit;
            }
        }
        setstate(ios,st);
        return self;
    }
    case K::IsReadsome: {
        const auto ios = ios_of(self);
        wr<I64>(self+8,0);
        I32 st = goodbit;
        I64 got = 0;
        {
            InputSentry sentry(*this,self,true,n);
            if (!sentry.ok) st |= failbit;
            else {
                const auto sb = rd<Va>(ios+f_sb);
                const auto available = in_avail(sb);
                if (available < 0) st |= eofbit;
                else if (available > 0 && static_cast<I64>(A(2)) > 0)
                    got = sgetn(sb,A(1),std::min(available,static_cast<I64>(A(2))));
                wr<I64>(self+8,got);
            }
        }
        setstate(ios,st);
        return static_cast<Va>(got);
    }
    case K::IsSync: {
        const auto ios = ios_of(self);
        const auto sb = rd<Va>(ios+f_sb);
        if (!sb) return static_cast<U32>(eof);
        bool fail = false;
        {
            InputSentry sentry(*this,self,true,n);
            fail = sentry.ok && pubsync(sb) == -1;
        }
        if (fail) setstate(ios,badbit);
        return fail ? static_cast<U32>(eof) : 0;
    }
    case K::IsBuf: {
        const auto ios = ios_of(self);
        I32 st = goodbit;
        {
            InputSentry sentry(*this,self,false,n);
            if (sentry.ok && !(A(1) && pump(rd<Va>(ios+f_sb),A(1),n))) st |= failbit;
        }
        setstate(ios,st);
        return self;
    }
    case K::IsTellg: {
        const auto ios = ios_of(self);
        InputSentry sentry(*this,self,true,n);
        if (failed(ios)) write_fpos(A(1),-1);
        else vcall(rd<Va>(ios+f_sb),10,{A(1),0,1,1});
        return A(1);
    }
    case K::IsSeekg2: case K::IsSeekgPos: {
        const auto ios = ios_of(self);
        clear(ios,state(ios) & ~eofbit);
        I32 st = goodbit;
        {
            InputSentry sentry(*this,self,true,n);
            if (!failed(ios)) {
                const auto result = allocate(24);
                if (key == K::IsSeekg2) vcall(rd<Va>(ios+f_sb),10,{result,A(1),static_cast<Va>(I(2)),1});
                else vcall(rd<Va>(ios+f_sb),11,{result,A(1),1});
                if (fpos_offset(result) == -1) st |= failbit;
                release(result);
            }
        }
        setstate(ios,st);
        return self;
    }
    case K::IsInt: return extract_integer<I32>(self,A(1),true,n);
    case K::IsLong: return extract_integer<I32>(self,A(1),true,n);
    case K::IsUInt: return extract_integer<U32>(self,A(1),false,n);
    case K::IsULLong: return extract_integer<U64>(self,A(1),false,n);
    case K::IsDouble: return extract_real(self,A(1),false,n);
    case K::IsFloat: return extract_real(self,A(1),true,n);
    case K::IsLLong: return extract_integer<I64>(self,A(1),true,n);
    case K::IsShort: return extract_integer<std::int16_t>(self,A(1),true,n);
    case K::IsUShort: return extract_integer<std::uint16_t>(self,A(1),false,n);
    case K::IsULong: return extract_integer<U32>(self,A(1),false,n);
    case K::IsPtr: return extract_integer<U64>(self,A(1),false,n,fl_hex);
    case K::IsBool: return extract_bool(self,A(1),n);

    // ------------------------------------------------ locale
    case K::LocId: return facet_id(self);
    case K::LocInit: return global_locale(B(0));
    case K::LocGlobal: return global_locale(false);
    case K::LocClassic:
        global_locale(false);
        return block() + classic_offset;
    case K::LocSetGlobal: {
        // static locale global(const locale&): the result, returned through
        // the hidden first argument, takes over the previous global
        // reference. A named locale also becomes the C library's locale.
        const auto out = A(0), next = rd<Va>(A(1)+8);
        const auto previous = global_locale(true);
        if (next != previous) {
            incref(next);
            {
                std::lock_guard lock(r.extra_.mutex);
                r.extra_.global_locimp = next;
            }
            release_locimp(previous);
            if (const auto name = yarn(next+l_name); name != "*") {
                const auto text = duplicate(name);
                const std::array<Va,2> setlocale{0,text};
                Call proxy(m,setlocale);
                r.crt_locale_.dispatch("setlocale",proxy,r.streams_,teb);
                release(text);
            }
        }
        wr<Va>(out,0);
        wr<Va>(out+8,previous);
        return out;
    }
    case K::LocimpNewBool: return new_locimp(B(0),"*");
    case K::LocimpNewCopy: {
        const auto right = A(0);
        const auto p = new_locimp(rd<std::uint8_t>(right+l_xparent) != 0,yarn(right+l_name));
        wr<I32>(p+l_catmask,rd<I32>(right+l_catmask));
        Lockit guard(*this,0);
        if (const auto count = rd<Va>(right+l_count)) {
            const auto vec = allocate(8*count);
            copy_guest(vec,rd<Va>(right+l_vec),8*count);
            wr<Va>(p+l_vec,vec);
            wr<Va>(p+l_count,count);
            for (Va i = 0; i < count; ++i)
                if (const auto facet = rd<Va>(vec+8*i)) vcall(facet,1);
        }
        return p;
    }
    case K::LocimpAddfac:
        add_facet(A(0),A(1),A(2));
        return 0;
    case K::LocimpMakeloc: {
        const auto info = A(0), p = A(2);
        const auto category = I(1);
        if (category & 4) {
            const auto base = block();
            add_facet(p,make_ctype(0),facet_id(base+id_ctype));
            add_facet(p,make_facet("std::codecvt<char,char>",16,0),facet_id(base+id_codecvt));
            add_facet(p,make_wctype(0),facet_id(base+id_wctype));
            add_facet(p,make_wcodecvt(0),facet_id(base+id_wcodecvt));
        }
        if (category & 0x10)
            add_facet(p,make_facet("std::time_put<char>",32,0),facet_id(block()+id_timeput));
        wr<I32>(p+l_catmask,rd<I32>(p+l_catmask) | category);
        set_yarn(p+l_name,yarn(info+0x58));
        return p;
    }
    case K::LocimpSdtor:
        destroy_locimp(self,A(1) & 1);
        return self;
    case K::FacetIncref:
        incref(self);
        return 0;
    case K::FacetDecref:
        return decref(self) == 0 ? self : 0;
    case K::FacetCtor:
        wr<Va>(self,vtable("std::locale::facet"));
        wr<U32>(self+8,static_cast<U32>(A(1)));
        return self;
    case K::FacetDtor: case K::WCvtDtor: case K::U16CvtDtor: case K::U32CvtDtor:
        wr<Va>(self,vtable("std::locale::facet"));
        return 0;
    case K::FacetSdtor:
        if (A(1) & 1) release(self);
        return self;
    case K::LockitCtor:
        wr<I32>(self,I(1));
        lock(I(1));
        return self;
    case K::LockitDtor:
        unlock(rd<I32>(self));
        return 0;
    case K::InfoCtor: case K::InfoCtorCat: {
        const auto name = key == K::InfoCtor ? A(1) : A(2);
        wr<I32>(self,0);
        const std::array<std::uint8_t,0x60> zero{};
        m.write(self+8,zero.data(),zero.size());
        if (!name) throw Raise{"std::runtime_error","text:bad_locale",false};
        lock(0);
        try {
            set_yarn(self+0x58,resolve_locale(name));
        } catch (...) {
            unlock(0);
            throw;
        }
        return self;
    }
    case K::InfoDtor:
        for (Va offset = 0x08; offset < 0x68; offset += 0x10) {
            release(rd<Va>(self+offset));
            wr<Va>(self+offset,0);
        }
        unlock(rd<I32>(self));
        return 0;
    case K::InfoGetcvt:
        write_cvtvec(A(1),code_page(yarn(self+0x58)));
        return A(1);
    case K::InfoGetcoll:
        wr<Va>(A(1),code_page(yarn(self+0x58)));
        wr<Va>(A(1)+8,0);
        return A(1);
    case K::InfoWDays: case K::InfoWMonths: {
        const Va y = self + (key == K::InfoWDays ? 0x28 : 0x38);
        if (c && t) {
            std::vector<Va> none;
            Call proxy(m,none);
            const auto text = r.crt_extra_api(key == K::InfoWDays ? "_W_Getdays" : "_W_Getmonths",proxy,*t,
                                              "ucrtbase.dll").value_or(0);
            if (text) {
                release(rd<Va>(y));
                wr<Va>(y,text);
            }
        }
        const auto text = rd<Va>(y);
        return text ? text : y + 8;
    }
    case K::InfoLconv: {
        std::vector<Va> none;
        Call proxy(m,none);
        return r.crt_locale_.dispatch("localeconv",proxy,r.streams_,teb).value_or(0);
    }
    case K::WYarnAssign:
        if (rd<Va>(self) != A(1)) {
            release(rd<Va>(self));
            wr<Va>(self,0);
            if (A(1)) {
                Va length = 0;
                while (rd<std::uint16_t>(A(1)+2*length)) ++length;
                const auto copy = allocate(2*(length+1));
                copy_guest(copy,A(1),2*(length+1));
                wr<Va>(self,copy);
            }
        }
        return self;
    case K::InfoTrue: return r.cxx_symbol("text:true");
    case K::InfoFalse: return r.cxx_symbol("text:false");
    case K::InfoName: case K::YarnCstr: {
        const Va y = key == K::InfoName ? self + 0x58 : self;
        const auto text = rd<Va>(y);
        return text ? text : y + 8;
    }
    case K::YarnAssign:
        if (rd<Va>(self) != A(1)) {
            release(rd<Va>(self));
            wr<Va>(self,0);
            if (A(1)) wr<Va>(self,duplicate(narrow(A(1))));
        }
        return self;

    // ------------------------------------------------ facets
    case K::CtypeGetcat: case K::WctypeGetcat: case K::CvtGetcat:
        if (A(0) && !rd<Va>(A(0))) {
            const auto facet = key == K::CtypeGetcat ? make_ctype(0) : key == K::WctypeGetcat ? make_wctype(0)
                             : make_facet("std::codecvt<char,char>",16,0);
            wr<Va>(A(0),facet);
        }
        return 2; // _X_CTYPE
    case K::CtypeTolowerFn: return vcall(self,4,{A(1)});
    case K::CtypeTolowerRangeFn: return vcall(self,3,{A(1),A(2)});
    case K::CtypeToupperFn: return vcall(self,6,{A(1)});
    case K::CtypeToupperRangeFn: return vcall(self,5,{A(1),A(2)});
    case K::CtypeNarrowFn: return vcall(self,10,{A(1),A(2)});
    case K::CtypeNarrowRangeFn: return vcall(self,9,{A(1),A(2),A(3),A(4)});
    case K::TimePutGetcat:
        if (A(0) && !rd<Va>(A(0))) wr<Va>(A(0),make_facet("std::time_put<char>",32,0));
        return 5; // _X_TIME
    case K::TimePut: {
        // (this, result, iterator, ios_base&, fill, tm*, format, format end);
        // the iterator argument is the caller's temporary.
        const Va out = A(1), iterator = A(2);
        for (Va at = A(6); at < A(7); ++at) {
            auto ch = rd<std::uint8_t>(at);
            if (ch != '%') { iterator_put(iterator,ch); continue; }
            if (++at == A(7)) { iterator_put(iterator,'%'); break; }
            ch = rd<std::uint8_t>(at);
            std::uint8_t modifier = 0;
            if (ch == 'E' || ch == 'O' || ch == 'Q' || ch == '#') {
                if (at+1 == A(7)) { iterator_put(iterator,'%'); iterator_put(iterator,ch); break; }
                modifier = ch;
                ch = rd<std::uint8_t>(++at);
            }
            vcall(self,3,{out,iterator,A(3),A(4) & 0xff,A(5),ch,modifier});
            copy_guest(iterator,out,16);
        }
        copy_guest(out,iterator,16);
        return out;
    }
    case K::TimeDoPut: {
        const Va out = A(1), iterator = A(2);
        std::string format = "%";
        if (A(7) & 0xff) format.push_back(static_cast<char>(A(7)));
        format.push_back(static_cast<char>(A(6)));
        const auto text = duplicate(format), buffer = allocate(256);
        const std::array<Va,4> call_args{buffer,256,text,A(5)};
        Call proxy(m,call_args);
        const auto length = r.crt_time_.dispatch("strftime",proxy,r.streams_,teb).value_or(0);
        for (Va i = 0; i < length; ++i) iterator_put(iterator,rd<std::uint8_t>(buffer+i));
        release(buffer);
        release(text);
        copy_guest(out,iterator,16);
        return out;
    }
    case K::CtypeWidenFn: return vcall(self,8,{A(1)});
    case K::CtypeWidenRangeFn: return vcall(self,7,{A(1),A(2),A(3)});
    case K::WctypeTolowerFn: return vcall(self,8,{A(1)});
    case K::WctypeTolowerRangeFn: return vcall(self,7,{A(1),A(2)});
    case K::WctypeIsFn: return vcall(self,4,{A(1),A(2)});
    case K::CvtInFn: return vcall(self,6,{A(1),A(2),A(3),A(4),A(5),A(6),A(7)});
    case K::CvtOutFn: return vcall(self,7,{A(1),A(2),A(3),A(4),A(5),A(6),A(7)});
    case K::CvtUnshiftFn: return vcall(self,8,{A(1),A(2),A(3),A(4)});
    case K::CvtAlwaysNoconvFn: return vcall(self,3) & 0xff;
    case K::CtypeTolower: return ascii_lower(A(1) & 0xff);
    case K::CtypeToupper: return ascii_upper(A(1) & 0xff);
    case K::CtypeTolowerRange: case K::CtypeToupperRange: {
        for (Va p = A(1); p < A(2); ++p) {
            const unsigned ch = rd<std::uint8_t>(p);
            wr<std::uint8_t>(p,static_cast<std::uint8_t>(key == K::CtypeTolowerRange ? ascii_lower(ch) : ascii_upper(ch)));
        }
        return A(2);
    }
    case K::CtypeWiden: case K::CtypeNarrow: return A(1) & 0xff;
    case K::CtypeWidenRange:
        copy_guest(A(3),A(1),A(2) > A(1) ? A(2) - A(1) : 0);
        return A(2);
    case K::CtypeNarrowRange:
        copy_guest(A(4),A(1),A(2) > A(1) ? A(2) - A(1) : 0);
        return A(2);
    case K::WctypeIs: return (wide_mask(A(2) & 0xffff) & static_cast<std::uint16_t>(A(1))) != 0;
    case K::WctypeIsRange: {
        Va out = A(3);
        for (Va p = A(1); p < A(2); p += 2, out += 2) wr<std::uint16_t>(out,wide_mask(rd<std::uint16_t>(p)));
        return A(2);
    }
    case K::WctypeScanIs: case K::WctypeScanNot: {
        const auto mask = static_cast<std::uint16_t>(A(1));
        Va p = A(2);
        for (; p < A(3); p += 2) {
            const bool match = (wide_mask(rd<std::uint16_t>(p)) & mask) != 0;
            if (match == (key == K::WctypeScanIs)) break;
        }
        return std::min(p,A(3));
    }
    case K::WctypeTolower: return Text::change_case(static_cast<char16_t>(A(1)),false);
    case K::WctypeToupper: return Text::change_case(static_cast<char16_t>(A(1)),true);
    case K::WctypeTolowerRange: case K::WctypeToupperRange: {
        for (Va p = A(1); p < A(2); p += 2) {
            wr<std::uint16_t>(p,static_cast<std::uint16_t>(
                Text::change_case(rd<char16_t>(p),key == K::WctypeToupperRange)));
        }
        return A(2);
    }
    case K::WctypeWiden: return A(1) & 0xff;
    case K::WctypeWidenRange: {
        Va out = A(3);
        for (Va p = A(1); p < A(2); ++p, out += 2) wr<std::uint16_t>(out,rd<std::uint8_t>(p));
        return A(2);
    }
    case K::WctypeNarrow: return (A(1) & 0xffff) < 256 ? (A(1) & 0xff) : (A(2) & 0xff);
    case K::WctypeNarrowRange: {
        Va out = A(4);
        for (Va p = A(1); p < A(2); p += 2, ++out) {
            const auto ch = rd<std::uint16_t>(p);
            wr<std::uint8_t>(out,static_cast<std::uint8_t>(ch < 256 ? ch : A(3)));
        }
        return A(2);
    }
    case K::WCvtCtor:
        wr<Va>(self,vtable("std::codecvt<wchar_t,char>"));
        wr<U32>(self+8,static_cast<U32>(A(1)));
        write_cvtvec(self+16,0);
        return self;
    case K::U16CvtCtor: case K::U32CvtCtor:
        wr<Va>(self,vtable(key == K::U16CvtCtor ? "std::codecvt<char16_t,char>" : "std::codecvt<char32_t,char>"));
        wr<U32>(self+8,static_cast<U32>(A(1)));
        wr<U32>(self+16,0x10ffff);
        wr<U32>(self+20,0);
        return self;
    case K::CvtNoconvTrue: case K::CvtOne: return 1;
    case K::CvtNoconvFalse: case K::CvtZero: return 0;
    case K::CvtUtfMax: return 4;
    case K::CvtNoconv:
        wr<Va>(A(4),A(2));
        wr<Va>(A(7),A(5));
        return r_noconv;
    case K::CvtUnshiftNoconv: case K::CvtUnshiftOk:
        wr<Va>(A(4),A(2));
        return r_noconv;
    case K::CvtCharLength:
        return std::min<Va>(A(4),A(3) > A(2) ? A(3) - A(2) : 0);
    case K::CvtWideMax: return rd<U32>(self+20);
    case K::CvtWideEncoding: return rd<U32>(self+20) == 1 ? 1 : 0;
    case K::CvtWideIn: case K::CvtWideOut: case K::CvtWideLength: {
        const bool utf8 = rd<U32>(self+16) == 65001;
        if (key == K::CvtWideLength)
            return utf8 ? utf8_length(args,true) : std::min<Va>(A(4),A(3) > A(2) ? A(3) - A(2) : 0);
        if (utf8) return key == K::CvtWideIn ? utf8_to_utf16(args) : utf16_to_utf8(args);
        if (key == K::CvtWideIn)
            return convert(args,1,2,[](const std::uint8_t* in, std::size_t, std::size_t& i, std::uint8_t* out,
                                       std::size_t capacity, std::size_t& o) {
                if (o >= capacity) return r_partial;
                put16(out,o++,in[i++]);
                return r_ok;
            });
        return convert(args,2,1,[](const std::uint8_t* in, std::size_t, std::size_t& i, std::uint8_t* out,
                                   std::size_t capacity, std::size_t& o) {
            const auto ch = unit16(in,i);
            if (ch > 255) return r_error;
            if (o >= capacity) return r_partial;
            out[o++] = static_cast<std::uint8_t>(ch);
            ++i;
            return r_ok;
        });
    }
    case K::CvtU16In: return utf8_to_utf16(args);
    case K::CvtU16Out: return utf16_to_utf8(args);
    case K::CvtU16Length: return utf8_length(args,true);
    case K::CvtU32In: return utf8_to_utf32(args);
    case K::CvtU32Out: return utf32_to_utf8(args);
    case K::CvtU32Length: return utf8_length(args,false);

    // ------------------------------------------------ files and manipulators
    case K::Fiopen: case K::WFiopen: {
        const auto name = A(0);
        const auto mode = I(1);
        const Va share = A(2);
        constexpr I32 in = 1, out = 2, ate = 4, app = 8, trunc = 0x10, binary = 0x20, nocreate = 0x40,
                      noreplace = 0x80;
        const auto kind = mode & (in | out | app | trunc);
        std::string text;
        if (kind == out || kind == (out | trunc)) text = "w";
        else if (kind == app || kind == (out | app)) text = "a";
        else if (kind == in) text = "r";
        else if (kind == (in | out)) text = "r+";
        else if (kind == (in | out | trunc)) text = "w+";
        else if (kind == (in | app) || kind == (in | out | app)) text = "a+";
        else return 0;
        if (mode & binary) text += 'b';
        const Name open = key == K::WFiopen ? "_wfsopen" : "_fsopen";
        auto attempt = [&](const std::string& how) {
            std::string encoded;
            if (key == K::WFiopen) for (char ch : how) { encoded.push_back(ch); encoded.push_back(0); }
            else encoded = how;
            encoded.append(2,'\0');
            const auto buffer = allocate(encoded.size());
            m.write(buffer,encoded.data(),encoded.size());
            const auto file = stdio(open,{name,buffer,share});
            release(buffer);
            return file == ~Va{} ? Va{0} : file;
        };
        if ((mode & (nocreate | noreplace)) != 0) {
            const auto probe = attempt("r");
            if (probe) stdio("fclose",{probe});
            if ((mode & nocreate) && !probe) return 0;
            if ((mode & noreplace) && (mode & (out | app)) && probe) return 0;
        }
        const auto file = attempt(text);
        if (!file) return 0;
        if ((mode & ate) && static_cast<I32>(stdio("fseek",{file,0,2})) != 0) {
            stdio("fclose",{file});
            return 0;
        }
        return file;
    }
    case K::Setw: case K::Setprecision:
        wr<Va>(A(0),own_service(key == K::Setw ? "msvcp.manip.width" : "msvcp.manip.precision"));
        wr<Va>(A(0)+8,A(1));
        return A(0);
    case K::Resetiosflags:
        wr<Va>(A(0),own_service("msvcp.manip.resetflags"));
        wr<Va>(A(0)+8,static_cast<U32>(A(1)));
        return A(0);
    case K::Setiosflags: case K::Setbase:
        wr<Va>(A(0),own_service(key == K::Setbase ? "msvcp.manip.base" : "msvcp.manip.setflags"));
        wr<Va>(A(0)+8,static_cast<U32>(A(1)));
        return A(0);
    case K::ManipSetflags: wr<I32>(self+f_flags,flags(self) | I(1)); return 0;
    case K::ManipBase: {
        const I32 base = I(1) == 8 ? fl_oct : I(1) == 10 ? fl_dec : I(1) == 16 ? fl_hex : 0;
        wr<I32>(self+f_flags,(flags(self) & ~fl_base) | base);
        return 0;
    }
    case K::RandomDevice: return arc4random();
    case K::NewHandler: return 0; // msvcp140 has no setter that programs link dynamically
    case K::Exp: {
        auto x = rd<double>(A(0));
        const auto code = scaled_exp(x,c->fp<double>(1),static_cast<std::int16_t>(A(2)));
        wr<double>(A(0),x);
        return static_cast<U32>(code);
    }
    case K::FExp: {
        double x = rd<float>(A(0));
        scaled_exp(x,static_cast<double>(c->fp<float>(1)),static_cast<std::int16_t>(A(2)));
        const auto value = static_cast<float>(x);
        wr<float>(A(0),value);
        switch (std::fpclassify(value)) {
        case FP_ZERO: return 0;
        case FP_SUBNORMAL: return static_cast<U32>(-2);
        case FP_INFINITE: return 1;
        case FP_NAN: return 2;
        default: return static_cast<U32>(-1);
        }
    }
    case K::ManipWidth: wr<Va>(self+f_width,A(1)); return 0;
    case K::ManipPrecision: wr<Va>(self+f_prec,A(1)); return 0;
    case K::ManipResetflags: wr<I32>(self+f_flags,flags(self) & ~I(1)); return 0;

    // ------------------------------------------------ concurrency
    case K::CcThreadId: return c ? c->thread_id() : 0;
    case K::CcSchedule: {
        // _Threadpool_chore {PTP_WORK work, void (*callback)(chore*), void* data}
        const auto work = threads("CreateThreadpoolWork",{own_service("msvcp.chore.callback"),self,0});
        if (!work) return 8; // ERROR_NOT_ENOUGH_MEMORY
        wr<Va>(self,work);
        threads("SubmitThreadpoolWork",{work});
        return 0;
    }
    case K::CcChoreCallback: {
        const std::array<Va,1> call_args{A(1)};
        call_function(rd<Va>(A(1)+8),call_args);
        return 0;
    }
    case K::CcRelease:
        if (const auto work = rd<Va>(self)) {
            threads("CloseThreadpoolWork",{work});
            wr<Va>(self,0);
        }
        return 0;
    case K::CcContextCtor:
        // Deferred capture: no apartment context is captured until needed.
        wr<Va>(self,0);
        wr<std::uint8_t>(self+8,0);
        return self;
    case K::CcCapture:
        // Desktop threads have no COM apartment context to capture.
        wr<Va>(self,1);
        return 0;
    case K::CcReset:
        if (const auto context = rd<Va>(self); context > 1) vcall(context,2);
        return 0;
    case K::CcCallInContext: {
        // std::function<void()>: the callable's _Func_base* is at +56; small
        // callables live in the object itself. The callee owns the argument.
        const auto function = A(1);
        const auto impl = rd<Va>(function+56);
        if (!impl) throw Raise{"std::bad_function_call","text:bad_function_call",false};
        vcall(impl,2);
        vcall(impl,4,{Va(impl != function)});
        wr<Va>(function+56,0);
        return 0;
    }
    case K::CcUnobserved:
        if (t) r.exit_process(*t,0xc0000409u,true);
        return 0;

    // ------------------------------------------------ C helpers
    case K::Mbrtowc: {
        const Va out = A(0), text = A(1), state = A(3), cvt = A(4);
        const auto limit = A(2);
        if (!text) {
            if (state) wr<Va>(state,0);
            return 0;
        }
        if (!limit) return static_cast<Va>(-2);
        const U32 page = cvt ? rd<U32>(cvt) : 0;
        if (page != 65001) {
            const auto byte = rd<std::uint8_t>(text);
            if (out) wr<std::uint16_t>(out,byte);
            return byte ? 1 : 0;
        }
        // UTF-8 with the _Mbstatet {value, length, remaining} of a split sequence.
        U32 value = state ? rd<U32>(state) : 0;
        unsigned length = state ? rd<std::uint16_t>(state+4) : 0, remaining = state ? rd<std::uint16_t>(state+6) : 0;
        Va used = 0;
        auto reset = [&] { if (state) wr<Va>(state,0); };
        if (!remaining) {
            const unsigned b0 = rd<std::uint8_t>(text);
            used = 1;
            if (b0 < 0x80) {
                if (out) wr<std::uint16_t>(out,static_cast<std::uint16_t>(b0));
                return b0 ? 1 : 0;
            }
            length = b0 >= 0xc2 && b0 <= 0xdf ? 2 : b0 >= 0xe0 && b0 <= 0xef ? 3 : b0 >= 0xf0 && b0 <= 0xf4 ? 4 : 0;
            if (!length) { reset(); return static_cast<Va>(-1); }
            value = b0 & (0x7f >> length);
            remaining = length - 1;
        }
        while (remaining && used < limit) {
            const auto b = rd<std::uint8_t>(text+used++);
            if ((b & 0xc0) != 0x80) { reset(); return static_cast<Va>(-1); }
            value = (value << 6) | (b & 0x3f);
            --remaining;
        }
        if (remaining) {
            if (state) {
                wr<U32>(state,value);
                wr<std::uint16_t>(state+4,static_cast<std::uint16_t>(length));
                wr<std::uint16_t>(state+6,static_cast<std::uint16_t>(remaining));
            }
            return static_cast<Va>(-2);
        }
        reset();
        if ((length == 3 && value < 0x800) || (length == 4 && value < 0x10000) || value > 0xffff ||
            (value >= 0xd800 && value <= 0xdfff)) return static_cast<Va>(-1);
        if (out) wr<std::uint16_t>(out,static_cast<std::uint16_t>(value));
        return value ? used : 0;
    }
    case K::Strcoll: case K::Wcscoll: {
        const unsigned size = key == K::Strcoll ? 1 : 2;
        const Va n1 = A(1) > A(0) ? (A(1) - A(0)) / size : 0, n2 = A(3) > A(2) ? (A(3) - A(2)) / size : 0;
        for (Va i = 0; i < std::min(n1,n2); ++i) {
            const auto x = element(A(0)+i*size,size), y = element(A(2)+i*size,size);
            if (x != y) return static_cast<U32>(x < y ? -1 : 1);
        }
        return n1 < n2 ? static_cast<U32>(-1) : n1 > n2 ? 1 : 0;
    }
    case K::Strxfrm: case K::Wcsxfrm: {
        const unsigned size = key == K::Strxfrm ? 1 : 2;
        const Va room = A(1) > A(0) ? (A(1) - A(0)) / size : 0, n = A(3) > A(2) ? (A(3) - A(2)) / size : 0;
        if (n <= room) copy_guest(A(0),A(2),n*size);
        return n;
    }
    }
    return 0;
}

bool Runtime::msvcp_export(Name name) { return export_keys().contains(name); }

bool Runtime::msvcp_data_export(Name name) {
    return std::ranges::find(data_exports,name,&DataEntry::name) != std::end(data_exports) ||
           std::ranges::find(vbtable_exports,name,&DataEntry::name) != std::end(vbtable_exports) ||
           std::ranges::find(vtable_exports,name,&VtableEntry::name) != std::end(vtable_exports);
}

Va Runtime::msvcp_data(Name name) {
    MsvcpOps ops{*this,memory_,nullptr,nullptr,0};
    if (const auto table = std::ranges::find(vtable_exports,name,&VtableEntry::name); table != std::end(vtable_exports))
        return ops.vtable(table->type);
    if (const auto table = std::ranges::find(vbtable_exports,name,&DataEntry::name); table != std::end(vbtable_exports))
        return ops.block() + table->offset;
    const auto found = std::ranges::find(data_exports,name,&DataEntry::name);
    if (found == std::end(data_exports)) return 0;
    if (found->offset >= cout_offset && found->offset < filebuf_offset) return ops.standard_object(found->offset);
    return ops.block() + found->offset;
}

bool Runtime::msvcp_api(Name name, Call& c, GuestThread& t) {
    const auto service = key_of(name);
    if (!service) return false;
    MsvcpOps ops{*this,memory_,&c,&t,t.cpu.gs_base};
    std::array<Va,8> args{};
    for (unsigned i = 0, n = arity(service->key); i < n; ++i) args[i] = c.arg(i);
    try {
        const auto value = ops.invoke(service->key,args,service->wide);
        if (!t.exited) t.complete(value);
    } catch (const Raise& raise) {
        if (raise.io)
            cxx_throw(t,c,raise.type,cxx_symbol(raise.text),{{24,1},{32,cxx_symbol("object:iostream_category")}});
        else cxx_throw(t,c,raise.type,cxx_symbol(raise.text),{});
    } catch (const Rethrow&) {
        if (!t.active_catch) {
            signals_.dispatch("terminate",c,t,streams_);
            return true;
        }
        std::array<Va,2> none{};
        Call proxy(memory_,none);
        auto record = cxx::make_exception(t,proxy,seh_callbacks(t));
        cxx_note_throw(t);
        t.complete(0);
        record.address = t.cpu.rip;
        if (!raise(t,record)) signals_.dispatch("terminate",c,t,streams_);
    }
    return true;
}

} // namespace transmute::win64
