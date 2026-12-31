#pragma once

#include <dlfcn.h>
#ifdef __OBJC__
#include <objc/runtime.h>
#endif

#include <stdexcept>
#include <string>

namespace transmute::win64::darwin {

// Use the SDK declarations for the ABI (including blocks, struct returns and
// ownership attributes). A lookup happens once per symbol, never at static
// initialization. Frameworks stay open for the lifetime of the process.
template<std::size_t N> struct Name {
    char text[N];
    constexpr Name(const char (&value)[N]) {
        for (std::size_t i = 0; i < N; ++i) text[i] = value[i];
    }
};

// A name that starts with "lib" is a library of /usr/lib, "libz.1" for one.
template<Name Library> void* framework() {
    static void* const handle = [] {
        const std::string name = Library.text;
        const bool plain = name.starts_with("lib");
        // Foundation supplies the Objective-C classes of CoreFoundation's
        // objects. Load it before the first of them can exist, as if the
        // executable linked it.
        if (!plain && name != "Foundation") framework<"Foundation">();
        const auto path = plain ? "/usr/lib/" + name + ".dylib"
                                : "/System/Library/Frameworks/" + name + ".framework/" + name;
        if (auto* library = dlopen(path.c_str(), RTLD_LAZY | RTLD_LOCAL)) return library;
        throw std::runtime_error("cannot load " + path);
    }();
    return handle;
}

template<Name Library, Name Symbol, class Pointer> Pointer address() {
    static const auto result = [] {
        if (void* p = dlsym(framework<Library>(), Symbol.text)) return reinterpret_cast<Pointer>(p);
        throw std::runtime_error(std::string(Library.text) + " has no symbol " + Symbol.text);
    }();
    return result;
}

// A constant usable in dispatch tables, including OpenGL's immediate
// commands. Conversion at the call site retains the exact function type.
template<Name Library, Name Symbol, class Pointer> struct Function {
    Pointer operator&() const { return address<Library, Symbol, Pointer>(); }
    operator Pointer() const { return address<Library, Symbol, Pointer>(); }
};

#ifdef __OBJC__
template<Name Library, Name Symbol> Class lookup_class() {
    static Class const type = []() -> Class {
        framework<Library>();
        if (Class value = objc_lookUpClass(Symbol.text)) return value;
        throw std::runtime_error(std::string(Library.text) + " has no class " + Symbol.text);
    }();
    return type;
}
#endif

} // namespace transmute::win64::darwin

#define TM_FUNCTION(library, symbol) \
    inline constexpr ::transmute::win64::darwin::Function<#library, #symbol, decltype(&::symbol)> symbol{}
#define TM_SYMBOL(library, symbol) \
    (*::transmute::win64::darwin::address<#library, #symbol, decltype(&::symbol)>())
#define TM_CLASS(library, type) (::transmute::win64::darwin::lookup_class<#library, #type>())
