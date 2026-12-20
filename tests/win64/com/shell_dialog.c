#include "shell_item.h"

typedef struct Dialog Dialog;
typedef struct Array Array;
typedef struct Enumerator Enumerator;
typedef struct { const W *name,*pattern; } Filter;
typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    D (*show)(H,H);
    D (*types)(H,D,const Filter*);
    D (*set_index)(H,D);
    D (*index)(H,D*);
    D (*advise)(H,H,D*);
    D (*unadvise)(H,D);
    D (*set_options)(H,D);
    D (*options)(H,D*);
    D (*set_default_folder)(H,Item*);
    D (*set_folder)(H,Item*);
    D (*folder)(H,Item**);
    D (*selection)(H,Item**);
    D (*set_name)(H,const W*);
    D (*name)(H,W**);
    D (*title)(H,const W*);
    D (*ok)(H,const W*);
    D (*label)(H,const W*);
    D (*result)(H,Item**);
    D (*place)(H,Item*,D);
    D (*extension)(H,const W*);
    D (*close)(H,D);
    H guid,clear,filter;
    D (*results)(H,Array**);
    D (*selected)(H,Array**);
} DialogV;
struct Dialog { const DialogV* v; };
typedef struct {
    H unknown[2];
    D (*release)(H);
    H handlers[3];
    D (*attributes)(H,D,D,D*);
    D (*count)(H,D*);
    D (*at)(H,D,Item**);
    D (*enumerate)(H,Enumerator**);
} ArrayV;
struct Array { const ArrayV* v; };
typedef struct {
    H unknown[2];
    D (*release)(H);
    D (*next)(H,D,Item**,D*);
    D (*skip)(H,D);
    D (*reset)(H);
    D (*clone)(H,Enumerator**);
} EnumeratorV;
struct Enumerator { const EnumeratorV* v; };
typedef struct {
    D (*query)(H,IdRef,H*);
    D (*retain)(H);
    D (*release)(H);
    D (*accept)(H,Dialog*);
    D (*changing)(H,Dialog*,Item*);
    D (*changed)(H,Dialog*);
    D (*selected)(H,Dialog*);
    H share;
    D (*type)(H,Dialog*);
    H overwrite;
} EventsV;

_Static_assert(__builtin_offsetof(DialogV,result)==160 && __builtin_offsetof(DialogV,results)==216 &&
               __builtin_offsetof(ArrayV,count)==56 && __builtin_offsetof(EventsV,accept)==24,"dialog ABI");
static const Id open_class={0xdc1c5a9c,0xe88a,0x4dde,{0xa5,0xa1,0x60,0xf8,0x2a,0x20,0xae,0xf7}};
static const Id save_class={0xc0b4e2f3,0xba21,0x4773,{0x8d,0xba,0x33,0x5e,0xc9,0x46,0xeb,0x8b}};
static const Id open_id={0xd57c7288,0xd4ad,0x4768,{0xbe,0x02,0x9d,0x96,0x95,0x32,0xd9,0x60}};
static const Id save_id={0x84bccd23,0x5fde,0x4cdb,{0xae,0xa4,0xaf,0x64,0xb8,0x3d,0x78,0xab}};
static const Id dialog_id={0x42f85136,0xdb7e,0x439c,{0x85,0xf1,0xe4,0x07,0x5d,0x13,0x5f,0xc8}};
static const Id events_id={0x973510db,0x7d7f,0x452b,{0x89,0x75,0x74,0xa8,0x58,0x28,0xd3,0x54}};
static const W root[]=L"C:\\Library";
static const W chosen[]=L"C:\\Library\\Résumé Ω.txt";
static const W second[]=L"C:\\Library\\two words.txt";
static const Filter filters[]={{L"Text files",L"*.txt"},{L"All files",L"*.*"}};
static D refs=1, cookie, accepted, changing, changed, selected, status, exit_mode;
static int is_path(Item* item,const W* expected) {
    W* path=0;
    if (!item || item->v->name(item,FILE_PATH,&path)) return 0;
    int ok=equal(path,expected);
    CoTaskMemFree(path);
    return ok;
}
static D query(H self,IdRef id,H* out) {
    if (!same_id(id,&events_id) && !same_id(id,&iunknown)) { *out=0; return NO_INTERFACE; }
    *out=self;
    ++refs;
    return 0;
}
static D retain(H self) { return ++refs; }
static D release(H self) { return --refs; }
static D on_changing(H self,Dialog* dialog,Item* item) {
    if (!is_path(item,root)) status=1;
    ++changing;
    return 0;
}
static D on_changed(H self,Dialog* dialog) {
    Item* item=0;
    if (dialog->v->folder(dialog,&item) || !is_path(item,root)) status=2;
    if (item) item->v->release(item);
    ++changed;
    return 0;
}
static D on_selection(H self,Dialog* dialog) {
    Item* item=0;
    if (dialog->v->selection(dialog,&item) || !item) status=3;
    if (item) item->v->release(item);
    ++selected;
    if (exit_mode==1 && dialog->v->close(dialog,0x800704c7)) status=6;
    if (exit_mode==2 && dialog->v->release(dialog)) status=7;
    return 0;
}
static D on_type(H self,Dialog* dialog) { return 0; }
static D on_accept(H self,Dialog* dialog) {
    Item* item=0;
    ++accepted;
    if (dialog->v->result(dialog,&item) || !is_path(item,accepted==1 ? L"C:\\Library\\veto.txt" : chosen)) status=4;
    if (item) item->v->release(item);
    if (accepted==1) return 1; // S_FALSE, keep the dialog open
    if (dialog->v->unadvise(dialog,cookie)) status=5; // revoke during callback
    return 0;
}
static const EventsV events_v={query,retain,release,on_accept,on_changing,on_changed,on_selection,0,on_type,0};
static const EventsV* events=&events_v;

D entry(void) {
    CHECK(!CoInitializeEx(0,2));
    Dialog* dialog=0;
    CHECK(!CoCreateInstance(&open_class,0,1,&open_id,(H*)&dialog) && dialog);
    const DialogV* v=dialog->v;
    H alias=0;
    CHECK(!v->query(dialog,&dialog_id,&alias) && alias==dialog && v->release(dialog)==1);
    CHECK(v->query(dialog,&save_id,&alias)==NO_INTERFACE && !alias);
    D options=0;
    CHECK(!v->options(dialog,&options) && options==0x1808);
    CHECK(FAILED(v->set_options(dialog,options|0xc0)));
    Item *folder=0,*item=(Item*)1;
    CHECK(FAILED(v->result(dialog,&item)) && !item);
    CHECK(!SHCreateItemFromParsingName(root,0,&shell_item,(H*)&folder));
    CHECK(!v->set_folder(dialog,folder) && !v->place(dialog,folder,0));
    CHECK(!v->folder(dialog,&item) && is_path(item,root));
    item->v->release(item);
    CHECK(!v->types(dialog,2,filters));
    CHECK(FAILED(v->types(dialog,2,filters)));
    D index=0;
    CHECK(!v->index(dialog,&index) && index==1);
    CHECK(!v->set_index(dialog,2) && !v->index(dialog,&index) && index==2);
    CHECK(FAILED(v->set_index(dialog,3)));
    CHECK(!v->title(dialog,L"Read file") && !v->ok(dialog,L"Read") && !v->label(dialog,L"Document"));
    CHECK(!v->set_name(dialog,L"suggestion.txt"));
    W* suggestion=0;
    CHECK(!v->name(dialog,&suggestion) && equal(suggestion,L"suggestion.txt"));
    CoTaskMemFree(suggestion);
    CHECK(!v->advise(dialog,(H)&events,&cookie) && cookie && refs==2);
    CHECK(!v->show(dialog,0));
    CHECK(!status && refs==1 && accepted==2 && changed && changing && selected>=2);
    CHECK(FAILED(v->unadvise(dialog,cookie)));
    CHECK(!v->result(dialog,&item) && is_path(item,chosen));
    CHECK(!v->release(dialog));
    CHECK(is_path(item,chosen));
    item->v->release(item);

    CHECK(!CoCreateInstance(&open_class,0,1,&open_id,(H*)&dialog));
    v=dialog->v;
    CHECK(!v->set_default_folder(dialog,folder));
    CHECK(!v->set_options(dialog,options|0x200));
    CHECK(!v->show(dialog,0));
    CHECK(FAILED(v->result(dialog,&item)) && !item);
    Array* results=0;
    CHECK(!v->results(dialog,&results) && results);
    CHECK(!v->release(dialog));
    D count=0,attrs=0;
    CHECK(!results->v->count(results,&count) && count==2);
    CHECK(!results->v->attributes(results,1,FILESYSTEM|STREAM,&attrs) && attrs==(FILESYSTEM|STREAM));
    CHECK(FAILED(results->v->at(results,2,&item)) && !item);
    CHECK(!results->v->at(results,1,&item) && is_path(item,second));
    item->v->release(item);
    Enumerator *cursor=0,*clone=0;
    CHECK(!results->v->enumerate(results,&cursor) && cursor);
    CHECK(!results->v->release(results));
    CHECK(cursor->v->next(cursor,1,(Item**)1,&count)==BAD_POINTER && !count);
    CHECK(!cursor->v->next(cursor,1,&item,0) && is_path(item,chosen));
    item->v->release(item);
    CHECK(!cursor->v->clone(cursor,&clone));
    CHECK(!cursor->v->reset(cursor));
    CHECK(!cursor->v->skip(cursor,2) && cursor->v->skip(cursor,1)==1);
    CHECK(!cursor->v->release(cursor));
    Item* fetched[2]={0};
    CHECK(clone->v->next(clone,2,fetched,&count)==1 && count==1 && is_path(fetched[0],second));
    fetched[0]->v->release(fetched[0]);
    CHECK(!clone->v->release(clone));

    CHECK(!CoCreateInstance(&open_class,0,1,&open_id,(H*)&dialog));
    v=dialog->v;
    CHECK(!v->set_options(dialog,options|0x60) && !v->set_folder(dialog,folder));
    CHECK(FAILED(v->types(dialog,2,filters)));
    CHECK(!v->show(dialog,0) && !v->result(dialog,&item) && is_path(item,L"C:\\Library\\Nested"));
    item->v->release(item);
    CHECK(v->show(dialog,0)==0x800704c7 && FAILED(v->result(dialog,&item)) && !item);
    CHECK(!v->release(dialog));

    CHECK(!CoCreateInstance(&save_class,0,1,&save_id,(H*)&dialog));
    v=dialog->v;
    CHECK(!v->options(dialog,&options) && options==0x880a);
    CHECK(!v->set_folder(dialog,folder) && !v->extension(dialog,L"txt"));
    CHECK(!v->show(dialog,0));
    CHECK(!v->result(dialog,&item) && is_path(item,L"C:\\Library\\new Ω.txt"));
    item->v->release(item);
    CHECK(!v->show(dialog,0) && !v->result(dialog,&item) && is_path(item,chosen));
    item->v->release(item);
    CHECK(FAILED(v->show(dialog,0)) && FAILED(v->result(dialog,&item)) && !item);
    CHECK(FAILED(v->show(dialog,0)) && FAILED(v->result(dialog,&item)) && !item);
    CHECK(!v->release(dialog));
    // Both Close and a reentrant final Release must abort selection and
    // release the subscribed event sink exactly once.
    for (exit_mode=1;exit_mode<=2;++exit_mode) {
        CHECK(!CoCreateInstance(&open_class,0,1,&open_id,(H*)&dialog));
        v=dialog->v;
        CHECK(!v->set_folder(dialog,folder) && !v->advise(dialog,(H)&events,&cookie));
        CHECK(v->show(dialog,0)==0x800704c7);
        if (exit_mode==1) {
            CHECK(FAILED(v->result(dialog,&item)) && !item);
            CHECK(!v->release(dialog));
        }
        CHECK(!status && refs==1 && accepted==2);
    }
    CHECK(!folder->v->release(folder));
    CoUninitialize();
    static const char message[]="open veto multi folder cancel save overwrite denied\n";
    D bytes;
    CHECK(WriteFile(GetStdHandle(-11),message,sizeof(message)-1,&bytes,0) && bytes==sizeof(message)-1);
    return 0;
}
