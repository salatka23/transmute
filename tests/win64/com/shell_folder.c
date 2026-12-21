// The desktop, Computer and file system folders, and the item lists they share.
#include "shell_item.h"

typedef struct Folder Folder;
typedef struct { D type,pad; W* text; U rest[32]; } Name; // STRRET, WSTR form
typedef struct Enum Enum;
struct Enum { const struct {
    D (*query)(H,IdRef,H*); D (*retain)(H); D (*release)(H);
    D (*next)(H,D,H*,D*); D (*skip)(H,D); D (*reset)(H); D (*clone)(H,H*);
} *v; };
struct Folder { const struct {
    D (*query)(H,IdRef,H*); D (*retain)(H); D (*release)(H);
    D (*parse)(H,H,H,const W*,D*,H*,D*);
    D (*objects)(H,H,D,Enum**);
    D (*bind)(H,H,H,IdRef,Folder**);
    D (*storage)(H,H,H,IdRef,H*);
    D (*compare)(H,U,H,H);
    D (*view)(H,H,IdRef,H*);
    D (*attributes)(H,D,H*,D*);
    D (*ui)(H,H,D,H*,IdRef,D*,H*);
    D (*name)(H,H,D,Name*);
    D (*rename)(H,H,H,const W*,D,H*);
} *v; };
API D SHGetDesktopFolder(Folder**);
API D SHBindToParent(H,IdRef,Folder**,H*);
API D SHGetFolderLocation(H,int,H,D,H*);
API D DoEnvironmentSubstW(W*,D);
API H ILCloneFirst(H);
API H ILGetNext(H);
API H ILFindChild(H,H);
API H ILAppendID(H,H,int);

static const Id folder_id={0x000214e6,0,0,{0xc0,0,0,0,0,0,0,0x46}};
static const W computer[]=L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}";
static unsigned short size_of(H id) { return *(unsigned short*)id; }
static unsigned char kind(H id) { return ((unsigned char*)id)[2]; }
static int named(Folder* folder,H id,D flags,const W* expected) {
    Name name;
    if (folder->v->name(folder,id,flags,&name) || name.type) return 0;
    const int same=equal(name.text,expected);
    CoTaskMemFree(name.text);
    return same;
}

D entry(void) {
    CHECK(!CoInitializeEx(0,2));
    Folder *desktop,*library,*root,*parent;
    CHECK(!SHGetDesktopFolder(&desktop));

    // An absolute list is Computer, the drive, then one item per component.
    H library_id=ILCreateFromPathW(L"C:\\Library"),file_id=ILCreateFromPathW(L"C:\\Library\\Beta.txt");
    CHECK(library_id && file_id && size_of(library_id)==20 && kind(library_id)==0x1f);
    H drive=ILGetNext(library_id);
    CHECK(drive && kind(drive)==0x2f && kind(ILFindLastID(library_id))==0x31);
    CHECK(!ILGetNext(ILFindLastID(library_id)));
    H child=ILFindChild(library_id,file_id);
    CHECK(child && child==ILFindLastID(file_id) && !ILFindChild(file_id,library_id));
    H grown=ILAppendID(ILClone(library_id),child,1);
    CHECK(grown && ILIsEqual(grown,file_id));
    ILFree(grown);
    H first=ILCloneFirst(library_id);
    CHECK(first && ILGetSize(first)==22);

    // Relative IDs name exactly the child, whatever the folder's depth.
    CHECK(!desktop->v->bind(desktop,library_id,0,&folder_id,&library));
    H relative=0;
    D eaten=0,flags=0;
    CHECK(!library->v->parse(library,0,0,L"Beta.txt",&eaten,&relative,&flags));
    CHECK(eaten==8 && !flags && ILGetSize(relative)==size_of(relative)+2u);
    CHECK(named(library,relative,0x8000,L"C:\\Library\\Beta.txt"));

    // Computer is a namespace folder over the drives.
    CHECK(!desktop->v->parse(desktop,0,0,computer,0,&relative,0) && ILIsEqual(relative,first));
    CHECK(named(desktop,relative,0x8000,computer));
    CHECK(!desktop->v->bind(desktop,relative,0,&folder_id,&root));
    H last;
    H drive_id=ILCreateFromPathW(L"C:\\");
    CHECK(!SHBindToParent(drive_id,&folder_id,&parent,&last) && ILGetSize(last)+20==ILGetSize(drive_id));
    CHECK(named(parent,last,0x8000,L"C:\\") && !root->v->compare(root,0,last,ILGetNext(drive_id)));
    CHECK(parent->v->parse(parent,0,0,L"Library",0,&relative,0)==0x80070057u);
    parent->v->release(parent);

    // One partial batch succeeds; an exhausted enumerator returns S_FALSE.
    Enum* list;
    H ids[8];
    D count=0;
    CHECK(!library->v->objects(library,0,0x60,&list) && !list->v->next(list,8,ids,&count) && count==3);
    CHECK(list->v->next(list,8,ids+3,&count)==1 && !count);
    list->v->release(list);
    // Folders sort first.
    for (D i=0;i<3;++i) for (D j=i+1;j<3;++j)
        if ((short)library->v->compare(library,0,ids[j],ids[i])<0) { H swap=ids[i]; ids[i]=ids[j]; ids[j]=swap; }
    CHECK(named(library,ids[0],0x8001,L"Zeta") && named(library,ids[1],0x8001,L"Alpha.txt"));

    // A file answers more than was asked; a request for nothing gets nothing.
    flags=1;
    CHECK(!library->v->attributes(library,1,ids+1,&flags) && (flags&0x40000105)==0x40000105 && !(flags&FOLDER));
    flags=0;
    CHECK(!library->v->attributes(library,1,ids+1,&flags) && !flags);

    // Display names the desktop refuses, and binding to a file.
    CHECK(desktop->v->parse(desktop,0,0,L"C:Library",0,&relative,0)==0x80070057u);
    CHECK(desktop->v->parse(desktop,0,0,L"missing\\name",0,&relative,0)==0x80070002u);
    CHECK(desktop->v->bind(desktop,file_id,0,&folder_id,&parent)==0x80070002u);

    // Renaming returns the new child ID.
    H renamed=0;
    CHECK(library->v->rename(library,0,child,L"C:\\Gamma.txt",0,0)==0x800704c7u);
    CHECK(!library->v->rename(library,0,child,L"Gamma.txt",0,&renamed));
    CHECK(named(library,renamed,0x8000,L"C:\\Library\\Gamma.txt"));
    CHECK(!ILCreateFromPathW(L"C:\\Library\\Beta.txt"));

    // The desktop's own list is empty and maps to its directory.
    CHECK(!SHGetFolderLocation(0,0,0,0,&relative) && !size_of(relative));
    CHECK(SHGetFolderLocation(0,6,(H)2,0,&relative)==0x80070006u);

    W text[64]=L"%windir%\\x";
    CHECK(DoEnvironmentSubstW(text,64)==(1u<<16|13) && equal(text,L"C:\\Windows\\x"));
    W small[]=L"%windir%\\x";
    CHECK(DoEnvironmentSubstW(small,11)==11 && equal(small,L"%windir%\\x"));

    root->v->release(root);
    library->v->release(library);
    desktop->v->release(desktop);
    CoUninitialize();
    D bytes;
    CHECK(WriteFile(GetStdHandle(-11),"ok",2,&bytes,0) && bytes==2);
    return 0;
}
