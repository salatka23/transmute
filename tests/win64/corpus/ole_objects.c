// OLE objects a container meets: fonts, pictures, monikers and the running
// object table, advise holders, what the registry says of a class, and memory
// streams at their edges.
#include "compat.h"
#pragma clang diagnostic ignored "-Wdeprecated-non-prototype"

typedef __WCHAR_TYPE__ wchar_t;
typedef int (*Function)();
typedef void* (*Pointer)();
typedef struct Object { void* (**methods)(); } Object;
typedef struct { DWORD a; unsigned short b, c; BYTE d[8]; } Id;
static HMODULE ole, automation;
static void* find(HMODULE library, const char* name) {
    void* f = GetProcAddress(library,name);
    if (!f) printf("missing %s\n",name);
    return f;
}
#define OLE(name) ((Function)find(ole,#name))
#define AUTO(name) ((Function)find(automation,#name))
#define M(object,slot) ((Function)(object)->methods[slot])
#define CHECK(c) do { if (!(c)) { printf("line %d: error %lu\n",__LINE__,GetLastError()); return 1; } } while (0)
#define EQ(a,b) do { const unsigned got = (unsigned)(a); if (got != (unsigned)(b)) { printf("line %d: %#x\n",__LINE__,got); return 1; } } while (0)

static const Id unknown = {0,0,0,{0xc0,0,0,0,0,0,0,0x46}}, moniker_id = {0xf,0,0,{0xc0,0,0,0,0,0,0,0x46}},
    sink_id = {0x10f,0,0,{0xc0,0,0,0,0,0,0,0x46}}, font_id = {0xbef6e002,0xa874,0x101a,{0x8b,0xba,0,0xaa,0,0x30,0x0c,0xab}},
    picture_id = {0x7bf80980,0xbf32,0x101a,{0x8b,0xbb,0,0xaa,0,0x30,0x0c,0xab}},
    std_font = {0x0be35203,0x8f91,0x11ce,{0x9d,0xe3,0,0xaa,0,0x4b,0xb8,0x51}},
    std_picture = {0x0be35204,0x8f91,0x11ce,{0x9d,0xe3,0,0xaa,0,0x4b,0xb8,0x51}},
    ours = {0x5a17c0de,0x1234,0x4321,{1,2,3,4,5,6,7,8}};

static int fonts(void) {
    struct { DWORD size; const wchar_t* name; long long height; short weight, charset; int italic, underline, strike; } about =
        {sizeof(about),L"Arial",120000,700,0,1,0,0};
    Object *font = 0, *copy = 0, *made = 0;
    EQ(AUTO(OleCreateFontIndirect)(&about,&font_id,&font),0);
    long long size = 0;
    int bold = 0, italic = 0;
    EQ(M(font,5)(font,&size),0);
    EQ(M(font,7)(font,&bold),0);
    EQ(M(font,9)(font,&italic),0);
    EQ(M(font,20)(font,&copy),0);
    EQ(M(font,21)(font,copy),0);
    EQ(M(copy,8)(copy,0),0);
    EQ(M(font,21)(font,copy),1);
    printf("font: %d.%04d points, bold %d, italic %d\n",(int)(size/10000),(int)(size%10000),bold,italic);
    M(copy,2)(copy);
    M(font,2)(font);
    EQ(OLE(CoCreateInstance)(&std_font,0,1,&font_id,&made),0);
    M(made,2)(made);
    wchar_t* text = 0;
    EQ(OLE(OleRegGetUserType)(&std_font,1,&text),0);
    printf("class: %ls\n",text);
    OLE(CoTaskMemFree)(text);
    return 0;
}

// A 4x2 GIF with a red, a green, a blue and a white column.
static const BYTE gif[] = {'G','I','F','8','9','a',4,0,2,0,0x91,0,0,255,0,0,0,255,0,0,0,255,255,255,255,
    0x2c,0,0,0,0,4,0,2,0,0,2,5,0x44,0xa8,0x11,0xa1,0x56,0,0x3b};

static int pictures(void) {
    void* block = ((Pointer)find(GetModuleHandleA("kernel32.dll"),"GlobalAlloc"))(0,sizeof(gif));
    memcpy(block,gif,sizeof(gif)); // a fixed block is its own address
    Object *stream = 0, *picture = 0, *empty = 0;
    EQ(OLE(CreateStreamOnHGlobal)(block,1,&stream),0);
    EQ(AUTO(OleLoadPicture)(stream,(int)sizeof(gif),1,&picture_id,&picture),0);
    short type = 0;
    int width = 0, height = 0;
    unsigned handle = 0;
    EQ(M(picture,3)(picture,&handle),0);
    EQ(M(picture,5)(picture,&type),0);
    EQ(M(picture,6)(picture,&width),0);
    EQ(M(picture,7)(picture,&height),0);
    printf("picture: type %d, %dx%d himetric, handle %d\n",type,width,height,handle != 0);
    HMODULE gdi = LoadLibraryA("gdi32.dll");
    void* dc = ((Pointer)find(gdi,"CreateCompatibleDC"))(0);
    void* old = ((Pointer)find(gdi,"SelectObject"))(dc,(void*)(size_t)handle);
    for (int x = 0; x < 4; ++x) printf("%06x ",((Function)find(gdi,"GetPixel"))(dc,x,1));
    printf("\n");
    ((Pointer)find(gdi,"SelectObject"))(dc,old);
    ((Pointer)find(gdi,"DeleteDC"))(dc);
    M(picture,2)(picture);
    M(stream,2)(stream);
    EQ(OLE(CoCreateInstance)(&std_picture,0,1,&picture_id,&empty),0);
    M(empty,2)(empty);
    unsigned color = 0;
    EQ(AUTO(OleTranslateColor)(0x80000005,0,&color),0);
    EQ(AUTO(OleTranslateColor)(0x90000005,0,&color),0x80070057);
    return 0;
}

static int show(Object* moniker) {
    Object* context = 0;
    wchar_t* text = 0;
    EQ(OLE(CreateBindCtx)(0,&context),0);
    EQ(M(moniker,20)(moniker,context,0,&text),0);
    printf("  %ls\n",text);
    OLE(CoTaskMemFree)(text);
    M(context,2)(context);
    return 0;
}

static int monikers(void) {
    Object *file = 0, *item = 0, *both = 0, *again = 0, *anti = 0, *stream = 0, *table = 0, *context = 0, *parsed = 0, *other = 0, *list = 0;
    EQ(OLE(CreateFileMoniker)(L"C:\\Books\\Prices.xls",&file),0);
    EQ(OLE(CreateItemMoniker)(L"!",L"Sheet1",&item),0);
    EQ(OLE(CreateGenericComposite)(file,item,&both),0);
    CHECK(!show(both));
    int kind = 0;
    EQ(M(both,22)(both,&kind),0);
    EQ(kind,1);
    EQ(M(both,17)(both,&anti),0); // Inverse
    EQ(OLE(CreateGenericComposite)(both,anti,&again),0);
    CHECK(!again); // both cancel out
    M(anti,2)(anti);
    // Through a stream and back
    long long zero = 0;
    EQ(OLE(CreateStreamOnHGlobal)(0,1,&stream),0);
    EQ(OLE(OleSaveToStream)(both,stream),0);
    EQ(M(stream,5)(stream,zero,0,0),0);
    EQ(OLE(OleLoadFromStream)(stream,&moniker_id,&again),0);
    CHECK(!show(again));
    EQ(M(both,13)(both,again),0);
    int first = 0, second = 1;
    EQ(M(both,14)(both,&first),0);
    EQ(M(again,14)(again,&second),0);
    CHECK(first == second);
    // Relative paths and common prefixes
    EQ(OLE(CreateFileMoniker)(L"c:\\books\\2026\\Costs.xls",&other),0);
    Object *prefix = 0, *path = 0;
    EQ(OLE(MonikerCommonPrefixWith)(file,other,&prefix),0x800401ee);
    EQ(M(file,18)(file,other,&prefix),0);
    CHECK(!show(prefix));
    EQ(M(file,19)(file,other,&path),0);
    CHECK(!show(path));
    M(prefix,2)(prefix);
    M(path,2)(path);
    // The running object table finds an equal moniker
    int cookie = 0, more = 0;
    Object *found = 0;
    EQ(OLE(GetRunningObjectTable)(0,&table),0);
    EQ(M(table,3)(table,1,stream,both,&cookie),0);
    EQ(M(table,3)(table,1,stream,again,&more),0x401e7);
    EQ(M(table,5)(table,again),0);
    EQ(M(table,5)(table,file),1);
    EQ(M(table,6)(table,again,&found),0);
    CHECK(found == stream);
    M(found,2)(found);
    EQ(M(table,9)(table,&list),0);
    Object* each[4];
    int count = 0;
    EQ(M(list,3)(list,4,each,&count),1);
    printf("running: %d\n",count);
    for (int i = 0; i < count; ++i) M(each[i],2)(each[i]);
    M(list,2)(list);
    EQ(M(table,4)(table,cookie),0);
    EQ(M(table,4)(table,more),0);
    EQ(M(table,5)(table,both),1);
    // Names to monikers
    int eaten = 0;
    EQ(OLE(CreateBindCtx)(0,&context),0);
    EQ(OLE(MkParseDisplayName)(context,L"clsid:00020906-0000-0000-C000-000000000046:",&eaten,&parsed),0);
    printf("parsed %d\n",eaten);
    CHECK(!show(parsed));
    M(parsed,2)(parsed);
    EQ(OLE(MkParseDisplayName)(context,L"No such thing",&eaten,&parsed),0x800401e4);
    M(context,2)(context);
    M(other,2)(other); M(again,2)(again); M(stream,2)(stream); M(both,2)(both); M(item,2)(item); M(file,2)(file);
    return 0;
}

// A sink that counts what it hears.
static int saves, closes;
static int same(void* self, const Id* id, void** out) {
    *out = !memcmp(id,&unknown,16) || !memcmp(id,&sink_id,16) ? self : 0;
    return *out ? 0 : 0x80004002;
}
static int two(void* self) { (void)self; return 2; }
static void nothing(void* self) { (void)self; }
static void saved(void* self) { (void)self; ++saves; }
static void closed(void* self) { (void)self; ++closes; }
static void* sink_methods[] = {same,two,two,nothing,nothing,nothing,saved,closed};
static void** sink = sink_methods;

static int holders(void) {
    Object *holder = 0, *list = 0;
    int first = 0, second = 0;
    EQ(OLE(CreateOleAdviseHolder)(&holder),0);
    EQ(M(holder,5)(holder,&list),0);
    CHECK(!list);
    EQ(M(holder,3)(holder,&sink,&first),0);
    EQ(M(holder,3)(holder,&sink,&second),0);
    EQ(M(holder,7)(holder),0);
    EQ(M(holder,4)(holder,first),0);
    EQ(M(holder,4)(holder,first),0x80040004);
    EQ(M(holder,8)(holder),0);
    EQ(M(holder,2)(holder),0);
    printf("told: saved %d, closed %d\n",saves,closes);
    EQ(OLE(OleRun)(&sink),0);
    EQ(OLE(OleLockRunning)(&sink,1,0),0);
    return 0;
}

static int classes(void) {
    HMODULE registry = LoadLibraryA("advapi32.dll");
    Id other;
    void* key = 0;
    EQ(OLE(CoTreatAsClass)(&ours,&std_font),0x80040154);
    EQ(((Function)find(registry,"RegCreateKeyA"))((void*)(long long)(int)0x80000000,
        "CLSID\\{5A17C0DE-1234-4321-0102-030405060708}\\Verb\\0",&key),0);
    EQ(((Function)find(registry,"RegSetValueA"))(key,0,1,"&Edit,0,2",9),0);
    ((Function)find(registry,"RegCloseKey"))(key);
    EQ(OLE(CoGetTreatAsClass)(&ours,&other),1);
    EQ(OLE(CoTreatAsClass)(&ours,&std_font),0);
    EQ(OLE(CoGetTreatAsClass)(&ours,&other),0);
    CHECK(!memcmp(&other,&std_font,16));
    Object *font = 0, *verbs = 0;
    EQ(OLE(CoCreateInstance)(&ours,0,1,&font_id,&font),0);
    M(font,2)(font);
    static const Id none;
    EQ(OLE(CoTreatAsClass)(&ours,&none),0);
    EQ(OLE(CoCreateInstance)(&ours,0,1,&font_id,&font),0x80040154);
    struct { int id; wchar_t* name; DWORD flags, attributes; } verb;
    EQ(OLE(OleRegEnumVerbs)(&ours,&verbs),0);
    EQ(M(verbs,3)(verbs,1,&verb,0),0);
    printf("verb %d: %ls, %lu\n",verb.id,verb.name,verb.attributes);
    OLE(CoTaskMemFree)(verb.name);
    EQ(M(verbs,3)(verbs,1,&verb,0),1);
    M(verbs,2)(verbs);
    return 0;
}

static int streams(void) {
    Object* stream = 0;
    char text[16] = "";
    int count = -1;
    unsigned long long at = 0;
    EQ(OLE(CreateStreamOnHGlobal)(0,1,&stream),0);
    EQ(M(stream,4)(stream,"twelve bytes",12,0),0);
    EQ(M(stream,5)(stream,0xffffffff00000003ll,0,&at),0); // the high half does not count
    EQ(M(stream,3)(stream,text,16,&count),0);             // nor does coming short
    printf("read %d: %s\n",count,text);
    EQ(M(stream,5)(stream,(long long)0x80000000,1,&at),0x80030019);
    EQ(at,12);
    EQ(M(stream,5)(stream,0ll,3,&at),0x80030019);
    M(stream,2)(stream);
    return 0;
}

int main(void) {
    ole = LoadLibraryA("ole32.dll");
    automation = LoadLibraryA("oleaut32.dll");
    CHECK(OLE(OleInitialize)(0) == 0);
    const int bad = fonts() || pictures() || monikers() || holders() || classes() || streams();
    OLE(OleUninitialize)();
    return bad;
}
