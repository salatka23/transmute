#include "win64/loader/pe.hpp"

#include "fx/loader/pe.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <utility>

namespace transmute::win64 {
namespace {

namespace pe = fx::loader;
using Bytes = std::span<const std::uint8_t>;
using Rva = std::uint32_t;
using Ordinal = std::uint16_t;
using std::string_view;

static_assert(std::endian::native == std::endian::little);
constexpr Va max_image = 1ull << 30;
constexpr Va address_limit = 1ull << 47;
constexpr Va ordinal_flag = 1ull << 63;

[[noreturn]] void fail(const std::string& reason) {
    throw PeError("AMD64 PE: " + reason);
}

bool contains(Va size, Va offset, Va count) {
    return offset <= size && count <= size - offset;
}

// Every slice given to this helper has been bounded by a header, section or
// directory check. PE data may be unaligned, including individual IAT slots.
template<class T>
T number(Bytes bytes, std::size_t offset = 0) {
    if (!contains(bytes.size(), offset, sizeof(T))) fail("truncated field");
    T value;
    std::memcpy(&value, bytes.data() + offset, sizeof(T));
    return value;
}

unsigned section_rights(const pe::PeSection& s) {
    const auto flags = s.characteristics;
    unsigned rights = None;
    // x64 page tables cannot express execute-only pages: code is readable.
    if (flags & 0x20000000) rights |= Read | Execute;
    if (flags & 0x40000000) rights |= Read;
    if (flags & 0x80000000) rights |= Read | Write;
    return rights;
}

Rva extent(const pe::PeSection& s) {
    return std::max(s.virtual_size, s.raw_size);
}

void check_base(Va base, Rva size) {
    if (base < 0x10000 || (base & 0xffff) || !contains(address_limit, base, size))
        fail("invalid load base");
}

// Most linkers already order these tables. Use the smaller heap sort
// fallback for unusual layouts instead of instantiating introsort for
// each record type. Both have an O(n log n) worst-case bound.
template<class T, class Compare>
void sort_unordered(std::vector<T>& rows, Compare before) {
    std::make_heap(rows.begin(), rows.end(), before);
    std::sort_heap(rows.begin(), rows.end(), before);
}

} // namespace

// Large EXEs can export thousands of C++ symbols without ever enumerating
// them. Keep one private copy of their names, independent of the file mapping.
// The public vector, when needed, is stable across concurrent readers.
struct PeImage::DenseExports {
    struct Row { Rva target, offset, length; };
    std::vector<Row> rows;
    std::vector<char> names;
    std::once_flag once;
    std::vector<PeExport> expanded;

    string_view name(const Row& row) const { return {names.data()+row.offset,row.length}; }
    const Row* find(string_view symbol, Rva index, std::optional<Ordinal> hint) const {
        if (symbol.empty()) return index < rows.size() ? &rows[index] : nullptr;
        if (hint && *hint < rows.size()) {
            const auto& row = rows[*hint];
            if (row.length == symbol.size() && !std::memcmp(names.data()+row.offset,symbol.data(),row.length))
                return &row;
        }
        const auto it = std::lower_bound(rows.begin(), rows.end(), symbol,
            [&](const Row& row, string_view n) { return name(row) < n; });
        return it != rows.end() && name(*it) == symbol ? &*it : nullptr;
    }
};

// Translate an RVA to a bounded range of *file* bytes. A zero-filled tail
// or a gap between sections cannot supply a missing string/table terminator.
// Layouts follow https://learn.microsoft.com/windows/win32/debug/pe-format
class PeReader {
public:
    PeReader(Bytes file, std::shared_ptr<const void> owner) : file_(file) {
        image_.contents_ = std::make_shared<PeImage::Contents>();
        image_.contents_->file = std::move(owner);
    }

    PeImage parse() {
        headers();
        // IMAGE_FILE_RELOCS_STRIPPED means that the fixups were removed and
        // the image must load at its preferred base. Without the flag an
        // image that has no relocation directory, or an empty one, simply
        // contains nothing that depends on the base (a DLL of forwarders or
        // resources, or purely RIP-relative code) and may load anywhere.
        // An IL-only image never runs its x86 stub, so it maps anywhere too.
        image_.relocatable_ = il_only_ || !h_.relocs_stripped();
        relocations();
        imports(false);
        imports(true);
        exports();
        tls();
        exceptions();
        return std::move(image_);
    }

private:
    Bytes file_;
    pe::PeHeaders h_;
    PeImage image_;
    // Repeated references to a single long name must not amplify a tiny file
    // into an unbounded allocation.
    std::size_t name_budget_ = 32u << 20;
    bool il_only_ = false;
    // headers() finishes sorting and validating non-overlapping sections
    // before the first lookup. The vector is immutable from then on. Two
    // entries, since .pdata alternates between functions and unwind data.
    mutable std::array<const pe::PeSection*, 2> last_sections_{};

    const pe::PeSection& section(Va rva, Va size, string_view what) const {
        for (const auto* s : last_sections_)
            if (s && rva >= s->rva && rva - s->rva < extent(*s) &&
                contains(extent(*s), rva - s->rva, size)) return *s;
        auto after = std::upper_bound(h_.sections.begin(), h_.sections.end(), rva,
            [](Va address, const auto& s) { return address < s.rva; });
        if (after != h_.sections.begin()) {
            const auto& s = *std::prev(after);
            if (contains(extent(s), rva - s.rva, size)) {
                last_sections_ = {&s, last_sections_[0]};
                return s;
            }
        }
        fail(std::string(what) + " outside mapped section");
    }

    const pe::PeSection& raw_section(Va rva, Va size, string_view what) const {
        const auto& s = section(rva, size, what);
        if (!contains(s.raw_size, rva - s.rva, size)) fail(std::string(what) + " outside raw data");
        return s;
    }

    Bytes bytes(Va rva, Va size, string_view what) const {
        const auto& s = raw_section(rva, size, what);
        return file_.subspan(s.raw_offset + (rva - s.rva), size);
    }

    void account(std::size_t n) {
        if (n > name_budget_) fail("too many import/export names");
        name_budget_ -= n;
    }

    string_view name_view(Va rva, string_view what, Va limit = 65536) const {
        const auto& s = section(rva, 1, what);
        const auto offset = rva - s.rva;
        if (offset >= s.raw_size) fail(std::string(what) + " name outside raw data");
        const auto n = std::min<Va>({s.raw_size - offset, limit, 65536});
        const auto* start = reinterpret_cast<const char*>(file_.data() + s.raw_offset + offset);
        const auto* end = static_cast<const char*>(std::memchr(start, 0, n));
        if (!end || start == end) fail("empty or unterminated " + std::string(what));
        return {start, static_cast<std::size_t>(end - start)};
    }

    std::string name(Va rva, string_view what, Va limit = 65536) {
        const auto text = name_view(rva, what, limit);
        account(text.size());
        return std::string(text);
    }

    void headers();
    void relocations();
    void imports(bool delayed);
    bool dense_exports(Bytes directory, Rva count);
    void exports();
    void tls();
    void exceptions();
};

// A 64-bit Windows loader runs an IL-only, AnyCPU PE32 assembly as a 64-bit
// process (ECMA-335 II.25.3.3.1: COMIMAGE_FLAGS_ILONLY without
// 32BITREQUIRED). Its x86 bootstrap stub, imports and relocations are never
// executed. Widen the optional header into the PE32+ layout so the rest of
// the reader sees one format; only headers, sections and directories are
// consumed from the result.
static std::optional<std::vector<std::uint8_t>> pe32_il_headers(Bytes file) {
    if (file.size() < 0x40) return std::nullopt;
    const Va nt = number<Rva>(file, 0x3c);
    if (!contains(file.size(), nt, 24)) return std::nullopt;
    const Va opt = nt + 24;
    const auto opt_size = number<Ordinal>(file, nt + 20);
    const auto sections = number<Ordinal>(file, nt + 6);
    if (opt_size < 96 || !contains(file.size(), opt, opt_size + sections * 40ull) ||
        number<Ordinal>(file, opt) != 0x10b)
        return std::nullopt;
    const auto count = number<Rva>(file, opt + 92);
    if (count < 15 || count > 16 || 96 + count * 8ull != opt_size) return std::nullopt;
    const auto cli_rva = number<Rva>(file, opt + 96 + 14 * 8);
    const auto cli_size = number<Rva>(file, opt + 100 + 14 * 8);
    if (cli_size < 72) return std::nullopt;
    std::optional<Va> cli;
    for (unsigned i = 0; i < sections; ++i) {
        const auto at = opt + opt_size + i * 40ull;
        const auto rva = number<Rva>(file, at + 12), raw = number<Rva>(file, at + 16);
        const auto offset = number<Rva>(file, at + 20);
        if (cli_rva >= rva && contains(raw, cli_rva - rva, 72)) cli = offset + (cli_rva - rva);
    }
    if (!cli || !contains(file.size(), *cli, 72)) return std::nullopt;
    const auto flags = number<Rva>(file, *cli + 16);
    if (!(flags & 1) || (flags & 2)) return std::nullopt; // ILONLY, not 32BITREQUIRED
    std::vector<std::uint8_t> out(file.begin(), file.begin() + opt);
    out.resize(opt + 112 + count * 8, 0);
    auto put = [&](Va at, auto value) { std::memcpy(out.data() + at, &value, sizeof(value)); };
    put(nt + 4, std::uint16_t{pe::kMachineAmd64});
    put(nt + 20, static_cast<std::uint16_t>(112 + count * 8));
    std::memcpy(out.data() + opt, file.data() + opt, 24);
    put(opt, std::uint16_t{0x20b});
    put(opt + 24, Va{number<Rva>(file, opt + 28)});
    std::memcpy(out.data() + opt + 32, file.data() + opt + 32, 40);
    for (unsigned i = 0; i < 4; ++i) put(opt + 72 + i * 8, Va{number<Rva>(file, opt + 72 + i * 4)});
    put(opt + 104, number<Rva>(file, opt + 88));
    put(opt + 108, count);
    std::memcpy(out.data() + opt + 112, file.data() + opt + 96, count * 8);
    out.insert(out.end(), file.begin() + opt + opt_size, file.begin() + opt + opt_size + sections * 40);
    return out;
}

void PeReader::headers() {
    const auto machine = pe::pe_machine(file_);
    std::optional<std::vector<std::uint8_t>> widened;
    if (machine == 0x14c && !(widened = pe32_il_headers(file_)))
        fail("32-bit x86 executable requires WoW64");
    if (machine && machine != 0x14c && machine != pe::kMachineAmd64) fail("expected AMD64 machine");
    const Bytes header_bytes = widened ? Bytes(*widened) : file_;
    std::string error;
    if (!pe::parse_pe_headers(header_bytes, h_, error) ||
        !pe::validate_image_layout(h_, file_.size(), error))
        fail(error);
    if (h_.machine != pe::kMachineAmd64 || !(h_.file_characteristics & 2) || h_.sections.empty())
        fail("expected AMD64 executable image");
    if (widened) {
        il_only_ = true;
        h_.entry_rva = 0; // the x86 stub; enter through _CorExeMain instead
        h_.dirs[pe::dir_import] = h_.dirs[pe::dir_basereloc] = h_.dirs[12] = {};
        h_.dirs[pe::dir_tls] = h_.dirs[pe::dir_exception] = h_.dirs[13] = {};
        if (!h_.dir(14).size) fail("PE32 image without a CLI header");
    }

    // The shared header reader tolerates excess directories for inspection.
    // Executing the file requires the declared arrays to fit exactly.
    const Va opt = h_.nt_offset + 24ull;
    const auto opt_size = number<Ordinal>(file_, opt - 4);
    if (number<Rva>(file_, opt + (il_only_ ? 92 : 108)) != h_.directory_count)
        fail("invalid directory count");
    if (!contains(h_.size_of_headers, opt + opt_size, h_.sections.size() * 40))
        fail("section table exceeds headers");
    // Windows rounds SizeOfImage up to the section alignment and accepts
    // headers that do not end on a file-alignment boundary.
    if (h_.size_of_image > max_image || !h_.size_of_image ||
        !std::has_single_bit(h_.section_alignment) ||
        !std::has_single_bit(h_.file_alignment) || h_.file_alignment > 65536 ||
        h_.file_alignment > h_.section_alignment ||
        (h_.section_alignment < page_size ? h_.file_alignment != h_.section_alignment
                                          : h_.file_alignment < 512))
        fail("invalid image or file alignment");
    h_.size_of_image = (h_.size_of_image + h_.section_alignment - 1) & ~(h_.section_alignment - 1);

    image_.size_ = (h_.size_of_image + page_size - 1) & ~(page_size - 1);
    check_base(h_.image_base, image_.size_);
    image_.preferred_base_ = h_.image_base;
    image_.entry_rva_ = h_.entry_rva;
    image_.subsystem_ = h_.subsystem;
    image_.stack_reserve_ = h_.stack_reserve;
    image_.stack_commit_ = h_.stack_commit;
    image_.is_dll_ = h_.is_dll();

    auto& pages = image_.page_rights_;
    pages.resize(image_.size_ / page_size);
    std::fill_n(pages.begin(), (h_.size_of_headers + page_size - 1) / page_size, Read);
    auto& segments = image_.contents_->segments;
    segments.reserve(1 + h_.sections.size());
    segments.push_back({0, file_.first(h_.size_of_headers)});

    std::erase_if(h_.sections, [](const auto& s) { return !extent(s); });
    const auto before = [](const auto& a, const auto& b) { return a.rva < b.rva; };
    if (!std::is_sorted(h_.sections.begin(), h_.sections.end(), before)) sort_unordered(h_.sections, before);
    Va prior_end = h_.size_of_headers;
    for (const auto& s : h_.sections) {
        if (s.rva < prior_end) fail("overlapping sections or headers");
        if (s.rva % h_.section_alignment || !contains(h_.size_of_image, s.rva, extent(s)))
            fail("invalid section extent");
        prior_end = Va{s.rva} + extent(s);
        if (s.raw_size) {
            if (s.raw_offset < h_.size_of_headers || s.raw_offset % h_.file_alignment ||
                (h_.section_alignment < page_size && s.raw_offset != s.rva) ||
                !contains(file_.size(), s.raw_offset, s.raw_size))
                fail("invalid section raw data");
            segments.push_back({s.rva, file_.subspan(s.raw_offset, s.raw_size)});
        }
        // Low-alignment images can have several sections on one guest page.
        const auto rights = section_rights(s);
        const auto first = s.rva / page_size;
        pages[first] |= rights;
        std::fill(pages.begin()+first+1, pages.begin()+(prior_end+page_size-1)/page_size, rights);
    }

    const auto cli = h_.dir(14); // PE32+ CLR Runtime Header
    if (h_.entry_rva) {
        if (!(section_rights(section(h_.entry_rva, 1, "entry point")) & Execute))
            fail("entry point is not executable");
    } else if (!h_.is_dll() && !cli.size) {
        fail("missing EXE entry point");
    }
    for (unsigned i = 0; i < h_.directory_count; ++i) {
        const auto d = h_.dir(i);
        if (!d.size) continue;
        // A certificate table uses a file offset. It need not be mapped.
        if (i == pe::dir_security) {
            if (!contains(file_.size(), d.rva, d.size)) fail("invalid certificate directory");
        } else {
            section(d.rva, d.size, "data directory");
        }
    }
    if (cli.size) {
        // ECMA-335 II.25.3.3 and II.24.2.1. Require both the header and the
        // declared metadata root to be file-backed before admitting an EXE
        // without a native start address. Stream and table checks belong to
        // the managed engine, which reads the mapped image.
        const auto header = bytes(cli.rva, cli.size, "CLI header");
        if (header.size() < 72 || number<Rva>(header) < 72 || number<Rva>(header) > cli.size)
            fail("invalid CLI header size");
        const auto metadata = bytes(number<Rva>(header, 8), number<Rva>(header, 12), "CLI metadata");
        if (metadata.size() < 16 || number<Rva>(metadata) != 0x424a5342)
            fail("invalid CLI metadata root");
        if (!h_.is_dll() && !h_.entry_rva) {
            const auto flags = number<Rva>(header, 16);
            const auto token = number<Rva>(header, 20);
            const auto table = token >> 24; // MethodDef or File
            if ((flags & 0x10) || !(token & 0xffffff) || (table != 6 && table != 0x26))
                fail("invalid managed entry point");
        }
        image_.cli_directory_ = {cli.rva, cli.size};
    }
    const auto resources = h_.dir(pe::dir_resource);
    image_.resource_directory_ = {resources.rva, resources.size};
}

void PeReader::relocations() {
    const auto dir = h_.dir(pe::dir_basereloc);
    if (!dir.size) return;
    if (h_.relocs_stripped()) fail("stripped image has a relocation table");
    auto table = bytes(dir.rva, dir.size, "relocation table");
    auto& actions = image_.contents_->relocations;
    constexpr std::size_t limit = 1u << 24;
    actions.reserve(std::min(table.size() / 2, limit));
    Rva lo = 0, hi = 0, prior_end = 0;
    bool ordered = true;
    while (!table.empty()) {
        if (table.size() < 8) fail("truncated relocation block");
        const auto page = number<Rva>(table);
        const auto size = number<Rva>(table, 4);
        // Windows walks (SizeOfBlock - 8) / 2 entries. Some linkers (Go)
        // emit blocks whose size is only a multiple of two.
        if (page % page_size || size < 8 || size % 2 || size > table.size())
            fail("invalid relocation block");
        // Seed (lo, hi) from the mapped section covering this page so even
        // the first block (and section transitions) enter the fast DIR64 loop.
        if (page < lo || Va{page} + page_size + 7 > hi) {
            auto after = std::upper_bound(h_.sections.begin(), h_.sections.end(), page,
                [](Va address, const auto& s) { return address < s.rva; });
            if (after != h_.sections.begin()) {
                const auto& s = *std::prev(after);
                const Va end = Va{s.rva} + extent(s);
                if (Va{page} + page_size + 7 <= end) {
                    lo = s.rva;
                    hi = static_cast<Rva>(end);
                }
            }
        }
        // The entire block is bounded above. In particular there is no
        // dangling byte, even when the next Go block is not DWORD-aligned.
        const bool bounded = page >= lo && Va{page} + page_size + 7 <= hi;
        Va at = 8;
        const auto entries = (size - 8) / 2;
        if (bounded && entries && entries <= limit - actions.size()) {
            // MSVC and Go emit long runs of DIR64s (often terminated by a
            // type-0 ABSOLUTE padding entry). Grow once for the block and
            // keep the output cursor local.
            const auto start = actions.size();
            actions.resize(start + entries);
            auto* out = actions.data() + start;
            const auto* const raw = table.data();
            for (; at < size; at += 2) {
                Ordinal item;
                std::memcpy(&item, raw + at, sizeof item);
                const auto type = item >> 12;
                if (type == 10) {
                    const Rva target = page + (item & 0xfff);
                    ordered &= target >= prior_end;
                    prior_end = target + 8;
                    *out++ = {target, true};
                } else if (type != 0) {
                    break;
                }
            }
            actions.resize(static_cast<std::size_t>(out - actions.data()));
        }
        for (; at < size; at += 2) {
            Ordinal item;
            std::memcpy(&item, table.data()+at, sizeof item);
            const auto type = item >> 12;
            if (type == 0) continue; // ABSOLUTE padding
            const unsigned width = type == 10 ? 8 : type == 3 ? 4 : 0;
            if (!width) fail("unsupported relocation type " + std::to_string(type));
            const Rva target = page + (item & 0xfff);
            if (!bounded && (target < lo || Va{target} + width > hi)) {
                const auto& s = section(target, width, "relocation target");
                lo = s.rva;
                hi = lo + extent(s);
            }
            if (actions.size() >= limit) fail("too many relocations");
            ordered &= target >= prior_end;
            prior_end = target + width;
            actions.push_back({target, width == 8});
        }
        table = table.subspan(size);
    }
    // The usual ordered, non-overlapping table needs no second pass.
    if (ordered) return;
    const auto before = [](auto a, auto b) { return a.rva < b.rva; };
    sort_unordered(actions, before);
    for (std::size_t i = 1; i < actions.size(); ++i)
        if (actions[i - 1].rva + actions[i - 1].width() > actions[i].rva)
            fail("overlapping relocation targets");
}

void PeReader::imports(bool delayed) {
    const auto dir = h_.dir(delayed ? pe::dir_delay_import : pe::dir_import);
    if (!dir.size) return;
    if (!delayed) {
        const auto slots = h_.dir(12).size / sizeof(Va);
        image_.imports_.reserve(std::min<std::size_t>(slots, 4096));
    }
    const auto stride = delayed ? 32u : 20u;
    auto table = bytes(dir.rva, dir.size, "import table");
    const pe::PeSection* hint_sec = nullptr;
    const auto* const file_ptr = file_.data();
    for (; table.size() >= stride; table = table.subspan(stride)) {
        const auto descriptor = table.first(stride);
        if (std::all_of(descriptor.begin(), descriptor.end(), [](auto b) { return b == 0; })) return;
        if (delayed && number<Rva>(descriptor) != 1) fail("unsupported delay import attributes");
        const auto dll = name(number<Rva>(descriptor, delayed ? 4 : 12), "import DLL");
        const auto handle = delayed ? number<Rva>(descriptor, 8) : 0;
        if (delayed) section(handle, 8, "delay module handle");
        const auto iat = number<Rva>(descriptor, delayed ? 12 : 16);
        const auto lookup = number<Rva>(descriptor, delayed ? 16 : 0);
        if (delayed && !lookup) fail("missing delay import name table");
        const Va names = lookup ? lookup : iat;
        const pe::PeSection* names_sec = nullptr;
        const pe::PeSection* iat_sec = nullptr;
        for (Va offset = 0; ; offset += 8) {
            const Va name_rva = names + offset;
            if (!names_sec || name_rva < names_sec->rva || !contains(names_sec->raw_size, name_rva - names_sec->rva, 8))
                names_sec = &raw_section(name_rva, 8, "import lookup");
            Va target;
            std::memcpy(&target, file_ptr + names_sec->raw_offset + (name_rva - names_sec->rva), sizeof(target));
            const Va iat_rva = iat + offset;
            if (!iat_sec || iat_rva < iat_sec->rva || !contains(extent(*iat_sec), iat_rva - iat_sec->rva, 8))
                iat_sec = &section(iat_rva, 8, "import address");
            if (!target) break;
            if (image_.imports_.size() >= (1u << 18)) fail("too many imports");
            account(dll.size());
            PeImport item{dll, {}, 0, static_cast<Rva>(iat_rva), delayed, handle};
            if (target & ordinal_flag) {
                if (target & ~(ordinal_flag | 0xffff)) fail("invalid import ordinal");
                item.ordinal = static_cast<Ordinal>(target);
            } else {
                if (target > 0x7fffffffu) fail("invalid import name RVA");
                if (!hint_sec || target < hint_sec->rva || !contains(hint_sec->raw_size, target - hint_sec->rva, 3)) {
                    hint_sec = &raw_section(target, 2, "import hint");
                    if (target - hint_sec->rva + 2 >= hint_sec->raw_size) {
                        // Hint and symbol may straddle sections in malformed/crafted PEs; fall back.
                        item.hint = number<Ordinal>(bytes(target, 2, "import hint"));
                        item.symbol = name(target + 2, "import symbol");
                        image_.imports_.push_back(std::move(item));
                        continue;
                    }
                }
                const auto off = target - hint_sec->rva;
                const auto* p = file_ptr + hint_sec->raw_offset + off;
                Ordinal hint;
                std::memcpy(&hint, p, sizeof(hint));
                item.hint = hint;
                const auto* start = reinterpret_cast<const char*>(p + 2);
                const auto avail = std::min<Va>(hint_sec->raw_size - (off + 2), 65536);
                const auto* end = static_cast<const char*>(std::memchr(start, 0, avail));
                if (!end || end == start) fail("empty or unterminated import symbol");
                const auto len = static_cast<std::size_t>(end - start);
                account(len);
                item.symbol.assign(start, len);
            }
            image_.imports_.push_back(std::move(item));
        }
    }
    fail("unterminated import directory");
}

bool PeReader::dense_exports(Bytes directory, Rva count) {
    const auto dir = h_.dir(pe::dir_export);
    const auto eat = bytes(number<Rva>(directory, 28), count * 4, "export address table");
    const auto names = bytes(number<Rva>(directory, 32), count * 4, "export names");
    const auto ordinals = bytes(number<Rva>(directory, 36), count * 2, "export ordinals");
    auto dense = std::make_shared<PeImage::DenseExports>();
    dense->rows.reserve(count);
    // MSVC packs the sorted strings consecutively. Snapshot the bounded
    // string pool once, then validate the private copy. Other layouts can
    // use the ordinary name reader below.
    const auto first = number<Rva>(names);
    const auto last = number<Rva>(names, 4 * (count - 1));
    if (last >= first && last - first < name_budget_) {
        const auto length = last - first + name_view(last, "export name").size() + 1;
        const auto& s = section(first, 1, "export name");
        if (length <= name_budget_ + count && contains(s.raw_size, first - s.rva, length)) {
            const auto* start = file_.data() + s.raw_offset + (first - s.rva);
            dense->names.assign(start, start + length);
        }
    }
    const bool packed = !dense->names.empty();
    if (!packed) dense->names.reserve(std::min<std::size_t>(dir.size, count * 64));
    const auto* const eat_ptr = eat.data();
    const auto* const names_ptr = names.data();
    const auto* const ord_ptr = ordinals.data();
    Rva exp_lo = 0, exp_hi = 0;
    Rva used = 0;
    for (Rva i = 0; i < count; ++i) {
        Rva target, rva;
        Ordinal ord;
        std::memcpy(&target, eat_ptr + i * 4, 4);
        std::memcpy(&ord, ord_ptr + i * 2, 2);
        if (!target || (target >= dir.rva && target - dir.rva < dir.size) || ord != i) return false;
        if (target < exp_lo || target >= exp_hi) {
            const auto& s = section(target, 1, "export");
            exp_lo = s.rva;
            exp_hi = s.rva + extent(s);
        }
        std::memcpy(&rva, names_ptr + i * 4, 4);
        const auto pos = used;
        if (packed) {
            if (rva != first + pos || pos >= dense->names.size()) return false;
            const auto* start = dense->names.data() + pos;
            const auto limit = std::min<std::size_t>(65536, dense->names.size() - pos);
            const auto* end = static_cast<const char*>(std::memchr(start, 0, limit));
            if (!end || end == start) return false;
            used += static_cast<Rva>(end - start);
        } else {
            const auto symbol = name_view(rva, "export name");
            if (used + symbol.size() > name_budget_) fail("too many import/export names");
            dense->names.insert(dense->names.end(), symbol.begin(), symbol.end());
            used += static_cast<Rva>(symbol.size());
        }
        const PeImage::DenseExports::Row row{target, pos, used - pos};
        if (i && dense->name(dense->rows.back()) >= dense->name(row)) return false;
        dense->rows.push_back(row);
        used += packed;
    }
    account(used - (packed ? count : 0));
    image_.dense_exports_ = std::move(dense);
    return true;
}

void PeReader::exports() {
    const auto dir = h_.dir(pe::dir_export);
    if (!dir.size) return;
    if (dir.size < 40) fail("truncated export directory");
    const auto d = bytes(dir.rva, 40, "export directory");
    const auto first = number<Rva>(d, 16);
    const auto count = number<Rva>(d, 20);
    const auto named = number<Rva>(d, 24);
    if (Va{first} + count > 65536 || named > 65536) fail("too many export ordinals or names");
    image_.ordinal_base_ = first;
    // Dense DLLs can use the same compact lookup as executables. Forwarders,
    // aliases and ordinal gaps still use the ordinary export table.
    if (count >= 256 && named == count && dense_exports(d, count)) return;
    auto& out = image_.exports_;
    out.resize(count);
    if (count) {
        const auto eat = bytes(number<Rva>(d, 28), count * 4, "export address table");
        for (Rva i = 0; i < count; ++i) {
            const auto target = number<Rva>(eat, i * 4);
            if (!target) continue; // An ordinal gap is never a pointer to the DOS header.
            auto& e = out[i];
            e.ordinal = static_cast<Ordinal>(first + i);
            if (target < dir.rva || target - dir.rva >= dir.size) {
                section(target, 1, "export");
                e.rva = target;
                continue;
            }
            e.forwarder = name(target, "forwarder", dir.rva + dir.size - target);
            const auto dot = e.forwarder.rfind('.');
            if (!dot || dot == std::string::npos || dot + 1 == e.forwarder.size())
                fail("invalid export forwarder");
            if (e.forwarder[dot + 1] == '#') {
                const auto* begin = e.forwarder.data() + dot + 2;
                const auto* end = e.forwarder.data() + e.forwarder.size();
                Ordinal ordinal;
                const auto result = std::from_chars(begin, end, ordinal);
                if (result.ec != std::errc{} || result.ptr != end)
                    fail("invalid forwarder ordinal");
            }
        }
    }

    if (named) {
        const auto names = bytes(number<Rva>(d, 32), named * 4, "export names");
        const auto ordinals = bytes(number<Rva>(d, 36), named * 2, "export ordinals");
        // Linkers commonly assign dense ordinals in name order. Validate
        // that order while the names are hot, avoiding three more walks
        // of a large string table (e.g. node.exe).
        bool dense = named == count;
        for (Rva i = 0; i < named; ++i) {
            const auto index = number<Ordinal>(ordinals, 2 * i);
            if (index >= count) fail("invalid export ordinal");
            const auto& e = out[index];
            if (!e.rva && e.forwarder.empty()) fail("named export has no target");
            auto symbol = name(number<Rva>(names, i * 4), "export name");
            if (dense && (index != i || (i && out[i-1].name >= symbol))) dense = false;
            if (e.name.empty()) {
                out[index].name = std::move(symbol);
            } else {
                // Multiple names can refer to one ordinal.
                account(e.forwarder.size());
                out.push_back({std::move(symbol), e.ordinal, e.rva, e.forwarder});
            }
        }
        if (dense) return; // first_named_ is zero, every ordinal is present
    }
    std::erase_if(out, [](const auto& e) { return !e.rva && e.forwarder.empty(); });
    const auto before = [](const auto& a, const auto& b) { return a.name < b.name; };
    if (!std::is_sorted(out.begin(), out.end(), before)) sort_unordered(out, before);
    // Ordinal-only entries sort before the PE name table. Aliases have
    // their own entry even when two names select the same ordinal.
    image_.first_named_ = out.size() - named;
    bool dense = true;
    for (std::size_t i = 0; i < out.size(); ++i) {
        dense &= out[i].ordinal == first + i;
        if (i && !out[i].name.empty() && out[i - 1].name == out[i].name) fail("duplicate export name");
    }
    if (!dense) {
        // Keep the first name in export order for an aliased ordinal.
        auto& index = image_.ordinal_index_;
        index.assign(count, UINT32_MAX);
        for (auto i = out.size(); i-- > 0;) index[out[i].ordinal - first] = static_cast<Rva>(i);
    }
}

void PeReader::tls() {
    const auto dir = h_.dir(pe::dir_tls);
    if (!dir.size) return;
    // The Windows loader reads IMAGE_TLS_DIRECTORY64 without trusting the
    // directory size field; some linkers (TinyCC) record a smaller size.
    const auto d = bytes(dir.rva, 40, "truncated TLS directory");
    const auto begin = number<Va>(d);
    const auto end = number<Va>(d, 8);
    const auto index = number<Va>(d, 16);
    const auto callbacks = number<Va>(d, 24);
    auto& tls = image_.tls_.emplace();
    tls.zero_fill = number<Rva>(d, 32);
    const auto alignment = (number<Rva>(d, 36) >> 20) & 15;
    if (alignment == 15) fail("invalid TLS alignment");
    tls.alignment = alignment ? 1u << (alignment - 1) : 16u;
    auto rva = [&](Va address, Va size, string_view what) -> Rva {
        if (address < h_.image_base || !contains(h_.size_of_image, address - h_.image_base, size))
            fail(std::string(what) + " outside image");
        const auto relative = static_cast<Rva>(address - h_.image_base);
        section(relative, size, what);
        return relative;
    };
    constexpr Va max_tls = 16u << 20;
    if (end < begin || end - begin > max_tls || tls.zero_fill > max_tls - (end - begin))
        fail("invalid TLS allocation size");
    // Free Pascal emits an empty template whose bounds both name ImageBase.
    if (end > begin) {
        tls.template_size = static_cast<Rva>(end - begin);
        tls.template_rva = rva(begin, tls.template_size, "TLS template");
    }
    tls.index_rva = rva(index, 4, "TLS index");
    if (!(section_rights(section(tls.index_rva, 4, "TLS index")) & Write))
        fail("TLS index is not writable");
    if (callbacks) {
        const auto table = rva(callbacks, 8, "TLS callbacks");
        for (Va i = 0; i < 4096; ++i) {
            const auto pointer = number<Va>(bytes(table + i * 8, 8, "TLS callbacks"));
            if (!pointer) return;
            const auto callback = rva(pointer, 1, "TLS callback");
            if (!(section_rights(section(callback, 1, "TLS callback")) & Execute))
                fail("TLS callback is not executable");
            tls.callbacks.push_back(callback);
        }
        fail("unterminated TLS callbacks");
    }
}

void PeReader::exceptions() {
    const auto dir = h_.dir(pe::dir_exception);
    if (!dir.size) return;
    if (dir.rva % 4 || dir.size % 12) fail("invalid exception directory size or alignment");
    // A packed image (UPX, rufus.exe) points the directory into zero-filled
    // space its stub fills in before any code there runs. Windows reads
    // .pdata only when unwinding, and the unwinder validates every entry
    // it reads from guest memory, so record such a table unchecked.
    const auto& home = section(dir.rva, dir.size, "exception directory");
    if (!contains(home.raw_size, dir.rva - home.rva, dir.size)) {
        image_.exception_directory_ = {dir.rva, dir.size};
        return;
    }
    const auto table = bytes(dir.rva, dir.size, "exception directory");
    Rva prior_start = 0, prior_end = 0;
    // Most tables alternate between the same two sections for thousands
    // of rows. Cache the executable extent and the raw (not zero-filled)
    // unwind extent separately. headers() bounded both by SizeOfImage.
    Rva code_lo = 0, code_hi = 0, unwind_lo = 0, unwind_hi = 0;
    const auto check_function = [&](Rva start, Rva end) {
        if (start >= code_lo && end <= code_hi) return;
        const auto& s = section(start, end - start, "exception function");
        if (!(section_rights(s) & Execute)) fail("invalid exception function range");
        code_lo = s.rva;
        code_hi = s.rva + extent(s);
    };
    const auto check_unwind = [&](Rva info, Rva size) {
        if (info >= unwind_lo && Va{info} + size <= unwind_hi) return;
        const auto& s = raw_section(info, size, "unwind info");
        unwind_lo = s.rva;
        unwind_hi = s.rva + s.raw_size;
    };
    bool unsorted = false;
    const auto* const table_ptr = table.data();
    const auto table_size = table.size();
    for (std::size_t i = 0; i < table_size; i += 12) {
        std::array<Rva, 3> row;
        std::memcpy(&row, table_ptr + i, 12);
        const auto [start, end, unwind] = row;
        // Normal, disjoint functions with direct unwind data in the
        // already checked sections need no linker-specific handling.
        if (start >= prior_end && start < end && start >= code_lo && end <= code_hi &&
            !(unwind & 1) && unwind >= unwind_lo && Va{unwind} + 4 <= unwind_hi) {
            prior_start = start;
            prior_end = end;
            continue;
        }
        // GNU ld keeps the slots of garbage-collected functions as empty
        // [0,0) entries at the front of the sorted table. They never match
        // a PC, so the lookup's binary search passes over them.
        if (!start && !end && !prior_end) continue;
        // GNU ld also emits zero-length entries for empty functions, either
        // directly after the previous function or, after section padding,
        // further on (VLC's libvlccore.dll), or behind the function that
        // starts at the same place (LAVFilters' avcodec-lav-61.dll). They
        // never match a PC, so the lookup's binary search passes over them
        // wherever they sit.
        if (start == end && (start >= prior_end || start == prior_start)) continue;
        // lld lists a function again when identical functions were folded
        // (blender.exe). Either entry describes the same code.
        if (i && start == prior_start && end == prior_end) continue;
        if (start >= end || (start >= prior_start && start < prior_end))
            fail("invalid exception function range");
        check_function(start, end);
        if (start < prior_start) {
            unsorted = true;
            break; // validate the entire private sorted table below
        }
        // Bit zero indicates an indirect RUNTIME_FUNCTION, not UNWIND_INFO.
        // Windows does not validate unwind data at load time. A few linker
        // outputs contain unaligned entries; they only matter if unwound.
        check_unwind(unwind & ~1u, unwind & 1 ? 12u : 4u);
        prior_start = start;
        prior_end = end;
    }
    if (unsorted) {
        // Go 1.24 can emit disjoint ranges out of RVA order. The unwinder
        // binary searches guest memory, so overlay the sorted records there
        // too. Only reorder independent entries, never address-dependent
        // fixups, indirect chains, or overlapping/ambiguous ranges.
        auto& contents = *image_.contents_;
        const auto& fixups = contents.relocations;
        const auto fixup = std::partition_point(fixups.begin(), fixups.end(),
            [&](const auto& r) { return Va{r.rva} + r.width() <= dir.rva; });
        if (fixup != fixups.end() && fixup->rva < Va{dir.rva} + dir.size)
            fail("relocation in unordered exception table");
        auto& sorted = contents.sorted_exceptions;
        static_assert(sizeof(sorted.front()) == 12);
        sorted.resize(table_size / 12);
        // Go interleaves an ordered group of high RVAs with the ordinary
        // functions. Check each group while splitting the private copy.
        const auto split = number<Rva>(table, table_size - 12);
        auto low = sorted.begin(), high = sorted.end();
        bool ordered = true;
        for (std::size_t i = 0; i < table_size; i += 12) {
            std::array<Rva, 3> row;
            std::memcpy(&row, table_ptr + i, sizeof row);
            if (row[0] <= split) {
                if (low != sorted.begin() && (low - 1)->front() > row[0]) ordered = false;
                *low++ = row;
            } else {
                if (high != sorted.end() && high->front() > row[0]) ordered = false;
                *--high = row;
            }
        }
        if (ordered) std::reverse(high, sorted.end());
        else std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a[0] < b[0]; });
        prior_end = 0;
        for (const auto& [start, end, unwind] : sorted) {
            if (start >= end || start < prior_end || (unwind & 1))
                fail("invalid exception function range");
            check_function(start, end);
            check_unwind(unwind, 4);
            prior_end = end;
        }
        contents.segments.push_back({dir.rva, {reinterpret_cast<const std::uint8_t*>(sorted.data()), table_size}});
    }
    image_.exception_directory_ = {dir.rva, dir.size};
}

PeImage PeImage::parse(Bytes file) {
    return parse(std::vector<std::uint8_t>(file.begin(), file.end()));
}

PeImage PeImage::parse(std::vector<std::uint8_t>&& file) {
    const auto owner = std::make_shared<const std::vector<std::uint8_t>>(std::move(file));
    return PeReader(*owner, owner).parse();
}

PeImage PeImage::load(const std::filesystem::path& path) {
    // Both mmap and pread are positional. In particular, do not seek the
    // inherited /dev/fd image just to discover its length.
    struct Input {
        int fd;
        ~Input() { if (fd >= 0) close(fd); }
    } input{open(path.c_str(), O_RDONLY | O_CLOEXEC)};
    if (input.fd < 0) fail("cannot open " + path.string());
    struct stat status{};
    if (fstat(input.fd, &status) || status.st_size <= 0 || static_cast<Va>(status.st_size) > max_image)
        fail("invalid file size for " + path.string());
    return load(input.fd, static_cast<std::size_t>(status.st_size), {});
}

PeImage PeImage::load(int descriptor, std::size_t size, std::shared_ptr<const void> lease) {
    if (!size || size > max_image) fail("invalid PE file size");
    // A resilient mapping reads zeros instead of faulting when another
    // process cuts the file.
    if (auto* const at = mmap(nullptr, size, PROT_READ, MAP_PRIVATE | MAP_RESILIENT_MEDIA, descriptor, 0);
        at != MAP_FAILED) {
        const std::shared_ptr<void> file(at, [size](void* p) { munmap(p, size); });
        auto image = PeReader({static_cast<const std::uint8_t*>(at), size}, file).parse();
        // Measurement only: TRANSMUTE_LAZY_IMAGE=0 copies all of it at once.
        const char* lazy = std::getenv("TRANSMUTE_LAZY_IMAGE");
        image.lazy_ = !lazy || lazy[0] != '0';
        image.lease_ = std::move(lease);
        return image;
    }
    const std::shared_ptr<std::uint8_t[]> file(new std::uint8_t[size]);
    for (std::size_t offset = 0; offset < size;) {
        const auto n = pread(descriptor, file.get() + offset, size - offset, static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) fail("cannot read PE file");
        offset += static_cast<std::size_t>(n);
    }
    auto image = PeReader({file.get(), size}, file).parse();
    image.lease_ = std::move(lease);
    return image;
}

const std::vector<PeExport>& PeImage::exports() const noexcept {
    if (!dense_exports_) return exports_;
    auto& dense = *dense_exports_;
    std::call_once(dense.once,[&] {
        dense.expanded.reserve(dense.rows.size());
        for (const auto& row : dense.rows) {
            const auto ordinal = static_cast<Ordinal>(ordinal_base_ + dense.expanded.size());
            dense.expanded.push_back({std::string(dense.name(row)),ordinal,row.target,{}});
        }
    });
    return dense.expanded;
}

std::optional<PeImage::ExportTarget> PeImage::export_target(string_view name, Ordinal ordinal,
                                                            std::optional<Ordinal> hint) const {
    if (dense_exports_) {
        if (const auto* row = dense_exports_->find(name, ordinal - ordinal_base_, hint))
            return ExportTarget{row->target, {}};
    } else if (const auto* entry = find_export(name, ordinal, hint)) {
        return ExportTarget{entry->rva, entry->forwarder};
    }
    return {};
}

const PeExport* PeImage::find_export(string_view name, Ordinal ordinal, std::optional<Ordinal> hint) const {
    if (dense_exports_) {
        const auto& dense = *dense_exports_;
        const auto* row = dense.find(name, ordinal - ordinal_base_, hint);
        return row ? &exports()[row-dense.rows.data()] : nullptr;
    }
    if (name.empty()) {
        auto index = ordinal - ordinal_base_;
        if (!ordinal_index_.empty()) {
            if (index >= ordinal_index_.size()) return nullptr;
            index = ordinal_index_[index];
        }
        return index < exports_.size() ? &exports_[index] : nullptr;
    }
    if (first_named_ >= exports_.size()) return nullptr;
    if (hint && *hint < exports_.size() - first_named_) {
        const auto& candidate = exports_[first_named_ + *hint];
        if (candidate.name == name) return &candidate;
    }
    const auto it = std::lower_bound(exports_.begin() + first_named_, exports_.end(), name,
        [](const auto& e, string_view n) { return e.name < n; });
    return it != exports_.end() && it->name == name ? &*it : nullptr;
}

void PeImage::Contents::copy(Va rva, std::span<std::byte> out, Va delta) const {
    const Va end = rva + out.size();
    for (const auto& s : segments) {
        const auto from = std::max<Va>(s.rva, rva), to = std::min<Va>(s.rva + s.data.size(), end);
        if (from < to) std::memcpy(out.data() + (from - rva), s.data.data() + (from - s.rva), to - from);
    }
    if (!delta) return;
    auto target = std::partition_point(relocations.begin(), relocations.end(),
        [&](const auto& r) { return Va{r.rva} + r.width() <= rva; });
    for (; target != relocations.end() && target->rva < end; ++target) {
        if (target->rva >= rva && Va{target->rva} + target->width() <= end) {
            auto* slot = out.data() + (target->rva - rva);
            if (target->wide) {
                Va value;
                std::memcpy(&value, slot, sizeof value);
                value += delta;
                std::memcpy(slot, &value, sizeof value);
            } else {
                Rva value;
                std::memcpy(&value, slot, sizeof value);
                value += static_cast<Rva>(delta);
                std::memcpy(slot, &value, sizeof value);
            }
            continue;
        }
        const auto from = std::max<Va>(target->rva, rva), to = std::min<Va>(Va{target->rva} + target->width(), end);
        Va value{};
        const auto bytes = std::as_writable_bytes(std::span(&value, 1)).first(target->width());
        // An operand can reach over an end of `out`. Add to all of it.
        copy(target->rva, bytes, 0);
        value += delta; // the low half is all that a 32-bit target takes
        std::memcpy(out.data() + (from - rva), bytes.data() + (from - target->rva), to - from);
    }
}

void PeImage::map(Memory& memory, Va base) const {
    check_base(base, size_);
    const auto delta = base - preferred_base_;
    if (delta && !relocatable_) fail("image has no usable relocations");
    constexpr Va unit = Memory::image_unit;
    std::vector<bool> backed((size_ + unit - 1) / unit);
    const auto mark = [&](Va rva, Va size) {
        for (auto i = rva / unit; i <= (rva + size - 1) / unit; ++i) backed[i] = true;
    };
    for (const auto& segment : contents_->segments) mark(segment.rva, segment.data.size());
    if (delta && !contents_->relocations.empty()) {
        // File-backed units already get all their fixups at fill time.
        // Only a fixup touching an otherwise zero unit can add work.
        const auto& relocations = contents_->relocations;
        for (std::size_t i = 0; i < backed.size(); ++i) {
            if (backed[i]) continue;
            const auto target = std::partition_point(relocations.begin(), relocations.end(),
                [&](const auto& r) { return Va{r.rva} + r.width() <= i * unit; });
            backed[i] = target != relocations.end() && target->rva < (i+1) * unit;
        }
    }
    // Gaps remain reserved and inaccessible even within one native 16 KiB page.
    memory.map_image(base, page_rights_, std::move(backed),
        [contents = contents_, delta](std::size_t rva, std::span<std::byte> out) { contents->copy(rva, out, delta); },
        lazy_);
}

void PeImage::bind(Memory& memory, Va base, const ImportResolver& resolve,
                   const ModuleResolver& eager_delay) const {
    bind_imports(memory, base, [&](const PeImport& item) {
        return resolve(item.dll, item.symbol, item.ordinal);
    }, eager_delay);
}

void PeImage::bind_imports(Memory& memory, Va base, const std::function<Va(const PeImport&)>& resolve,
                           const ModuleResolver& eager_delay) const {
    check_base(base, size_);
    std::vector<std::pair<Rva, Va>> patches;
    patches.reserve(imports_.size());
    std::set<Rva> delay_handles;
    for (const auto& item : imports_) {
        if (item.delayed) {
            if (!eager_delay) continue;
            if (delay_handles.insert(item.module_handle_rva).second) {
                const auto handle = eager_delay(item.dll);
                if (!handle) fail("unresolved delay module " + item.dll);
                patches.emplace_back(item.module_handle_rva, handle);
            }
        }
        const auto value = resolve(item);
        if (!value) {
            const auto symbol = item.symbol.empty() ? "#" + std::to_string(item.ordinal) : item.symbol;
            fail("unresolved import " + item.dll + "!" + symbol);
        }
        patches.emplace_back(item.iat_rva, value);
    }
    // Keep resolver order, then validate the entire IAT before changing
    // any rights. A slot can straddle two pages, even in a sorted table.
    const auto before = [](const auto& a, const auto& b) { return a.first < b.first; };
    if (!std::is_sorted(patches.begin(), patches.end(), before)) sort_unordered(patches, before);
    std::vector<std::pair<Va, unsigned>> pages;
    Rva end = 0;
    for (const auto& [rva, _] : patches) {
        if (rva + 8 == end) fail("duplicate import address");
        if (rva < end) fail("overlapping import addresses");
        end = rva + 8;
        // The sorted, disjoint slots usually occupy one IAT page.
        if (!pages.empty() && base + end - 1 - pages.back().first < page_size) continue;
        const Va last = (base + end - 1) & ~(page_size - 1);
        for (Va page = (base + rva) & ~(page_size - 1); page <= last; page += page_size)
            if (pages.empty() || pages.back().first != page) pages.emplace_back(page, None);
    }

    auto changed = pages.begin();
    auto restore = [&] {
        // Skip pages already RW and coalesce contiguous pages with identical
        // prior rights into a single memory.protect() call.
        for (auto it = pages.begin(); it != changed;) {
            if (it->second == (Read | Write)) { ++it; continue; }
            const Va start = it->first;
            const unsigned rights = it->second;
            Va len = page_size;
            ++it;
            while (it != changed && it->first == start + len && it->second == rights) {
                len += page_size;
                ++it;
            }
            memory.protect(start, len, rights);
        }
    };
    try {
        for (; changed != pages.end(); ++changed)
            changed->second = memory.protect(changed->first, page_size, Read | Write);
        Memory::Batch batch(memory);
        std::byte* page = nullptr;
        Va page_base = 0;
        for (const auto& [rva, value] : patches) {
            const auto address = base + rva;
            // Reuse a checked private page only while the VM lock pins it.
            // Aligned slots cannot cross its end. Keep each store atomic
            // for guest threads using direct loads during DLL binding.
            if (page && address - page_base < page_size && !(address & 7)) {
                __atomic_store_n(reinterpret_cast<Va*>(page + (address-page_base)), value, __ATOMIC_RELEASE);
            } else {
                page = batch.write_page(address, &value, sizeof value);
                if (!batch.held()) page = nullptr;
                page_base = address & ~(page_size-1);
            }
        }
    } catch (...) {
        restore();
        throw;
    }
    restore();
}

} // namespace transmute::win64
