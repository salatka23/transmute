#include "operations.h"

static const W original[]=L"C:\\work\\input.bin";
static const W dest[]=L"C:\\out";
static const W copied[]=L"C:\\out\\δοκιμή-🚋.bin";
static Operations* op;
static Sink observer,individual;
static D cookie,starts,finishes,progress,last_result,mode,error;
static Item* received;
static D matches(Item* item,const W* expected) {
    W* name=0;
    if (!item || item->v->name(item,FILE_PATH,&name)) return 0;
    D ok=equal(name,expected);
    CoTaskMemFree(name);
    return ok;
}
static D retain(H self) { return ++((Sink*)self)->refs; }
static D release(H self) { return --((Sink*)self)->refs; }
static D query(H self,IdRef id,H* out) {
    *out=0;
    if (!same_id(id,&sink_id) && !same_id(id,&iunknown)) return NO_INTERFACE;
    *out=self;
    retain(self);
    return 0;
}
static D start(H self) {
    if (self!=&observer || observer.refs<2) error=1;
    ++starts;
    return 0;
}
static D finish(H self,D hr) {
    if (self!=&observer || observer.refs<2) error=2;
    ++finishes;
    last_result=hr;
    return 0;
}
static D update(H self,D total,D done) {
    if (self!=&observer || done>total) error=3;
    ++progress;
    return 0;
}
static D before(H self) {
    Sink* sink=self;
    if (sink->refs<2) error=4;
    ++sink->pre;
    int aborted=1;
    if (op->v->aborted(op,&aborted) || aborted || !FAILED(op->v->perform(op))) error=5;
    return 0;
}
static D after(H self,D hr,Item* item,const W* path) {
    Sink* sink=self;
    ++sink->post;
    if (sink->refs<2 || hr || (path ? !matches(item,path) : item!=0)) error=6;
    return 0;
}
static D pre_copy(H self,D flags,Item* item,Item* folder,const W* name) {
    if (!matches(item,original) || !matches(folder,dest) || !name) error=7;
    before(self);
    if (mode==1) return E_ABORT;
    if (mode==4 && op->v->release(op)) error=16;
    if (mode==3 && self==&observer) {
        if (op->v->unadvise(op,cookie) || observer.refs<2) error=8;
    }
    return 0;
}
static D post_copy(H self,D flags,Item* item,Item* folder,const W* name,D hr,Item* next) {
    if (mode==2) {
        if (hr!=SHARING || next) error=9;
        ++((Sink*)self)->post;
        return 0;
    }
    if (mode==4) return after(self,hr,next,L"C:\\out\\retired.bin");
    if (mode || !equal(name,L"δοκιμή-🚋.bin")) error=10;
    if (self==&observer && next) {
        next->v->retain(next);
        received=next;
    }
    return after(self,hr,next,copied);
}
static D pre_move(H self,D flags,Item* item,Item* folder,const W* name) {
    if (!matches(item,L"C:\\work\\move.txt") || !matches(folder,dest) || !equal(name,L"moved.txt")) error=11;
    return before(self);
}
static D post_move(H self,D flags,Item* item,Item* folder,const W* name,D hr,Item* next) {
    return after(self,hr,next,L"C:\\out\\moved.txt");
}
static D pre_rename(H self,D flags,Item* item,const W* name) {
    if (!matches(item,L"C:\\work\\old.txt") || !equal(name,L"rénommé.txt")) error=12;
    return before(self);
}
static D post_rename(H self,D flags,Item* item,const W* name,D hr,Item* next) {
    return after(self,hr,next,L"C:\\work\\rénommé.txt");
}
static D pre_remove(H self,D flags,Item* item) {
    if (!matches(item,L"C:\\work\\obsolete.tmp")) error=13;
    return before(self);
}
static D post_remove(H self,D flags,Item* item,D hr,Item* next) {
    return after(self,hr,next,0);
}
static D pre_new(H self,D flags,Item* folder,const W* name) {
    if (!matches(folder,dest) || !name) error=14;
    return before(self);
}
static D post_new(H self,D flags,Item* folder,const W* name,const W* templ,D attributes,D hr,Item* next) {
    if (templ || (attributes!=0x10 && attributes!=0x80)) error=15;
    return after(self,hr,next,attributes==0x10 ? L"C:\\out\\nested" : L"C:\\out\\empty.bin");
}
static const SinkV methods={query,retain,release,start,finish,pre_rename,post_rename,pre_move,post_move,
                            pre_copy,post_copy,pre_remove,post_remove,pre_new,post_new,update,0,0,0};
static D item(const W* name,Item** out) { return SHCreateItemFromParsingName(name,0,&shell_item,(H*)out); }

D entry(void) {
    CHECK(!CoInitializeEx(0,2));
    CHECK(!CoCreateInstance(&operation_class,0,1,&operation_id,(H*)&op) && op);
    const OperationV* v=op->v;
    H alias=0;
    CHECK(!v->query(op,&operation_id,&alias) && alias==op && v->release(op)==1);
    CHECK(v->query(op,&unknown_id,&alias)==NO_INTERFACE && !alias);
    int aborted=1;
    CHECK(!v->aborted(op,&aborted) && !aborted);
    CHECK(FAILED(v->aborted(op,(int*)1)));
    CHECK(!v->flags(op,QUIET) && !v->owner(op,0) && !v->message(op,L"Batch operation"));
    observer.v=individual.v=&methods;
    observer.refs=individual.refs=1;
    CHECK(!v->advise(op,&observer,&cookie) && cookie && observer.refs==2);
    CHECK(FAILED(v->unadvise(op,cookie+100)) && observer.refs==2);
    Item *source=0,*folder=0,*moving=0,*changing=0,*old=0;
    CHECK(!item(original,&source) && !item(dest,&folder));
    CHECK(!item(L"C:\\work\\move.txt",&moving) && !item(L"C:\\work\\old.txt",&changing));
    CHECK(!item(L"C:\\work\\obsolete.tmp",&old));
    CHECK(FAILED(v->copy(op,source,folder,L"..\\escape.bin",0)));
    CHECK(FAILED(v->rename(op,source,L"C:\\escape.bin",0)));
    CHECK(FAILED(v->create(op,folder,0x80,L"..",0,0)));
    CHECK(!v->copy(op,source,folder,L"δοκιμή-🚋.bin",&individual));
    CHECK(!v->move(op,moving,folder,L"moved.txt",0));
    CHECK(!v->rename(op,changing,L"rénommé.txt",0) && !v->remove(op,old,0));
    CHECK(!v->create(op,folder,0x10,L"nested",0,0));
    CHECK(!v->create(op,folder,0x80,L"empty.bin",0,0));
    CHECK(!starts && !observer.pre && !individual.pre && individual.refs==2);
    CHECK(moving->v->release(moving) && changing->v->release(changing) && old->v->release(old));
    CHECK(!v->perform(op) && !error && !v->aborted(op,&aborted) && !aborted);
    CHECK(starts==1 && finishes==1 && !last_result && progress && observer.pre==6 && observer.post==6);
    CHECK(individual.refs==1 && individual.pre==1 && individual.post==1);
    CHECK(received && matches(received,copied));
    W* name=0; D bytes;
    CHECK(!received->v->name(received,FILE_PATH,&name));
    CHECK(WriteFile(GetStdHandle(-11),name,sizeof(copied),&bytes,0) && bytes==sizeof(copied));
    CoTaskMemFree(name);
    CHECK(!received->v->release(received));

    // Veto before the first copy, including all later queued operations.
    mode=1;
    CHECK(!v->copy(op,source,folder,L"vetoed.bin",0));
    CHECK(!v->create(op,folder,0x80,L"must-not-exist",0,0));
    CHECK(v->perform(op)==E_ABORT && !v->aborted(op,&aborted) && aborted);
    CHECK(!error && finishes==2 && last_result==E_ABORT && observer.pre==7 && observer.post==6);

    // Check an operation-time sharing conflict, distinct from queueing.
    mode=2;
    H exclusive=0;
    CHECK(!v->copy(op,source,folder,L"busy.bin",0));
    CHECK(!SHCreateStreamOnFileW(original,0x10,&exclusive) && exclusive);
    CHECK(v->perform(op)==SHARING && !v->aborted(op,&aborted) && aborted);
    CHECK(!((Item*)exclusive)->v->release(exclusive));
    CHECK(!error && finishes==3 && last_result==SHARING && observer.pre==8 && observer.post==7);

    mode=3;
    CHECK(!v->copy(op,source,folder,L"after.bin",0));
    CHECK(!v->perform(op) && !error && !v->aborted(op,&aborted) && !aborted);
    CHECK(observer.refs==1 && observer.pre==9 && observer.post==7 && finishes==3);
    CHECK(!v->copy(op,source,folder,L"unperformed.bin",&individual) && individual.refs==2);
    CHECK(!v->release(op) && individual.refs==1 && individual.pre==1);

    // The operation may lose its final caller ref during a progress hook.
    mode=4;
    CHECK(!CoCreateInstance(&operation_class,0,1,&operation_id,(H*)&op));
    v=op->v;
    CHECK(!v->flags(op,QUIET) && !v->copy(op,source,folder,L"retired.bin",&individual));
    CHECK(!v->perform(op) && !error && individual.refs==1 && individual.pre==2 && individual.post==2);
    CHECK(!source->v->release(source) && !folder->v->release(folder));
    CoUninitialize();
    return 0;
}
