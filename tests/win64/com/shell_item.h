#pragma once
#include "activation.h"

typedef struct Item Item;
typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    D (*bind)(H,H,IdRef,IdRef,H*);
    D (*parent)(H,Item**);
    D (*name)(H,D,W**);
    D (*attributes)(H,D,D*);
    D (*compare)(H,Item*,D,int*);
} ItemTable;
struct Item { const ItemTable* v; };
static const Id shell_item={0x43826d1e,0xe718,0x42ee,{0xbc,0x55,0xa1,0xe2,0x61,0xc3,0x7b,0xfe}};
typedef struct {
    H unknown[2];
    D (*release)(H);
    H operations[4];
    int (*owns)(H,H);
} AllocatorTable;
typedef struct { const AllocatorTable* v; } Allocator;
typedef struct { H icon; int index; D attributes; W display[260],type[80]; } FileRecord;
_Static_assert(sizeof(FileRecord)==696 && sizeof(ItemTable)==64,"Shell Win64 ABI");
API D CoGetMalloc(D,Allocator**);
API H GetModuleHandleW(const W*);
API H GetProcAddress(H,const char*);
API H GetStdHandle(D);
API int WriteFile(H,const void*,D,D*,H);
API D SHCreateItemFromParsingName(const W*,H,IdRef,H*);
API D SHCreateItemFromIDList(H,IdRef,H*);
API D SHCreateItemFromRelativeName(Item*,const W*,H,IdRef,H*);
API D SHGetIDListFromObject(H,H*);
API D SHGetNameFromIDList(H,D,W**);
API D SHParseDisplayName(const W*,H,H*,D,D*);
API int SHGetPathFromIDListW(H,W*);
API int SHGetPathFromIDListEx(H,W*,D,D);
API U SHGetFileInfoW(H,D,FileRecord*,D,D);
API H ILCreateFromPathW(const W*);
API H ILCreateFromPathA(const char*);
API H ILClone(H);
API H ILCombine(H,H);
API H ILFindLastID(H);
API int ILIsParent(H,H,int);
API int ILRemoveLastID(H);
API D ILGetSize(H);
API int ILIsEqual(H,H);
API void ILFree(H);
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while(0)
#define FAILED(hr) ((int)(hr)<0)
#define FOLDER 0x20000000u
#define FILESYSTEM 0x40000000u
#define STREAM 0x00400000u
#define FILE_PATH 0x80058000u
static int equal(const W* a,const W* b) {
    if (!a || !b) return 0;
    while (*a && *a==*b) ++a,++b;
    return *a==*b;
}
