#include "shell_item.h"

typedef int (*Proc)(H,D,U,U);
typedef struct {
    H owner,root,display,title;
    D flags;
    Proc callback;
    U data;
    int image;
} Browse;
_Static_assert(sizeof(Browse)==64 && __builtin_offsetof(Browse,callback)==40,"Win64 BROWSEINFO");
API H SHBrowseForFolderW(Browse*);
API H SHBrowseForFolderA(Browse*);
API int IsWindow(H);
API U SendMessageW(H,D,U,U);

static const W first[]=L"C:\\Library\\Δοκιμή";
static const W second[]=L"C:\\Library\\Two";
static D initialized, changed, status, phase;
static H remembered, seed;
static const U marker=0x6633442288ull;

static int receive(H hwnd,D message,U parameter,U data) {
    if (!IsWindow(hwnd) || data!=marker) status=1;
    if (message==1) {
        ++initialized;
        if (parameter) status=2;
        if (phase==1) SendMessageW(hwnd,0x467,1,(U)first); // BFFM_SETSELECTIONW
        if (phase==2) SendMessageW(hwnd,0x466,0,(U)seed);  // BFFM_SETSELECTIONA with a PIDL
    } else if (message==2) {
        W path[260];
        if (!SHGetPathFromIDListW((H)parameter,path)) status=3;
        if ((phase==1 && equal(path,first)) || (phase==2 && equal(path,second))) {
            ++changed;
            if (remembered) ILFree(remembered);
            remembered=ILClone((H)parameter);
            if (!remembered) status=4;
        }
    }
    return 0;
}

D entry(void) {
    CHECK(!CoInitializeEx(0,2));
    H library=ILCreateFromPathW(L"C:\\Library");
    seed=ILCreateFromPathW(second);
    CHECK(library && seed);
    W display[260],path[260];
    Browse browse={0,library,display,(H)L"Choose folder",0x11,receive,marker,-1};
    phase=1;
    H pidl=SHBrowseForFolderW(&browse);
    CHECK(pidl && !status && initialized==1 && changed && ILIsEqual(pidl,remembered));
    CHECK(SHGetPathFromIDListW(pidl,path) && equal(path,first) && equal(display,L"Δοκιμή"));
    CHECK(browse.image>=0);
    Allocator* allocator;
    CHECK(!CoGetMalloc(1,&allocator));
    CHECK(allocator->v->owns(allocator,pidl)==1);
    CoTaskMemFree(pidl);
    ILFree(remembered);
    remembered=0;
    phase=2;
    changed=0;
    char narrow[260];
    browse.display=narrow;
    browse.title=(H)"Another folder";
    pidl=SHBrowseForFolderA(&browse);
    CHECK(pidl && !status && initialized==2 && changed && ILIsEqual(pidl,seed) && ILIsEqual(remembered,seed));
    CHECK(narrow[0]=='T' && narrow[1]=='w' && narrow[2]=='o' && !narrow[3]);
    ILFree(remembered);
    ILFree(pidl);

    browse.callback=0;
    browse.display=display;
    browse.title=(H)L"Choose folder";
    CHECK(!SHBrowseForFolderW(&browse)); // explicit cancel
    CHECK(!SHBrowseForFolderW(&browse)); // existing path outside the selected root
    CHECK(!SHBrowseForFolderW(&browse)); // forbidden symlink
    CHECK(!SHBrowseForFolderW(&browse)); // ordinary file
    pidl=SHBrowseForFolderW(&browse);
    CHECK(pidl && ILIsEqual(pidl,seed));
    ILFree(pidl);
    CHECK(!SHBrowseForFolderW(0));
    CHECK(!SHBrowseForFolderW((Browse*)1));
    ILFree(library);
    ILFree(seed);
    allocator->v->release(allocator);
    CoUninitialize();
    D bytes;
    CHECK(WriteFile(GetStdHandle(-11),first,sizeof(first),&bytes,0) && bytes==sizeof(first));
    return 0;
}
