#pragma once
#include "stream.h"

typedef struct {
    W format;
    H target;
    D aspect;
    int index;
    D media;
} Format;
typedef struct { D medium; H handle,release; } Medium;
typedef struct Formats Formats;
typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    D (*next)(H,D,Format*,D*);
    D (*skip)(H,D);
    D (*reset)(H);
    D (*clone)(H,Formats**);
} FormatsV;
struct Formats { const FormatsV* v; };
typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    D (*get)(H,const Format*,Medium*);
    D (*get_here)(H,const Format*,Medium*);
    D (*available)(H,const Format*);
    D (*canonical)(H,const Format*,Format*);
    D (*set)(H,const Format*,Medium*,int);
    D (*enumerate)(H,D,Formats**);
    H advise,unadvise,connections;
} DataV;
typedef struct { const DataV* v; } Data;
_Static_assert(sizeof(Format)==32 && __builtin_offsetof(Format,media)==24 && sizeof(Medium)==24 &&
               __builtin_offsetof(DataV,enumerate)==64,"Win64 data-transfer records");

static const Id data_id={0x10e,0,0,{0xc0,0,0,0,0,0,0,0x46}};
static const Id formats_id={0x103,0,0,{0xc0,0,0,0,0,0,0,0x46}};
#define DV_FORMAT 0x80040064u
#define DV_INDEX 0x80040068u
#define DV_MEDIUM 0x80040069u
#define DV_ASPECT 0x8004006bu
#define CANT_OPEN 0x800401d0u
#define NOT_IMPLEMENTED 0x80004001u
API D OleInitialize(H);
API void OleUninitialize(void);
API D OleSetClipboard(Data*);
API D OleGetClipboard(Data**);
API D OleIsCurrentClipboard(Data*);
API D OleFlushClipboard(void);
API H OleDuplicateData(H,W,D);
API void ReleaseStgMedium(Medium*);
API D SHCreateStdEnumFmtEtc(D,const Format*,Formats**);
API D RegisterClipboardFormatW(const W*);
API int OpenClipboard(H);
API int CloseClipboard(void);
API int EmptyClipboard(void);
API int CountClipboardFormats(void);
API int IsClipboardFormatAvailable(D);
API D GetClipboardSequenceNumber(void);
API H GetClipboardData(D);
API H SetClipboardData(D,H);
API H GetModuleHandleW(const W*);
API H GetProcAddress(H,const char*);
API H CreateWindowExW(D,const W*,const W*,D,int,int,int,int,H,H,H,H);
API int DestroyWindow(H);
