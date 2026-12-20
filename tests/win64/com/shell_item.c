#include "shell_item.h"

static const W full[]=L"C:\\Library\\Résumé Ω.txt";
static const W leaf[]=L"Résumé Ω.txt";
static const W parent_path[]=L"C:\\Library";
static char overlong[32768];
static const W* const invalid_paths[]={
    L"C:\\Library\\missing",L"C:\\Library\\link\\outside",L"C:\\..\\outside",
    L"C:\\.transmute",L"\\\\server\\share",L"\\\\.\\PhysicalDrive0",L"D:\\foreign"
};

D entry(void) {
    CHECK(!CoInitializeEx(0,0));
    H shell=GetModuleHandleW(L"shell32.dll"),ole=GetModuleHandleW(L"ole32.dll");
    CHECK(shell && ole && GetProcAddress(shell,"SHCreateItemFromParsingName"));
    CHECK(!GetProcAddress(ole,"SHCreateItemFromParsingName") && !GetProcAddress(ole,"ILClone"));
    Allocator* allocator=0;
    CHECK(!CoGetMalloc(1,&allocator));
    Item *item=0,*parent=0,*peer=0;
    CHECK(!SHCreateItemFromParsingName(full,0,&shell_item,(H*)&item) && item);
    H result=(H)1;
    CHECK(item->v->query(item,&unknown_id,&result)==NO_INTERFACE && !result);
    CHECK(!item->v->query(item,&iunknown,&result) && result==item && item->v->release(item)==1);
    CHECK(!item->v->query(item,&shell_item,&result) && result==item && item->v->release(item)==1);
    W* display=0;
    CHECK(!item->v->name(item,0,&display) && equal(display,leaf));
    CHECK(allocator->v->owns(allocator,display)==1);
    CoTaskMemFree(display);
    CHECK(!item->v->name(item,FILE_PATH,&display) && equal(display,full));
    D bytes=0;
    CHECK(WriteFile(GetStdHandle(-11),display,sizeof(full),&bytes,0) && bytes==sizeof(full));
    CoTaskMemFree(display);
    CHECK(FAILED(item->v->name(item,12345,&display)) && !display);
    CHECK(!item->v->name(item,0x80068000,&display) &&
          equal(display,L"file:///C:/Library/R%C3%A9sum%C3%A9%20%CE%A9.txt"));
    CoTaskMemFree(display);
    D attrs=0;
    CHECK(!item->v->attributes(item,FILESYSTEM|STREAM,&attrs) && attrs==(FILESYSTEM|STREAM));
    CHECK(item->v->attributes(item,FILESYSTEM|FOLDER,&attrs)==1 && attrs==FILESYSTEM);
    CHECK(!item->v->parent(item,&parent));
    CHECK(!parent->v->attributes(parent,FILESYSTEM|FOLDER,&attrs) && attrs==(FILESYSTEM|FOLDER));
    CHECK(!parent->v->name(parent,FILE_PATH,&display) && equal(display,parent_path));
    CoTaskMemFree(display);
    CHECK(!SHCreateItemFromRelativeName(parent,L"RÉSUMÉ Ω.TXT",0,&shell_item,(H*)&peer));
    int order=42;
    CHECK(!item->v->compare(item,peer,0x10000000,&order) && !order);
    CHECK(item->v->compare(item,parent,0,&order)==1 && order!=0);
    CHECK(!peer->v->release(peer));
    CHECK(FAILED(SHCreateItemFromRelativeName(parent,L"..\\other.txt",0,&shell_item,(H*)&peer)) && !peer);

    H pidl=0;
    CHECK(!SHGetIDListFromObject(item,&pidl) && pidl && allocator->v->owns(allocator,pidl)==1);
    CHECK(!item->v->release(item));
    D size=ILGetSize(pidl),walked=0;
    CHECK(size>=8 && size<512);
    for (;;) {
        const W length=*(W*)((B*)pidl+walked);
        if (!length) break;
        CHECK(length>=2 && walked+length<=size-2);
        walked+=length;
    }
    CHECK(walked+2==size);
    CHECK(!SHCreateItemFromIDList(pidl,&shell_item,(H*)&item));
    H parsed=0;
    CHECK(!SHParseDisplayName(full,0,&parsed,FILESYSTEM|FOLDER|STREAM,&attrs));
    CHECK(parsed && attrs==(FILESYSTEM|STREAM) && ILIsEqual(pidl,parsed));
    H copy=ILClone(pidl);
    CHECK(copy && copy!=pidl && ILIsEqual(copy,parsed));
    CHECK(allocator->v->owns(allocator,copy)==1);
    H parent_id=ILCreateFromPathA("C:\\Library");
    H drive=ILCreateFromPathW(L"C:\\");
    CHECK(parent_id && drive && ILIsParent(parent_id,copy,1));
    CHECK(ILIsParent(drive,copy,0) && !ILIsParent(drive,copy,1));
    H last=ILFindLastID(copy);
    CHECK(last && last!=copy && (B*)last>(B*)copy && (B*)last<(B*)copy+size);
    H combined=ILCombine(parent_id,last);
    CHECK(combined && ILIsEqual(copy,combined));
    CHECK(ILRemoveLastID(copy) && ILIsEqual(copy,parent_id) && !ILIsEqual(copy,parsed));
    W path[260];
    path[0]=0;
    CHECK(!SHGetPathFromIDListEx(parsed,path,3,0));
    CHECK(SHGetPathFromIDListEx(parsed,path,260,0) && equal(path,full));
    CHECK(SHGetPathFromIDListW(copy,path) && equal(path,parent_path));
    CHECK(!SHGetNameFromIDList(combined,0,&display) && equal(display,leaf));
    CoTaskMemFree(display);
    FileRecord record;
    CHECK(SHGetFileInfoW(parsed,0,&record,sizeof(record),8|0x200|0x800));
    CHECK(equal(record.display,leaf) && (record.attributes&(FILESYSTEM|STREAM))==(FILESYSTEM|STREAM));
    W bad_id[]={3,0,0};
    CHECK(!SHGetPathFromIDListW(bad_id,path));
    CHECK(!ILGetSize((H)1) && !SHGetPathFromIDListW((H)-2,path));
    // Opaque ITEMIDLIST records may be cloned but cannot be treated as
    // usable paths after the private filesystem identifier is overwritten.
    H malformed=ILClone(parsed);
    CHECK(malformed);
    ((W*)malformed)[1]^=1;
    CHECK(!SHGetPathFromIDListW(malformed,path));
    CHECK(FAILED(SHCreateItemFromIDList(malformed,&shell_item,&result)) && !result);
    ILFree(malformed);
    CHECK(FAILED(SHCreateItemFromIDList(bad_id,&shell_item,&result)) && !result);
    CHECK(SHCreateItemFromIDList(parsed,&missing_id,&result)==NO_INTERFACE && !result);
    CHECK(SHCreateItemFromParsingName(full,0,&shell_item,(H*)1)==BAD_POINTER);
    for (D i=0;i<sizeof(invalid_paths)/sizeof(*invalid_paths);++i) {
        result=(H)1;
        CHECK(FAILED(SHCreateItemFromParsingName(invalid_paths[i],0,&shell_item,&result)) && !result);
        CHECK(!ILCreateFromPathW(invalid_paths[i]));
    }
    for (D i=0;i<sizeof(overlong);++i) overlong[i]='z';
    CHECK(!ILCreateFromPathA(overlong));
    ILFree(drive);
    ILFree(parent_id);
    ILFree(combined);
    ILFree(copy);
    CoTaskMemFree(parsed);
    CoTaskMemFree(pidl);
    CHECK(!parent->v->release(parent) && !item->v->release(item));
    allocator->v->release(allocator);
    CoUninitialize();
    return 0;
}
