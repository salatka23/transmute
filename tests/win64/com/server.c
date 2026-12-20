#include "activation.h"

typedef struct { const FactoryTable* v; D refs; D inner; } Class;
typedef struct { const SampleTable* v; D refs; D factor; D bias; } Instance;
static D attached,objects,locks,probe;
static H revoke;
API int VirtualProtect(H,U,D,D*);
EXPORT void RevokeOutput(H page) { revoke=page; }
EXPORT D LiveObjects(void) { return objects; }

static D retain(H self) { return ++((Instance*)self)->refs; }
static D release(H self) {
    D count=--((Instance*)self)->refs;
    if (!count) { --objects; CoTaskMemFree(self); }
    return count;
}
static D query(H self,IdRef iid,H *out) {
    if (!out) return BAD_POINTER;
    *out=0;
    if (!same_id(iid,&iunknown) && !same_id(iid,&service_id)) return NO_INTERFACE;
    *out=self;
    retain(self);
    return 0;
}
static D compute(H self,D value) {
    Instance* instance=self;
    return instance->factor*value+instance->bias;
}
static const SampleTable sample_table={query,retain,release,compute};

static D factory_retain(H self) { return ++((Class*)self)->refs; }
static D factory_release(H self) { return --((Class*)self)->refs; }
static D factory_query(H self,IdRef iid,H *out) {
    if (!out) return BAD_POINTER;
    *out=0;
    if (!same_id(iid,&iunknown) && !same_id(iid,&ifactory)) return NO_INTERFACE;
    *out=self;
    factory_retain(self);
    return 0;
}
static D factory_create(H self,H outer,IdRef iid,H *out) {
    Class* factory=self;
    if (!out) return BAD_POINTER;
    *out=0;
    if (outer) return NO_AGGREGATION;
    D bias=1;
    if (!factory->inner) {
        H value=0;
        // Nested activation of a different class in this same module.
        D hr=CoCreateInstance(&inner_id,0,1,&service_id,&value);
        if (hr) return hr;
        Sample *inner=value;
        bias=inner->v->compute(inner,5);
        if (inner->v->release(inner)) return 0x8000ffff;
        CoFreeUnusedLibrariesEx(0,0);
    }
    Instance* object=CoTaskMemAlloc(sizeof(Instance));
    if (!object) return 0x8007000e;
    ++objects;
    object->v=&sample_table;
    object->refs=1;
    object->factor=factory->inner ? 3 : 5;
    object->bias=bias;
    D hr=query(object,iid,out);
    release(object);
    if (!factory->inner && revoke) {
        D previous;
        if (!VirtualProtect(revoke,4096,1,&previous)) return 0x8000ffff;
        revoke=0;
    }
    return hr;
}
static D factory_lock(H self,int on) {
    (void)self;
    if (!on && !locks) return 0x8000ffff;
    if (on) ++locks;
    else --locks;
    return 0;
}
static const FactoryTable factory_table={factory_query,factory_retain,factory_release,factory_create,factory_lock};
static Class outer_class={&factory_table,0,0},inner_class={&factory_table,0,1};

EXPORT D DllGetClassObject(IdRef clsid,IdRef iid,H *out) {
    if (!out) return BAD_POINTER;
    *out=0;
    if (attached!=1) return 0x8000ffff;
    if (same_id(clsid,&outer_id)) return factory_query(&outer_class,iid,out);
    if (same_id(clsid,&inner_id)) return factory_query(&inner_class,iid,out);
    return NO_CLASS;
}

EXPORT D DllCanUnloadNow(void) {
    if (objects || locks || outer_class.refs || inner_class.refs) return 1;
    if (!probe) {
        // A recursive collection must not unload this callback's own code.
        // Reopening this server during a probe invalidates the first verdict.
        probe=1;
        CoFreeUnusedLibrariesEx(0,0);
        H object=0;
        if (CoCreateInstance(&inner_id,0,1,&service_id,&object)) return 1;
        Sample* sample=object;
        D result=sample->v->compute(sample,7);
        if (sample->v->release(sample) || result!=22) return 1;
        probe=2;
    }
    return probe==2 ? 0 : 1;
}

int dll_entry(H image,D reason,H reserved) {
    (void)image; (void)reserved;
    if (reason==1) ++attached;
    return 1;
}
