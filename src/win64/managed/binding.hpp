#pragma once

#include "win64/managed/metadata.hpp"

#include <memory>

namespace transmute::win64::managed::detail {

// ECMA-335 II.6, II.22. Each assembly is a distinct token namespace.
// References are resolved on first use and cached without rewriting IL.
class Assemblies {
public:
    Assemblies(const Memory& memory, const Metadata& program, const Host& host, std::function<void()> progress)
        : memory_(memory),program_(program),host_(host),progress_(std::move(progress)) {}

    Type definition(Type type);
    bool same(Type a, Type b);
    bool assignable(Type actual, Type expected);
    const Method& method(const Metadata& source, Token token);
    std::pair<const Metadata*,Token> field(const Metadata& source, Token token);

private:
    using Key = std::pair<const Metadata*,Token>;
    const Memory& memory_;
    const Metadata& program_;
    const Host& host_;
    std::function<void()> progress_;
    std::map<std::string,std::unique_ptr<Metadata>> loaded_;
    std::map<Key,Type> types_;
    std::map<Key,Key> members_;
    Va metadata_bytes_{};

    const Metadata* assembly(const Metadata& source, Token reference);
    Key member(const Metadata& source, Token token, bool field);
    bool equivalent(const Metadata& source, const Metadata& target, Reader& a, Reader& b, unsigned depth);
    bool signatures(const Metadata& source, const Metadata& target, Bytes a, Bytes b, bool field);
};

} // namespace transmute::win64::managed::detail
