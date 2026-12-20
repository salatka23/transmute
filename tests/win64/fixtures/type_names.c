#include "api.h"
typedef struct {char* decoded; char name[48];} Type;
typedef const char* (*Name)(const Type*,void*);
typedef int (*Compare)(const Type*,const Type*);
typedef void (*Cleanup)(void*);
typedef u64 (*Size)(handle,u32,const void*);
typedef handle (*Heap)(void);
static Type widget={0,".?AVWidget@Graphics@App@@"};
static Type pair={0,".?AUPair@@"};
static Type other={0,".?AVWidget@Graphics@App@@"};
static Type integer={0,".H"};
static int equal(const char* x,const char* y) {
    if(!x || !y)return 0;
    while (*x && *x==*y) {++x;++y;}
    return *x==*y;
}
int entry(void) {
    handle runtime=LoadLibraryW(W("vcruntime140"));
    handle legacy=LoadLibraryW(W("msvcr120"));
    handle kernel=GetModuleHandleW(W("kernel32"));
    Name name=(Name)GetProcAddress(runtime,"__std_type_info_name");
    Compare compare=(Compare)GetProcAddress(runtime,"__std_type_info_compare");
    Cleanup clean=(Cleanup)GetProcAddress(runtime,"__std_type_info_destroy_list");
    Cleanup old=(Cleanup)GetProcAddress(legacy,"__clean_type_info_names_internal");
    Heap heap=(Heap)GetProcAddress(kernel,"GetProcessHeap");
    Size size=(Size)GetProcAddress(kernel,"HeapSize");
    if (!name || !compare || !clean || !old || !heap || !size) return 1;
    if (compare(&widget,&other)!=0 || compare(&pair,&widget)>=0 || compare(&widget,&pair)<=0) return 2;
    u64 list[2]={0,0}, otherlist[2]={0,0};
    const char* a=name(&widget,list);
    const char* b=name(&pair,otherlist);
    if (!equal(a,"class App::Graphics::Widget") || !equal(b,"struct Pair") ||
        !equal(name(&integer,list),"int") || name(&widget,list)!=a)return 3;
    if(size(heap(),0,a)==~(u64)0)return 4;
    clean(list);
    if(size(heap(),0,a)!=~(u64)0 || !equal(b,"struct Pair"))return 5;
    old(otherlist);
    if(size(heap(),0,b)!=~(u64)0)return 6;
    clean(list); old(otherlist);
    // Legacy type_info has a vtable before the spare pointer and decorated
    // name. Two equal type descriptors must own separate cached names.
    typedef struct {u64 vtable; Type value;} LegacyType;
    typedef const char* (*Label)(LegacyType*);
    typedef int (*Test)(const LegacyType*,const LegacyType*);
    handle classic=LoadLibraryW(W("msvcrt"));
    Label label=(Label)GetProcAddress(classic,"?name@type_info@@QEBAPEBDXZ");
    Label raw=(Label)GetProcAddress(classic,"?raw_name@type_info@@QEBAPEBDXZ");
    Cleanup release=(Cleanup)GetProcAddress(classic,"??1type_info@@UEAA@XZ");
    Test before=(Test)GetProcAddress(classic,"?before@type_info@@QEBAHAEBV1@@Z");
    Test eq=(Test)GetProcAddress(classic,"??8type_info@@QEBAHAEBV0@@Z");
    Test neq=(Test)GetProcAddress(classic,"??9type_info@@QEBAHAEBV0@@Z");
    if (!classic || !label || !raw || !release || !before || !eq || !neq) return 8;
    static LegacyType x={17,{0,".?AVThing@Scope@@"}}, y={23,{0,".?AVThing@Scope@@"}}, z={29,{0,".H"}};
    if(raw(&x)!=x.value.name || !eq(&x,&y) || neq(&x,&y) || eq(&x,&z) || !neq(&z,&x)) return 9;
    if(before(&x,&y) || before(&x,&z)==before(&z,&x)) return 10;
    a=label(&x); b=label(&y);
    if(!equal(a,"class Scope::Thing") || a!=label(&x) || b==a || !equal(a,b))return 11;
    release(&x);
    if(size(heap(),0,a)!=~(u64)0 || size(heap(),0,b)==~(u64)0 || x.vtable!=17 || !equal(b,"class Scope::Thing"))return 12;
    release(&y);
    // Cached pointers in guest-controlled objects cannot authorize a free.
    z.value.decoded=(char*)name(&widget,list);
    release(&z);
    if(size(heap(),0,z.value.decoded)==~(u64)0) return 13;
    clean(list);
    if(!FreeLibrary(classic))return 14;
    return PRINT("scoped CRT type name cache cleanup OK\n") ? 0 : 7;
}
