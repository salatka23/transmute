#pragma once

#include "win64/managed/managed.hpp"

#include <array>
#include <compare>
#include <map>

namespace transmute::win64::managed::detail {

using Byte = std::uint8_t;
using Word = std::uint32_t;
using Bytes = std::span<const Byte>;
using Token = Word;

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

[[noreturn]] void fail(std::string_view message);
std::string hex(Va value, unsigned digits = 8);
Bytes range(Bytes bytes, std::size_t offset, std::size_t size);

struct Reader {
    Bytes bytes;
    std::size_t pos{};
    Byte byte();
    Word number(unsigned size);
    Word compressed();
};

// ECMA-335 II.23.1.16 codes, including type tokens on class references.
enum Element : Byte {
    Void = 1, Boolean, Char, I1, U1, I2, U2, I4, U4, I8, U8, R4, R8, String,
    Pointer, ByRef, ValueType, Class, Var, Array, GenericInst, TypedRef,
    NativeInt = 0x18, NativeUInt, Object = 0x1c, Vector, MethodVar
};
class Metadata;
struct Type {
    Byte kind{}, element{};
    Token token{};
    const Metadata* image{};
    auto operator<=>(const Type&) const = default;
};
struct Signature {
    bool instance{};
    Word arity{};
    Type result;
    std::vector<Type> args;
    bool operator==(const Signature&) const = default;
};

struct Clause {
    enum { Catch = 0, Filter = 1, Finally = 2, Fault = 4 };
    Word kind, start, end, handler, finish, value;
    bool protects(std::size_t ip) const { return ip >= start && ip < end; }
    bool handles(std::size_t ip) const { return ip >= handler && ip < finish; }
};

struct NativeParameter {
    Word flags{};
    Bytes descriptor; // immutable FieldMarshal blob in the owning CLI image
};

struct Method {
    const Metadata* image{};
    Token token{}, owner{};
    std::string name, type;
    Signature signature;
    std::vector<Type> locals;
    std::vector<Byte> code;
    std::vector<Clause> clauses;
    Word max_stack{}, flags{};
    std::string dll, symbol;
    Word mapping_flags{};
    std::vector<NativeParameter> parameters; // slot zero describes the return value
};

class Metadata {
public:
    Metadata(const Memory& memory, Va base, Word image_size, PeDirectory directory, bool library = false);
    Token entry() const { return entry_; }
    const Method& method(Token token) const;
    Token method_spec(Token token, std::vector<Type>& arguments) const;
    Type type_spec(Token token) const;
    std::u16string user_string(Token token) const;
    std::string type_name(Token token) const;
    Word cell(unsigned table, Word rid, unsigned column) const;
    Word count(unsigned table) const;
    std::string string(Word offset) const;
    Bytes blob(Word offset) const;
    Type type(Reader& in, unsigned depth = 0) const;
    Token owner(Token member) const;
    Token member_parent(Token member) const;
    Token initializer(Token type) const;
    bool record(Token type) const;
    std::optional<Signature> delegate(Token type, Word arguments) const;
    Word arity(Token type) const;
    Token member(Token token, bool field, std::vector<Type>& arguments) const;
    bool assignable(Token actual, Token expected) const;
    Token virtual_target(const Method& target, Token actual) const;
    std::vector<Byte> field_data(Token field, Word length) const;

private:
    friend class Assemblies;
    struct Table {
        Word rows{}, offset{}, size{}, columns{};
        std::array<Byte,10> offsets{};
    };
    const Memory& memory_;
    Va base_;
    Word size_;
    Token entry_;
    std::vector<Byte> data_;
    Bytes tables_, strings_, blobs_, users_;
    std::array<Table,45> layout_{};
    mutable std::map<Token,Method> methods_;
    std::map<Token,Word> imports_, arities_, marshals_;
    std::vector<Token> enclosing_;
    std::pair<Word,Word> members(Token type, bool field) const;
    Token base(Token type) const;
    Token enclosing(Token type) const;
    bool exported(Token type) const;

    std::vector<Byte> load(Word offset, Word length) const;
    void streams();
    void tables();
    Signature signature(Word offset) const;
    Method describe(Token token) const;
    void native_parameters(Method& method, Word rid) const;
    void body(Method& method, Word rva) const;
};

} // namespace transmute::win64::managed::detail
