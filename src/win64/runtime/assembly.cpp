#include "win64/runtime/assembly.hpp"

#include "win64/runtime/files.hpp"
#include "win64/runtime/resources.hpp"

#include <libxml/parser.h>
#include <libxml/tree.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <limits>
#include <memory>

namespace transmute::win64::assembly {
namespace {

using Bytes = std::vector<std::uint8_t>;
using Document = std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)>;
constexpr std::size_t max_document = 256*1024;
constexpr std::size_t max_external = 1024*1024;
constexpr unsigned max_dependencies = 64, max_files = 4096;

std::string decode(const Bytes& data) {
    if (data.size()<2 || data.size()>max_document) return {};
    if ((data[0]==0xff && data[1]==0xfe) || (data[0]==0xfe && data[1]==0xff)) {
        if (data.size()%2) return {};
        const auto swap = data[0]==0xfe;
        std::u16string text;
        for (std::size_t i=2; i<data.size(); i+=2)
            text.push_back(char16_t(data[i+swap] | (data[i+!swap] << 8)));
        if (!text.empty() && text.back()==0) text.pop_back();
        return utf8(text);
    }
    std::string text(data.begin(), data.end());
    if (text.back()==0) text.pop_back();
    return text;
}

bool element(const xmlNode* node, const char* name) {
    return node && node->type == XML_ELEMENT_NODE && node->ns &&
           xmlStrEqual(node->ns->href, BAD_CAST "urn:schemas-microsoft-com:asm.v1") &&
           xmlStrEqual(node->name, BAD_CAST name);
}

std::string attribute(const xmlNode* node, const char* key) {
    std::unique_ptr<xmlChar, decltype(xmlFree)> value(xmlGetNoNsProp(node, BAD_CAST key), xmlFree);
    return value ? reinterpret_cast<const char*>(value.get()) : "";
}

Document parse(const Bytes& bytes) {
    Document doc(nullptr, xmlFreeDoc);
    auto text = decode(bytes);
    // Inspect the same decoded bytes that libxml2 receives. Never resolve a
    // DTD, substitute entities, process XInclude or load external resources.
    if (text.empty() || text.find('\0') != text.npos || text.find("<!DOCTYPE") != text.npos) return doc;
    const auto flags = XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_IGNORE_ENC;
    doc.reset(xmlReadMemory(text.data(), int(text.size()), nullptr, "UTF-8", flags));
    if (doc) {
        auto root = xmlDocGetRootElement(doc.get());
        if (doc->intSubset || doc->extSubset || !element(root, "assembly") ||
            attribute(root, "manifestVersion") != "1.0") doc.reset();
    }
    return doc;
}

bool component(std::u16string_view name, std::size_t limit) {
    if (name.empty() || name.size() > limit || name.front()==u'.' || name.front()==u' ' ||
        name.back()==u'.' || name.back()==u' ') return false;
    return std::ranges::none_of(name, [](char16_t ch) {
        return ch < 32 || std::u16string_view(u"\\/:<>|\"*?").find(ch) != std::u16string_view::npos;
    });
}

struct Identity {
    std::u16string name, language, token;
    std::array<std::uint16_t,4> version{};
    bool operator==(const Identity&) const = default;
};

std::optional<Identity> identity(xmlNode* parent) {
    xmlNode* id{};
    for (auto node = parent->children; node; node = node->next) {
        if (!element(node, "assemblyIdentity")) continue;
        if (id) return {};
        id = node;
    }
    if (!id || xmlFirstElementChild(id)) return {};
    auto field = [&](const char* key) { return fold_case(utf16(attribute(id,key))); };
    const auto arch = field("processorArchitecture");
    // All supported images are AMD64. Missing and wildcard architecture
    // specifications are neutral. Incompatible references never open files.
    if (field("type") != u"win32" || !(arch.empty() || arch==u"amd64" || arch==u"*")) return {};
    Identity result{field("name"), field("language"), field("publicKeyToken")};
    if (!component(result.name, 246)) return {};
    if (result.language == u"*") result.language.clear();
    if (!result.token.empty() && (result.token.size()!=16 ||
        result.token.find_first_not_of(u"0123456789abcdef") != result.token.npos)) return {};
    const auto version = attribute(id,"version");
    const auto* cursor = version.data();
    const auto* end = cursor + version.size();
    for (unsigned i=0; i<result.version.size(); ++i) {
        if (i && (cursor==end || *cursor++!='.')) return {};
        auto [next, error] = std::from_chars(cursor, end, result.version[i]);
        if (error != std::errc{}) return {};
        cursor = next;
    }
    if (cursor != end) return {};
    return result;
}

Bytes sidecar(Files& application, const std::u16string& name, std::size_t& budget) {
    // All components are simple names and Files checks every directory and
    // leaf against the application's pinned descriptor, including symlinks.
    auto file = application.open(name + u"\\" + name + u".manifest", 0x80000000u, 1, 3);
    const auto length = file->size();
    if (!length || length > max_document || length > budget) return {};
    budget -= length;
    Bytes bytes(length);
    for (std::size_t offset=0; offset<bytes.size();) {
        auto n = file->read(bytes.data()+offset, bytes.size()-offset);
        if (!n) return {};
        offset += n;
    }
    return bytes;
}

void add_files(Redirects& files, xmlNode* root, const Identity& expected) {
    if (identity(root) != expected) return;
    for (auto entry = root->children; entry && files.size()<max_files; entry = entry->next) {
        if (!element(entry, "file")) continue;
        auto name = fold_case(utf16(attribute(entry, "name")));
        if (!component(name,255) || !name.ends_with(u".dll")) continue;
        auto path = expected.name + u"\\" + name;
        auto [it, inserted] = files.emplace(name,path);
        // Conflicting records do not permit search-order substitution.
        if (!inserted && path != it->second) it->second.clear();
    }
}

} // namespace

bool requests_elevation(const Memory& memory, Va base, PeDirectory resources) {
    if (!resources.size || base > std::numeric_limits<Va>::max() - resources.rva - resources.size) return false;
    try {
        auto read = [&](unsigned offset, unsigned length) {
            Bytes data(length);
            memory.read(base + resources.rva + offset, data.data(), data.size());
            return data;
        };
        auto leaf = find_resource(resources, read, 24, 1); // RT_MANIFEST, CREATEPROCESS_MANIFEST_RESOURCE_ID
        if (!leaf || !leaf->size || leaf->size > max_document) return false;
        auto app = parse(read(leaf->offset, leaf->size));
        if (!app) return false;
        // trustInfo is published in the asm.v2 and asm.v3 namespaces: match
        // the element path by local name below the assembly root.
        auto named = [](const xmlNode* node, const char* name) {
            return node && node->type == XML_ELEMENT_NODE && xmlStrEqual(node->name, BAD_CAST name);
        };
        auto children = [&](const xmlNode* parent, const char* name, auto&& visit) {
            for (auto node = parent ? parent->children : nullptr; node; node = node->next)
                if (named(node, name)) visit(node);
        };
        bool elevated = false;
        children(xmlDocGetRootElement(app.get()), "trustInfo", [&](const xmlNode* trust) {
            children(trust, "security", [&](const xmlNode* security) {
                children(security, "requestedPrivileges", [&](const xmlNode* privileges) {
                    children(privileges, "requestedExecutionLevel", [&](const xmlNode* level) {
                        const auto value = attribute(level, "level");
                        elevated |= value == "requireAdministrator" || value == "highestAvailable";
                    });
                });
            });
        });
        return elevated;
    } catch (const std::exception&) {
        return false;
    }
}

Redirects discover(Files& application, const Memory& memory, Va base, PeDirectory resources) {
    if (!resources.size || base > std::numeric_limits<Va>::max() - resources.rva - resources.size) return {};
    try {
        auto read = [&](unsigned offset, unsigned length) {
            Bytes data(length);
            memory.read(base + resources.rva + offset, data.data(), data.size());
            return data;
        };
        auto leaf = find_resource(resources, read, 24, 1); // RT_MANIFEST, CREATEPROCESS_MANIFEST_RESOURCE_ID
        if (!leaf || !leaf->size || leaf->size>max_document) return {};
        auto app = parse(read(leaf->offset,leaf->size));
        if (!app) return {};
        Redirects result;
        std::size_t budget = max_external;
        unsigned count{};
        for (auto dep = xmlDocGetRootElement(app.get())->children; dep; dep = dep->next) {
            if (!element(dep, "dependency")) continue;
            for (auto child = dep->children; child; child = child->next) {
                if (!element(child, "dependentAssembly")) continue;
                if (++count > max_dependencies || !budget) return result;
                auto requested = identity(child);
                if (!requested) continue;
                try {
                    auto doc = parse(sidecar(application, requested->name, budget));
                    if (doc) add_files(result, xmlDocGetRootElement(doc.get()), *requested);
                } catch (const FileError&) {
                    // This may be a system assembly. It grants no private
                    // redirects and never broadens the DLL directory search.
                }
            }
        }
        return result;
    } catch (const MemoryFault&) {
        return {};
    } catch (const FileError&) {
        return {};
    }
}

} // namespace transmute::win64::assembly
