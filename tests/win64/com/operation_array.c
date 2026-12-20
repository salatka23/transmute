#include "operations.h"

typedef struct Array Array;
typedef struct Enum Enum;
typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    H bind,store,description,attributes;
    D (*count)(H,D*);
    D (*at)(H,D,Item**);
    D (*enumerate)(H,Enum**);
} ArrayV;
struct Array { const ArrayV* v; };
typedef struct {
    H query,retain;
    D (*release)(H);
    D (*next)(H,D,Item**,D*);
    H skip,reset,clone;
} EnumV;
struct Enum { const EnumV* v; };
_Static_assert(sizeof(ArrayV)==80 && __builtin_offsetof(ArrayV,count)==56,"IShellItemArray ABI");
typedef D (*FromIds)(D,const H*,Array**);
typedef D (*FromItem)(Item*,IdRef,H*);
typedef D (*Transfer)(Operations*,H,Item*);
typedef D (*RenameMany)(Operations*,H,const W*);
typedef D (*DeleteMany)(Operations*,H);
static const Id array_id={0xb63ea76d,0x1f85,0x456f,{0xa1,0x9c,0x48,0x15,0x9e,0xfa,0x85,0x8b}};
static const W first[]=L"C:\\work\\alpha.bin",second[]=L"C:\\work\\β.txt";

static Operations* op;
static Item* source;
static D refs=1,mode,error,lookups;
static D retain(H self) { return ++refs; }
static D release(H self) { return --refs; }
static D query(H self,IdRef iid,H* out) {
    *out=0;
    if (!same_id(iid,&array_id) && !same_id(iid,&iunknown)) return NO_INTERFACE;
    *out=self;
    retain(self);
    return 0;
}
static D count(H self,D* out) {
    if (refs!=2 || !FAILED(op->v->perform(op))) error=1;
    *out=mode ? 0xffffffffu : 2;
    return 0;
}
static D at(H self,D index,Item** out) {
    ++lookups;
    *out=0;
    if (index) return 0x80070005u;
    source->v->retain(source);
    *out=source;
    return 0;
}
static const ArrayV guest_methods={query,retain,release,0,0,0,0,count,at,0};
static Array guest={&guest_methods};
static D item(const W* name,Item** out) { return SHCreateItemFromParsingName(name,0,&shell_item,(H*)out); }
static int path(Item* item,const W* expected) {
    W* name=0;
    if (!item || item->v->name(item,FILE_PATH,&name)) return 0;
    D ok=equal(name,expected);
    CoTaskMemFree(name);
    return ok;
}

D entry(void) {
    CHECK(!CoInitializeEx(0,2));
    H shell=GetModuleHandleW(L"shell32.dll"),ole=GetModuleHandleW(L"ole32.dll");
    FromIds from_ids=(FromIds)GetProcAddress(shell,"SHCreateShellItemArrayFromIDLists");
    FromItem from_item=(FromItem)GetProcAddress(shell,"SHCreateShellItemArrayFromShellItem");
    CHECK(shell && ole && from_ids && from_item);
    CHECK(!GetProcAddress(ole,"SHCreateShellItemArrayFromIDLists"));
    CHECK(!GetProcAddress(ole,"SHCreateShellItemArrayFromShellItem"));
    CHECK(!CoCreateInstance(&operation_class,0,1,&operation_id,(H*)&op));
    const OperationV* v=op->v;
    Transfer copy=(Transfer)v->copy_many,move=(Transfer)v->move_many;
    RenameMany rename=(RenameMany)v->rename_many;
    DeleteMany remove=(DeleteMany)v->remove_many;
    CHECK(!v->flags(op,QUIET));
    Item *out=0,*moved=0,*single=0;
    CHECK(!item(L"C:\\out",&out) && !item(L"C:\\moved",&moved));
    CHECK(!item(L"C:\\work\\alone.dat",&single) && !item(first,&source));

    // No activity from a rejected group. Successful earlier enqueues survive.
    CHECK(!v->create(op,out,0x80,L"marker",0,0));
    CHECK(copy(op,&guest,moved)==0x80070005u && refs==1 && lookups==2 && !error);
    mode=1;
    CHECK(FAILED(remove(op,&guest)) && refs==1 && lookups==2 && !error);
    CHECK(!v->perform(op) && !source->v->release(source));
    Array* one=(Array*)1;
    CHECK(from_item(single,&unknown_id,(H*)&one)==NO_INTERFACE && !one);
    CHECK(!from_item(single,&array_id,(H*)&one) && one);
    single->v->release(single);
    D n=0;
    CHECK(!one->v->count(one,&n) && n==1);
    CHECK(!rename(op,one,L"renamed.dat") && !one->v->release(one));
    CHECK(!v->perform(op));

    H ids[2]={ILCreateFromPathW(first),(H)1};
    Array* pair=(Array*)1;
    CHECK(ids[0] && FAILED(from_ids(2,ids,&pair)) && !pair);
    CHECK(FAILED(from_ids(0xffffffffu,ids,&pair)) && !pair);
    ids[1]=ILCreateFromPathW(second);
    CHECK(ids[1] && !from_ids(2,ids,&pair) && pair);
    ILFree(ids[0]);
    ILFree(ids[1]);
    CHECK(!pair->v->count(pair,&n) && n==2);
    Item* check=0;
    CHECK(!pair->v->at(pair,1,&check) && path(check,second) && !check->v->release(check));
    CHECK(FAILED(pair->v->at(pair,2,&check)) && !check);
    Enum* enumeration=0;
    CHECK(!pair->v->enumerate(pair,&enumeration) && enumeration);
    CHECK(!copy(op,pair,out) && !v->perform(op));
    CHECK(!v->flags(op,QUIET|8) && !copy(op,pair,out) && !v->perform(op));
    CHECK(!pair->v->release(pair));
    CHECK(!v->flags(op,QUIET) && !move(op,enumeration,moved));
    CHECK(enumeration->v->next(enumeration,1,&check,&n)==1 && !n);
    CHECK(!enumeration->v->release(enumeration));
    CHECK(!v->perform(op));

    ids[0]=ILCreateFromPathW(L"C:\\moved\\alpha.bin");
    ids[1]=ILCreateFromPathW(L"C:\\moved\\β.txt");
    CHECK(ids[0] && ids[1] && !from_ids(2,ids,&pair) && pair);
    ILFree(ids[0]);
    ILFree(ids[1]);
    CHECK(!remove(op,pair) && !pair->v->release(pair) && !v->perform(op));
    CHECK(!out->v->release(out) && !moved->v->release(moved) && !v->release(op));
    CoUninitialize();
    return 0;
}
