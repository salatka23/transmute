#include "ole_clipboard.h"

static const W text[]=L"Clipboard Ω 🚋\r\n";
static const B binary[]={0x54,0,0x68,0x69,0x80,0xff,0x21};
static D custom,refs=1,requests,enumerations,freed,status,mode;
static H pending;
static const Format unicode={13,0,1,-1,1};
static H allocate(const void* data,D bytes) {
    H handle=GlobalAlloc(0x42,bytes);
    B* output=GlobalLock(handle);
    if (!output) return 0;
    for (D i=0;i<bytes;++i) output[i]=((const B*)data)[i];
    GlobalUnlock(handle);
    return handle;
}
static int equal(H handle,const void* bytes,D n) {
    if (!handle || GlobalSize(handle)<n) return 0;
    B* input=GlobalLock(handle);
    if (!input) return 0;
    int match=1;
    for (D i=0;i<n;++i) if (input[i]!=((const B*)bytes)[i]) match=0;
    GlobalUnlock(handle);
    return match;
}
static D write(H handle,D n) {
    D count;
    B* data=GlobalLock(handle);
    int ok=data && WriteFile(GetStdHandle(-11),data,n,&count,0) && count==n;
    if (data) GlobalUnlock(handle);
    return ok;
}
static D query(H self,IdRef id,H* out) {
    if (!same_id(id,&data_id) && !same_id(id,&iunknown)) { *out=0; return NO_INTERFACE; }
    *out=self;
    ++refs;
    return 0;
}
static D retain(H self) { return ++refs; }
static D release(H self) {
    if (OleIsCurrentClipboard(self)==0) status=1;
    return --refs;
}
static D release_medium(H self) {
    if (!pending || GlobalFree(pending)) status=2;
    pending=0;
    ++freed;
    return 0;
}
static const DataV medium_v={.release=release_medium};
static const Data medium_owner={&medium_v};

static D enumerate(H self,D direction,Formats** out) {
    if (direction!=1) return NOT_IMPLEMENTED;
    ++enumerations;
    if (mode==3) return NOT_IMPLEMENTED;
    if (mode==4 && OleSetClipboard(0)) status=7;
    Format list[2]={unicode,{(W)custom,0,1,-1,1}};
    return SHCreateStdEnumFmtEtc(2,list,out);
}
static D get(H self,const Format* format,Medium* medium) {
    ++requests;
    if (OleIsCurrentClipboard(self)!=0 || refs<2 || CountClipboardFormats()!=5) status=3;
    if (format->aspect!=1 || format->index!=-1 || format->media!=1 || format->target) status=4;
    if (mode==1) return DV_FORMAT;
    if (mode==2 && (GetClipboardData(format->format) || !EmptyClipboard() || refs<2)) status=5;
    medium->medium=1;
    if (format->format==13) {
        medium->handle=allocate(text,sizeof(text));
        medium->release=0;
    } else if (format->format==custom) {
        if (pending) status=6;
        medium->handle=pending=allocate(binary,sizeof(binary));
        medium->release=(H)&medium_owner;
    } else return DV_FORMAT;
    return 0;
}
static const DataV source_v={.query=query,.retain=retain,.release=release,.get=get,.enumerate=enumerate};
static Data source={&source_v};

API H CreateThread(H,U,D(*)(H),H,D,D*);
API int GetExitCodeThread(H,D*);
API int CloseHandle(H);
API D WaitForSingleObject(H,D);

static D reader(H flushed) {
    Data* value=0;
    Medium result={0};
    CHECK(!OleInitialize(0) && !OleGetClipboard(&value) && value);
    CHECK(!value->v->available(value,&unicode));
    D hr=value->v->get(value,&unicode,&result);
    if (flushed) {
        CHECK(!hr && equal(result.handle,text,sizeof(text)));
        ReleaseStgMedium(&result);
    } else {
        // A delayed STA provider has no cross-apartment proxy yet. Never
        // invoke the original guest's callbacks on an unrelated stack.
        CHECK(hr==0x8001010eu && !result.handle);
        CHECK(OleFlushClipboard()==0x8001010eu && OleSetClipboard(0)==0x8001010eu);
    }
    CHECK(!value->v->release(value));
    OleUninitialize();
    return 0;
}
static D from_apartment(H flushed) {
    H thread=CreateThread(0,0,reader,flushed,0,0);
    D code;
    CHECK(thread && !WaitForSingleObject(thread,5000) && GetExitCodeThread(thread,&code) && CloseHandle(thread));
    return code;
}

D entry(void) {
    Data* data=(Data*)1;
    CHECK(OleGetClipboard(&data)==NO_INIT && !data);
    CHECK(OleSetClipboard(&source)==NO_INIT && refs==1);
    CHECK(!OleInitialize(0));
    // SHCreateStdEnumFmtEtc copies the counted target-device bytes, then
    // hands Next's caller an independent task allocation on every read.
    W device[]={16,0,12,0,0,0,'X',0};
    Format target={13,device,2,7,5},record;
    Formats* owned=0;
    CHECK(!SHCreateStdEnumFmtEtc(1,&target,&owned) && owned);
    device[6]='Y'; target.format=99;
    CHECK(owned->v->next(owned,1,(Format*)1,0)==BAD_POINTER);
    CHECK(!owned->v->next(owned,1,&record,0) && record.format==13 && record.aspect==2);
    CHECK(record.index==7 && record.media==5 && record.target && record.target!=device);
    CHECK(((W*)record.target)[6]=='X');
    CoTaskMemFree(record.target);
    CHECK(!owned->v->release(owned));
    device[0]=10;
    CHECK(SHCreateStdEnumFmtEtc(1,&target,&owned)==0x80040065u && !owned);
    H ole=GetModuleHandleW(L"ole32.dll"),shell=GetModuleHandleW(L"shell32.dll");
    CHECK(ole && shell && GetProcAddress(ole,"OleGetClipboard") && !GetProcAddress(shell,"OleSetClipboard"));
    CHECK(GetProcAddress(shell,"SHCreateStdEnumFmtEtc") && !GetProcAddress(ole,"SHCreateStdEnumFmtEtc"));
    custom=RegisterClipboardFormatW(L"Transmute.Clipboard");
    CHECK(custom>=0xc000);
    const Format blob={(W)custom,0,1,-1,1};
    CHECK(OpenClipboard(0) && OleSetClipboard(&source)==CANT_OPEN && CloseClipboard());
    CHECK(refs==1);
    D before=GetClipboardSequenceNumber();
    CHECK(!OleSetClipboard(&source) && refs==2 && !requests && enumerations==1);
    CHECK(!from_apartment(0) && refs==2 && !requests);
    CHECK(!OleIsCurrentClipboard(&source) && GetClipboardSequenceNumber()!=before);
    // The system adds CF_LOCALE, CF_TEXT and CF_OEMTEXT to Unicode text.
    CHECK(CountClipboardFormats()==5 && IsClipboardFormatAvailable(13) && IsClipboardFormatAvailable(custom));
    CHECK(IsClipboardFormatAvailable(1) && IsClipboardFormatAvailable(7) && IsClipboardFormatAvailable(16));
    CHECK(!OleGetClipboard(&data) && data && !requests);
    H alias=0;
    CHECK(!data->v->query(data,&data_id,&alias) && alias==data && data->v->release(data)==1);
    CHECK(data->v->query(data,&unknown_id,&alias)==NO_INTERFACE && !alias);
    CHECK(!data->v->available(data,&unicode) && !data->v->available(data,&blob));
    Format invalid=unicode;
    invalid.aspect=2;
    CHECK(data->v->available(data,&invalid)==DV_ASPECT);
    invalid=unicode; invalid.index=0;
    CHECK(data->v->available(data,&invalid)==DV_INDEX);
    invalid=unicode; invalid.media=4;
    CHECK(data->v->available(data,&invalid)==DV_MEDIUM);
    invalid=unicode; invalid.format=0xbfff;
    CHECK(data->v->available(data,&invalid)==DV_FORMAT && !requests);
    Formats* cursor=0;
    CHECK(data->v->enumerate(data,2,&cursor)==NOT_IMPLEMENTED && !cursor);
    CHECK(!data->v->enumerate(data,1,&cursor) && cursor);
    CHECK(!cursor->v->query(cursor,&formats_id,&alias) && alias==cursor && cursor->v->release(cursor)==1);
    Format records[3];
    CHECK(!cursor->v->next(cursor,1,records,0) && records[0].format==13);
    Formats* clone;
    CHECK(!cursor->v->clone(cursor,&clone) && !cursor->v->reset(cursor));
    CHECK(!cursor->v->skip(cursor,5) && cursor->v->skip(cursor,1)==1);
    CHECK(!cursor->v->release(cursor));
    D read=0;
    CHECK(!clone->v->next(clone,3,records,&read) && read==3 && records[0].format==custom);
    CHECK(!clone->v->release(clone) && !requests);

    CHECK(OpenClipboard(0));
    H system=GetClipboardData(13);
    CHECK(equal(system,text,sizeof(text)) && requests==1 && !status);
    CHECK(GetClipboardData(13)==system && requests==1 && CloseClipboard());
    Medium small={1,allocate(binary,sizeof(binary)),0};
    CHECK(data->v->get_here(data,&unicode,&small)==0x80030070u && equal(small.handle,binary,sizeof(binary)));
    ReleaseStgMedium(&small);
    Medium caller={1,GlobalAlloc(0x42,sizeof(text)),0};
    H original=caller.handle;
    CHECK(!data->v->get_here(data,&unicode,&caller) && caller.handle==original && !caller.release);
    CHECK(equal(caller.handle,text,sizeof(text)) && requests==1);
    ReleaseStgMedium(&caller);
    Medium out={0};
    CHECK(!data->v->get(data,&unicode,&out) && out.medium==1 && out.handle!=system && !out.release);
    CHECK(equal(out.handle,text,sizeof(text)) && write(out.handle,sizeof(text)));
    ReleaseStgMedium(&out);
    CHECK(!out.medium && requests==1);
    CHECK(!OleFlushClipboard() && requests==2 && refs==1 && freed==1 && !pending && !status);
    CHECK(!from_apartment((H)1) && refs==1 && requests==2);
    CHECK(OleIsCurrentClipboard(&source)==1);
    CHECK(!data->v->get(data,&blob,&out) && equal(out.handle,binary,sizeof(binary)));
    CHECK(write(out.handle,sizeof(binary)));
    H copy=OleDuplicateData(out.handle,(W)custom,0);
    CHECK(copy!=out.handle && equal(copy,binary,sizeof(binary)));
    ReleaseStgMedium(&out);
    CHECK(!GlobalFree(copy) && !data->v->release(data));

    H window=CreateWindowExW(0,L"Static",0,0x80000000,0,0,8,8,0,0,GetModuleHandleW(0),0);
    CHECK(window && OpenClipboard(window) && EmptyClipboard());
    H raw=allocate(binary,sizeof(binary));
    CHECK(SetClipboardData(custom,raw)==raw && CloseClipboard());
    CHECK(!OleGetClipboard(&data) && data && !data->v->available(data,&blob));
    CHECK(data->v->available(data,&unicode)==DV_FORMAT);
    CHECK(!data->v->get(data,&blob,&out) && out.handle!=raw && equal(out.handle,binary,sizeof(binary)));
    ReleaseStgMedium(&out);
    mode=3;
    CHECK(OleSetClipboard(&source)==NOT_IMPLEMENTED && refs==1 && CountClipboardFormats()==1);
    CHECK(!data->v->get(data,&blob,&out) && equal(out.handle,binary,sizeof(binary)));
    ReleaseStgMedium(&out);
    CHECK(!OleSetClipboard(0) && !CountClipboardFormats() && !GlobalLock(raw));
    CHECK(data->v->get(data,&blob,&out)==DV_FORMAT && !data->v->release(data));
    // A clipboard change from inside enumeration wins over the obsolete
    // in-progress publication and releases its temporary source reference.
    mode=4;
    CHECK(OleSetClipboard(&source)==0x800401d2u && refs==1 && !CountClipboardFormats());
    CHECK(DestroyWindow(window));

    // A failed renderer must not publish bytes. Replacing the clipboard
    // inside GetData must defer the last source Release until it returns.
    mode=1;
    CHECK(!OleSetClipboard(&source) && refs==2);
    CHECK(OpenClipboard(0) && !GetClipboardData(13) && CloseClipboard() && refs==2);
    mode=2;
    CHECK(OpenClipboard(0) && !GetClipboardData(custom) && CloseClipboard());
    CHECK(!CountClipboardFormats() && refs==1 && !pending && freed==2 && !status);
    mode=0;
    CHECK(CoInitializeEx(0,2)==1);
    CHECK(!OleSetClipboard(&source) && refs==2);
    OleUninitialize();
    CHECK(refs==1 && !status);
    CHECK(OleSetClipboard(&source)==NO_INIT && !CountClipboardFormats());
    CoUninitialize();
    return 0;
}
