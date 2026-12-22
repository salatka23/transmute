// RTTI casts, uncaught-exception counts, the current exception, exception_ptr,
// the structured-exception translator, the MSVCRT exception class and the
// MSVCP140 functions that throw standard exceptions. Expected behaviour
// follows the C++ standard and the Microsoft Learn CRT reference. A failed
// check exits with its source line.
extern "C" {
#include "api.h"
void* type_identity __asm__("??_7type_info@@6B@") = nullptr;
IMPORT void* malloc(u64);
IMPORT void free(void*);
IMPORT int __uncaught_exceptions();
IMPORT int* __processing_throw();
IMPORT void** __current_exception();
IMPORT void** __current_exception_context();
IMPORT void* __AdjustPointer(void*, const int*);
IMPORT void __DestructExceptionObject(void*);
typedef void (*Translator)(unsigned, void*);
IMPORT Translator _set_se_translator(Translator);
}

#define CHECK(test) do { if (!(test)) ExitProcess(__LINE__); } while (0)

// The standard exception hierarchy as MSVCP140 lays it out. Nothing here is
// constructed by the fixture: objects come from the runtime's throwers.
namespace std {
class exception {
public:
    virtual ~exception();
    virtual const char* what() const;
    const char* text;
    bool owned;
};
exception::~exception() {}
const char* exception::what() const { return text ? text : "fixture"; }
class logic_error : public exception {};
class length_error : public logic_error {};
class out_of_range : public logic_error {};
class invalid_argument : public logic_error {};
class runtime_error : public exception {};
class overflow_error : public runtime_error {};
class bad_alloc : public exception {};
class bad_function_call : public exception {};
class bad_cast : public exception {};
class bad_typeid : public exception {};
class regex_error : public runtime_error { public: int code; };
struct text_result { union { char small[16]; char* large; }; u64 size, capacity; };
class error_category {
public:
    virtual ~error_category();
    virtual const char* name() const;
    virtual text_result message(int) const;
};
struct error_code { int value; const error_category* category; };
class _System_error : public runtime_error { public: error_code code; };
class system_error : public _System_error {};
}

[[noreturn]] IMPORT void x_length(const char*) __asm__("?_Xlength_error@std@@YAXPEBD@Z");
[[noreturn]] IMPORT void x_range(const char*) __asm__("?_Xout_of_range@std@@YAXPEBD@Z");
[[noreturn]] IMPORT void x_invalid(const char*) __asm__("?_Xinvalid_argument@std@@YAXPEBD@Z");
[[noreturn]] IMPORT void x_overflow(const char*) __asm__("?_Xoverflow_error@std@@YAXPEBD@Z");
[[noreturn]] IMPORT void x_runtime(const char*) __asm__("?_Xruntime_error@std@@YAXPEBD@Z");
[[noreturn]] IMPORT void x_alloc() __asm__("?_Xbad_alloc@std@@YAXXZ");
[[noreturn]] IMPORT void x_function() __asm__("?_Xbad_function_call@std@@YAXXZ");
[[noreturn]] IMPORT void x_regex(int) __asm__("?_Xregex_error@std@@YAXW4error_type@regex_constants@1@@Z");
[[noreturn]] IMPORT void x_cpp(int) __asm__("?_Throw_Cpp_error@std@@YAXH@Z");
IMPORT const char* syserror_map(int) __asm__("?_Syserror_map@std@@YAPEBDH@Z");
IMPORT int winerror_map(int) __asm__("?_Winerror_map@std@@YAHH@Z");
IMPORT int std_uncaught() __asm__("?uncaught_exceptions@std@@YAHXZ");
IMPORT bool std_uncaught_one() __asm__("?uncaught_exception@std@@YA_NXZ");
IMPORT void ptr_create(void*) __asm__("?__ExceptionPtrCreate@@YAXPEAX@Z");
IMPORT void ptr_destroy(void*) __asm__("?__ExceptionPtrDestroy@@YAXPEAX@Z");
IMPORT void ptr_copy(void*, const void*) __asm__("?__ExceptionPtrCopy@@YAXPEAXPEBX@Z");
IMPORT void ptr_assign(void*, const void*) __asm__("?__ExceptionPtrAssign@@YAXPEAXPEBX@Z");
IMPORT bool ptr_compare(const void*, const void*) __asm__("?__ExceptionPtrCompare@@YA_NPEBX0@Z");
IMPORT bool ptr_bool(const void*) __asm__("?__ExceptionPtrToBool@@YA_NPEBX@Z");
IMPORT void ptr_current(void*) __asm__("?__ExceptionPtrCurrentException@@YAXPEAX@Z");
[[noreturn]] IMPORT void ptr_rethrow(const void*) __asm__("?__ExceptionPtrRethrow@@YAXPEBX@Z");
IMPORT void ptr_make(void*, const void*, const void*) __asm__("?__ExceptionPtrCopyException@@YAXPEAXPEBX1@Z");
// MSVCRT's exception class, called with an explicit this.
IMPORT void* crt_exception(void*, const char* const*) __asm__("??0exception@@QEAA@AEBQEBD@Z");
IMPORT void* crt_exception_ref(void*, const char* const*, int) __asm__("??0exception@@QEAA@AEBQEBDH@Z");
IMPORT void* crt_exception_copy(void*, const void*) __asm__("??0exception@@QEAA@AEBV0@@Z");
IMPORT void crt_exception_end(void*) __asm__("??1exception@@UEAA@XZ");
IMPORT const char* crt_what(const void*) __asm__("?what@exception@@UEBAPEBDXZ");
IMPORT void* crt_new(size_t) __asm__("??2@YAPEAX_K@Z");
IMPORT void crt_delete(void*) __asm__("??3@YAXPEAX@Z");

static bool same(const char* a, const char* b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}

// ---------------------------------------------------------------- RTTI
struct Shape { virtual ~Shape() {} int shape = 1; };
struct Named { virtual ~Named() {} int named = 2; };
struct Circle : Shape { int radius = 3; };
struct Label : Shape, Named { int text = 4; };
struct Other { virtual ~Other() {} };

// Keep the optimizer from resolving casts statically.
static NOINLINE Shape* hide(Shape* shape) { return shape; }

void operator delete(void* p, unsigned long long) noexcept { free(p); }

static NOINLINE void rtti() {
    Circle circle_object;
    Label label_object;
    Shape shape_object;
    Shape* circle = hide(&circle_object);
    Shape* label = hide(&label_object);
    Shape* plain = hide(&shape_object);
    CHECK(dynamic_cast<Circle*>(circle) == static_cast<Circle*>(circle));
    CHECK(!dynamic_cast<Circle*>(plain) && !dynamic_cast<Circle*>(label));
    Label* full = dynamic_cast<Label*>(label);
    CHECK(full == static_cast<Label*>(label));
    // A cross-cast reaches the second base at its own offset.
    Named* named = dynamic_cast<Named*>(label);
    CHECK(named == static_cast<Named*>(full) && named->named == 2 && (char*)named != (char*)label);
    CHECK(dynamic_cast<Label*>(named) == full);
    CHECK(dynamic_cast<void*>(named) == static_cast<void*>(full));
    CHECK(!dynamic_cast<Other*>(circle));
    Shape* none = nullptr;
    CHECK(!dynamic_cast<Circle*>(none) && !dynamic_cast<void*>(none));
    CHECK(&typeid(*circle) == &typeid(Circle) && &typeid(*named) == &typeid(Label));
    CHECK(&typeid(*plain) == &typeid(Shape));
    int caught = 0;
    try { (void)dynamic_cast<Circle&>(*plain); } catch (std::bad_cast& e) { caught = same(e.what(),"Bad dynamic_cast!"); }
    CHECK(caught == 1);
    try { (void)typeid(*none); } catch (std::bad_typeid& e) { caught = 2; (void)e; }
    CHECK(caught == 2);
    const int pmd[3] = {8,-1,0};
    char bytes[16];
    CHECK(__AdjustPointer(bytes,pmd) == bytes+8);
}

// ---------------------------------------------------------------- throwers
static NOINLINE void throwers() {
    int seen = 0;
    try { x_length("string too long"); } catch (std::length_error& e) { seen = same(e.what(),"string too long"); }
    CHECK(seen == 1);
    try { x_range("invalid vector subscript"); } catch (std::logic_error& e) { seen = same(e.what(),"invalid vector subscript") ? 2 : 0; }
    CHECK(seen == 2);
    try { x_invalid("invalid stoi argument"); } catch (std::exception& e) { seen = same(e.what(),"invalid stoi argument") ? 3 : 0; }
    CHECK(seen == 3);
    try { x_overflow("overflow"); } catch (std::out_of_range&) { seen = 0; } catch (std::runtime_error& e) { seen = same(e.what(),"overflow") ? 4 : 0; }
    CHECK(seen == 4);
    try { x_runtime("runtime"); } catch (std::runtime_error& e) { seen = same(e.what(),"runtime") ? 5 : 0; }
    CHECK(seen == 5);
    try { x_alloc(); } catch (std::bad_alloc& e) { seen = same(e.what(),"bad allocation") ? 6 : 0; }
    CHECK(seen == 6);
    try { x_function(); } catch (std::bad_function_call& e) { seen = same(e.what(),"bad function call") ? 7 : 0; }
    CHECK(seen == 7);
    try { x_regex(4); } catch (std::regex_error& e) { seen = e.code == 4 ? 8 : 0; }
    CHECK(seen == 8);
    try { x_cpp(5); } catch (std::system_error& e) {
        const auto* category = e.code.category;
        std::text_result text = category->message(e.code.value);
        seen = e.code.value == 36 && same(category->name(),"generic") && text.size == 29 &&
               same(text.large,"resource deadlock would occur") && same(e.what(),"resource deadlock would occur") ? 9 : 0;
        free(text.large);
    }
    CHECK(seen == 9);
    // A by-value catch copies the object: the message pointer is shared.
    try { x_length("by value"); } catch (std::exception e) { seen = same(e.text,"by value") ? 10 : 0; }
    CHECK(seen == 10);
    CHECK(same(syserror_map(13),"permission denied") && same(syserror_map(99999),"unknown error"));
    CHECK(winerror_map(5) == 13 && winerror_map(2) == 2 && winerror_map(10061) == 107 && winerror_map(424242) == 0);
}

// ---------------------------------------------------------------- uncaught
static int during_unwind = -1;
struct Witness { ~Witness() { during_unwind = __uncaught_exceptions() * 10 + std_uncaught(); } };
static NOINLINE void unwinding() { Witness w; throw 5; }

static NOINLINE void uncaught() {
    CHECK(__uncaught_exceptions() == 0 && !std_uncaught_one() && *__processing_throw() == 0);
    CHECK(*__current_exception() == nullptr && *__current_exception_context() == nullptr);
    int inside = -1;
    try { unwinding(); } catch (int v) {
        inside = __uncaught_exceptions() + v;
        void* record = *__current_exception();
        CHECK(record && *(u32*)record == 0xe06d7363 && ((u32*)record)[6] == 4);
        CHECK(((u64*)record)[5] == (u64)&v || *(int*)((u64*)record)[5] == 5);
        CHECK(*__current_exception_context() != nullptr);
    }
    CHECK(during_unwind == 11 && inside == 5 && __uncaught_exceptions() == 0);
    CHECK(*__current_exception() == nullptr);
}

// ---------------------------------------------------------------- exception_ptr
static int copies, destroyed;
struct Tracked {
    int value;
    explicit Tracked(int v) : value(v) {}
    Tracked(const Tracked& other) : value(other.value) { ++copies; }
    ~Tracked() { ++destroyed; }
};
struct Pointer { void* record; void* control; };

static NOINLINE void pointers() {
    Pointer empty, held, other;
    ptr_create(&empty);
    CHECK(!ptr_bool(&empty));
    ptr_current(&held);
    CHECK(!ptr_bool(&held) && ptr_compare(&held,&empty));
    int before = destroyed;
    try { throw Tracked(41); } catch (...) { ptr_current(&held); }
    CHECK(ptr_bool(&held) && !ptr_compare(&held,&empty) && copies >= 1);
    CHECK(destroyed == before + 1); // the caught object, not the captured copy
    ptr_copy(&other,&held);
    CHECK(ptr_compare(&other,&held));
    int value = 0;
    try { ptr_rethrow(&other); } catch (Tracked& t) { value = t.value; }
    CHECK(value == 41);
    ptr_assign(&other,&empty);
    CHECK(!ptr_bool(&other) && ptr_bool(&held));
    before = destroyed;
    ptr_destroy(&held);
    CHECK(destroyed == before + 1 && !ptr_bool(&held));
    // make_exception_ptr: capture an object with the ThrowInfo of its type.
    void* info = nullptr;
    try { throw Tracked(7); } catch (...) { info = ((void**)*__current_exception())[6]; }
    Tracked local(9);
    ptr_make(&held,&local,info);
    value = 0;
    try { ptr_rethrow(&held); } catch (Tracked& t) { value = t.value; }
    CHECK(value == 9);
    ptr_destroy(&held);
    ptr_destroy(&empty);
    ptr_destroy(&other);
    // __DestructExceptionObject runs the ThrowInfo destructor of a record.
    u64 record[19] = {};
    record[0] = 0xe06d7363;
    try { throw Tracked(3); } catch (...) {
        const u64* current = (const u64*)*__current_exception();
        for (int i = 0; i < 19; ++i) record[i] = current[i];
    }
    Tracked* target = (Tracked*)malloc(sizeof(Tracked));
    target->value = 1;
    record[5] = (u64)target;
    before = destroyed;
    __DestructExceptionObject(record);
    CHECK(destroyed == before + 1);
    free(target);
}

// ---------------------------------------------------------------- translator
static void translate(unsigned code, void* pointers) {
    void** parts = (void**)pointers;
    CHECK(parts[0] && parts[1] && *(u32*)parts[0] == code);
    throw code;
}

// May throw, so the caller keeps its try block around the faulting call.
static volatile u64 fault_address = 16;
__attribute__((optnone)) static NOINLINE int fault(volatile int* where) {
    if (!where) throw 0u;
    return *where;
}

static NOINLINE void translator() {
    CHECK(_set_se_translator(translate) == nullptr);
    unsigned code = 0;
    try { fault((volatile int*)fault_address); } catch (unsigned c) { code = c; }
    CHECK(code == 0xc0000005);
    CHECK(_set_se_translator(nullptr) == translate);
}

// ---------------------------------------------------------------- msvcrt
static NOINLINE void crt_class() {
    alignas(8) char a[24], b[24], c[24];
    const char* message = "owned message";
    crt_exception(a,&message);
    CHECK(*(void**)a && crt_what(a) != message && same(crt_what(a),"owned message") && a[16] == 1);
    crt_exception_copy(b,a);
    CHECK(same(crt_what(b),"owned message") && crt_what(b) != crt_what(a));
    crt_exception_ref(c,&message,1);
    CHECK(crt_what(c) == message && c[16] == 0);
    crt_exception_end(a);
    crt_exception_end(b);
    crt_exception_end(c);
    const char* none = nullptr;
    crt_exception_ref(c,&none,1);
    CHECK(same(crt_what(c),"Unknown exception"));
    crt_delete(malloc(32));
    auto* block = static_cast<char*>(crt_new(32));
    CHECK(block);
    block[31] = 1;
    crt_delete(block);
    int seen = 0;
    try { crt_new(~size_t{0} >> 1); } catch (std::bad_alloc&) { seen = 1; }
    CHECK(seen == 1);
}

extern "C" void entry() {
    rtti();
    throwers();
    uncaught();
    pointers();
    translator();
    crt_class();
    PRINT("C++ support OK\n");
    ExitProcess(0);
}
