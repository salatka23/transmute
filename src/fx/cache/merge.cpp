// Main-file publication and journal merging (owner: cache).
//
// Writers of <stem>.fxc hold <stem>.lock (exclusive, delete-on-close), write
// <stem>.t<pid>.tmp and rename it over the main file. Readers map main files
// with FILE_SHARE_DELETE, so a rename never disturbs a running process: it
// keeps its old mapping, new processes see the new file. A journal can be
// merged only once its writer has closed it (opening it without write
// sharing fails while the owner is alive); merged journals are deleted.
// The new main file reaches the disk before the rename and the journals go
// only after it, so a killed writer or a power loss leaves the old or the new
// main file, and journals not yet deleted are folded again later (records
// with the same start are kept once).
// Large main files are folded by a helper process (fold_stem), claimed by
// <stem>.fold (claim_fold) so exiting processes ask for one helper at a time.

#include "fx/cache/cache_internal.hpp"
#include "fx/cache/format.hpp"
#include "fx/cache/pe_view.hpp"
#include "fx/host/file.hpp"
#include "fx/host/process.hpp"
#include "fx/host/thread.hpp"
#include "fx/host/time.hpp"

#include <algorithm>
#include <atomic>
#include <cwctype>
#include <system_error>
#include <thread>
#include <vector>

namespace transmute::fx::cache_detail {
namespace {

using cachefmt::FileHeader;
using cachefmt::Key;
using cachefmt::RecordRef;
using cachefmt::RecordView;

namespace file = host::file;

constexpr std::uint64_t kSecond = 10'000'000ULL;  // host::wall_time() units (FILETIME)
constexpr std::uint64_t kStaleKeyAge = 7ULL * 24 * 3600 * kSecond;
constexpr std::uint64_t kStaleTempAge = 3600ULL * kSecond;
constexpr std::uint64_t kFoldLeaseAge = 120ULL * kSecond;   // a helper killed before it finished

std::wstring hex16(std::uint64_t value) {
    static constexpr wchar_t kDigits[] = L"0123456789abcdef";
    std::wstring s(16, L'0');
    for (int i = 15; i >= 0; --i) {
        s[static_cast<std::size_t>(i)] = kDigits[value & 15];
        value >>= 4;
    }
    return s;
}

std::wstring lower(std::wstring s) {
    for (wchar_t& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

std::wstring directory_of(const std::wstring& path) {
    const std::size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring(L".") : path.substr(0, slash);
}

std::uint64_t now_filetime() { return host::wall_time(); }

class HandleSink final : public cachefmt::FileSink {
public:
    explicit HandleSink(file::File handle) : handle_(handle) { buffer_.reserve(kBuffer); }
    bool write(const void* data, std::size_t size) override {
        if (!ok_) return false;
        const auto* p = static_cast<const std::uint8_t*>(data);
        if (buffer_.size() + size > kBuffer && !flush()) return false;
        if (size >= kBuffer) return ok_ = raw(p, size);
        buffer_.insert(buffer_.end(), p, p + size);
        return true;
    }
    bool write_at(std::uint64_t offset, const void* data, std::size_t size) override {
        if (!flush()) return false;
        if (!file::seek(handle_, offset)) return ok_ = false;
        ok_ = raw(static_cast<const std::uint8_t*>(data), size);
        file::seek_end(handle_);
        return ok_;
    }
    bool flush() {
        if (ok_ && !buffer_.empty()) {
            ok_ = raw(buffer_.data(), buffer_.size());
            buffer_.clear();
        }
        return ok_;
    }

private:
    static constexpr std::size_t kBuffer = 1u << 20;
    bool raw(const std::uint8_t* p, std::size_t size) { return file::write_all(handle_, p, size); }
    file::File handle_;
    std::vector<std::uint8_t> buffer_;
    bool ok_ = true;
};

file::File try_lock(const std::wstring& stem) {
    return file::open(stem + L".lock", file::kRead | file::kWrite, file::kShareNone, file::Create::open_always,
                      file::Flags::lock_file);
}

file::File lock_with_wait(const std::wstring& stem, unsigned wait_ms) {
    const std::uint64_t deadline = host::monotonic_ms() + wait_ms;
    for (;;) {
        file::File lock = try_lock(stem);
        if (lock || host::monotonic_ms() >= deadline) return lock;
        host::sleep_ms(10);
    }
}

// <stem>.lock held.
bool publish_main_locked(const std::wstring& stem, const Key& key, std::uint64_t generation,
                         std::span<const RecordRef> records, cachefmt::BuildResult* result, std::wstring* error,
                         const wchar_t* extension = L".fxc") {
    const std::wstring temp = stem + L".t" + hex16(host::process_id()).substr(8) + L".tmp";
    const std::wstring target = stem + extension;
    file::File out = file::open(temp, file::kWrite, file::kShareNone, file::Create::create_always,
                                file::Flags::sequential);
    if (!out) {
        if (error) *error = L"cannot create " + temp;
        return false;
    }
    HandleSink sink(out);
    // On the disk before the rename: after a power loss the main file is the
    // old one or the complete new one (journals are deleted only after this).
    const bool written =
        cachefmt::build_main(key, generation, records, sink, result) && sink.flush() && file::flush_to_disk(out);
    file::close(out);
    if (!written) {
        file::remove(temp);
        if (error) *error = L"cannot write " + temp;
        return false;
    }
    for (int attempt = 0; attempt < 50; ++attempt) {
        if (file::rename_replace(temp, target)) return true;
        host::sleep_ms(2);
    }
    file::remove(temp);
    if (error) *error = L"cannot replace " + target;
    return false;
}

void delete_matching(const std::wstring& pattern, const std::wstring& keep_lower, std::uint64_t min_age) {
    const std::wstring directory = directory_of(pattern);
    const std::uint64_t now = now_filetime();
    for (const file::Entry& entry : file::list(pattern)) {
        if (entry.directory) continue;
        const std::wstring name = lower(entry.name);
        if (!keep_lower.empty() && name.rfind(keep_lower, 0) == 0) continue;
        const std::uint64_t written = entry.write_time;
        if (now > written && now - written >= min_age) file::remove(directory + L"\\" + entry.name);
    }
}

// Removes files of the same module under other keys (old translator ABI,
// other options, older image versions) once unused for a week, and stale
// temporary files and fold claims left by crashed writers and helpers.
void collect_garbage(const std::wstring& stem) {
    const std::wstring directory = directory_of(stem);
    const std::wstring file = stem.substr(directory.size() + 1);
    const std::size_t dot = file.rfind(L'.');
    if (dot == std::wstring::npos) return;
    const std::wstring module = file.substr(0, dot);
    const std::wstring own = lower(file) + L".";
    delete_matching(directory + L"\\" + module + L".*.fxc", own, kStaleKeyAge);
    delete_matching(directory + L"\\" + module + L".*.fxj", own, kStaleKeyAge);
    delete_matching(directory + L"\\" + module + L".*.fxa", own, kStaleKeyAge);
    delete_matching(directory + L"\\" + module + L".*.tmp", std::wstring(), kStaleTempAge);
    delete_matching(directory + L"\\" + module + L".*.fold", std::wstring(), kStaleTempAge);
}

struct Journal {
    file::File handle = nullptr;
    const std::uint8_t* view = nullptr;
    std::size_t size = 0;
    std::uint64_t time = 0;
    bool valid = false;
};

void close_journal(Journal& j, bool remove) {
    if (j.view) file::unmap(j.view);
    j.view = nullptr;
    if (j.handle) {
        // Removes the name even while other processes map the journal.
        if (remove) file::mark_deleted(j.handle);
        file::close(j.handle);
        j.handle = nullptr;
    }
}

const std::uint8_t* map_handle(file::File handle, std::size_t& size) {
    std::uint64_t length = 0;
    if (!file::size(handle, length) || length == 0) return nullptr;
    const std::uint8_t* view = file::map_read_only(handle);
    if (!view) return nullptr;
    size = static_cast<std::size_t>(length);
    return view;
}

void collect_main_records(const cachefmt::MainView& main, std::vector<RecordRef>& refs) {
    const std::size_t begin = static_cast<std::size_t>(main.records_offset);
    const std::size_t end = static_cast<std::size_t>(main.records_offset + main.records_size);
    cachefmt::walk_records(main.data, begin, end, true, [&](std::size_t offset, const RecordView& view) {
        refs.push_back({main.data + offset, view.header->size});
    });
}

// A closed journal is one independent chain: a bad record cuts off *that*
// chain only. Keep the references in input order even when validation
// finishes out of order. build_main uses that order both for first use and
// to break ties between records of the same tier.
bool collect_records(const cachefmt::MainView& main, const std::vector<Journal>& journals,
                     std::uint64_t journal_bytes, bool helper, std::vector<RecordRef>& refs) {
    const auto collect = [](const Journal& j, std::vector<RecordRef>& out) {
        if (!j.valid) return;
        cachefmt::walk_records(j.view, sizeof(FileHeader), j.size, true, [&](std::size_t offset, const RecordView& view) {
            out.push_back({j.view + offset, view.header->size});
        });
    };
    // Never start or join threads on the guest's exit path (loader lock).
    // Bound the extra workers by affinity and the amount of independent work.
    constexpr std::size_t kMinBytes = 2u << 20;
    const std::size_t workers = helper && journal_bytes >= kMinBytes
        ? std::min<std::size_t>({4, host::available_processors(), journals.size() + (main.data ? 1u : 0u),
                                 (journal_bytes + main.records_size) / kMinBytes})
        : 1;
    if (workers <= 1) {
        if (main.data) collect_main_records(main, refs);
        for (const Journal& j : journals) collect(j, refs);
        return true;
    }

    struct alignas(64) Part { std::vector<RecordRef> refs; };
    std::vector<Part> parts(journals.size());
    std::atomic<std::size_t> next{0};
    std::atomic<bool> failed{false};
    const auto run = [&] {
        try {
            for (;;) {
                const auto i = next.fetch_add(1, std::memory_order_relaxed);
                if (i >= journals.size()) return;
                if (!journals[i].valid) continue;
                auto& out = parts[i].refs;
                out.reserve(std::min<std::size_t>(journals[i].size / 1024, 65536));
                collect(journals[i], out);
            }
        } catch (...) {
            // A worker allocation failure must never publish a partial fold.
            failed.store(true, std::memory_order_relaxed);
        }
    };
    {
        std::vector<std::jthread> pool;
        try {
            for (std::size_t i = 1; i < workers; ++i) pool.emplace_back(run);
        } catch (const std::system_error&) {
            // Thread creation failed. The caller also runs the queue.
        }
        if (main.data) collect_main_records(main, refs);
        run();
    }
    if (failed.load(std::memory_order_relaxed)) return false;
    std::size_t total = refs.size();
    for (const auto& part : parts) total += part.refs.size();
    refs.reserve(total);
    for (const auto& part : parts) refs.insert(refs.end(), part.refs.begin(), part.refs.end());
    return true;
}

} // namespace

bool ensure_directory(const std::wstring& path) {
    const file::Directory made = file::create_directory(path);
    if (made == file::Directory::created || made == file::Directory::exists) return true;
    if (made != file::Directory::parent_missing) return false;
    const std::size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos || slash < 3) return false;
    if (!ensure_directory(path.substr(0, slash))) return false;
    const file::Directory again = file::create_directory(path);
    return again == file::Directory::created || again == file::Directory::exists;
}

bool write_main(const std::wstring& stem, const Key& key, std::span<const RecordRef> records, bool include_existing,
                cachefmt::BuildResult* result, std::wstring* error, const wchar_t* extension) {
    if (!ensure_directory(directory_of(stem))) {
        if (error) *error = L"cannot create cache directory " + directory_of(stem);
        return false;
    }
    file::File lock = lock_with_wait(stem, 30'000);
    if (!lock) {
        if (error) *error = L"cache file is locked: " + stem + L".lock";
        return false;
    }
    std::vector<RecordRef> refs;
    pe::MappedFile main_file;
    std::uint64_t generation = 1;
    cachefmt::MainView main;
    if (include_existing && main_file.open(stem + extension, false) &&
        cachefmt::open_main(main_file.data(), main_file.size(), key, main)) {
        collect_main_records(main, refs);
        generation = main.header->generation + 1;
    }
    if (!refs.empty()) {
        refs.insert(refs.end(), records.begin(), records.end());
        records = refs;
    }
    const bool ok = publish_main_locked(stem, key, generation, records, result, error, extension);
    main_file.close();
    file::close(lock);
    if (ok) collect_garbage(stem);
    return ok;
}

static bool merge_stem_impl(const std::wstring& stem, bool force, bool settled, bool helper) {
    file::File lock = try_lock(stem);
    if (!lock) return false;  // another process is merging
    const std::wstring directory = directory_of(stem);
    const std::wstring digest = lower(stem.substr(stem.rfind(L'.') + 1));

    std::vector<Journal> journals;
    for (const file::Entry& entry : file::list(stem + L".j*.fxj")) {
        if (entry.directory) continue;
        Journal j;
        // No write sharing: fails while the owning process still has it open.
        j.handle = file::open(directory + L"\\" + entry.name, file::kRead | file::kDelete, file::kRead | file::kDelete,
                              file::Create::open_existing, file::Flags::normal);
        if (!j.handle) continue;
        j.time = entry.write_time;
        j.view = map_handle(j.handle, j.size);
        journals.push_back(j);
    }
    auto finish = [&](bool remove_journals, bool result) {
        for (Journal& j : journals) close_journal(j, remove_journals || !j.valid);
        file::close(lock);
        return result;
    };
    if (journals.empty()) return finish(false, false);

    // Files of another cache format (an older or newer fx build sharing the
    // directory) are left alone: their records do not decode here, and the
    // merge would replace their main file with the journals' records only.
    const auto keep_all = [&] {
        for (Journal& j : journals) j.valid = true;
        return finish(false, false);
    };
    pe::MappedFile main_file;
    FileHeader main_header{};
    cachefmt::MainView main;
    const bool main_parsed =
        main_file.open(stem + L".fxc", false) &&
        cachefmt::parse_header(main_file.data(), main_file.size(), cachefmt::kKindMain, main_header);
    if (main_parsed && main_header.key.format_version != cachefmt::kFormatVersion) return keep_all();
    bool has_main = main_parsed && hex16(main_header.key.digest()) == digest &&
                    cachefmt::open_main(main_file.data(), main_file.size(), main_header.key, main);
    Key key = main_header.key;
    bool have_key = has_main;
    std::uint64_t journal_bytes = 0;
    for (Journal& j : journals) {
        FileHeader h;
        const bool parsed = j.view && cachefmt::parse_header(j.view, j.size, cachefmt::kKindJournal, h);
        if (parsed && h.key.format_version != cachefmt::kFormatVersion) return keep_all();
        j.valid = parsed && hex16(h.key.digest()) == digest && (!have_key || h.key == key);
        if (j.valid && !have_key) {
            key = h.key;
            have_key = true;
        }
        if (j.valid) journal_bytes += j.size - sizeof(FileHeader);
    }
    if (!have_key) return finish(true, false);  // nothing usable: drop the garbage
    if (!force && has_main && !(settled && main_file.size() <= kSettledRewriteBytes)) {
        const std::uint64_t threshold = std::max<std::uint64_t>(merge_min_bytes(), main_file.size() / 8);
        if (journal_bytes < threshold && journals.size() < 8) {
            for (Journal& j : journals) j.valid = true;  // keep them
            return finish(false, false);
        }
    }

    std::vector<RecordRef> refs;
    std::stable_sort(journals.begin(), journals.end(),
                     [](const Journal& a, const Journal& b) { return a.time < b.time; });
    if (!collect_records(main, journals, journal_bytes, helper, refs)) return keep_all();
    const std::uint64_t generation = has_main ? main_header.generation + 1 : 1;
    const bool ok = publish_main_locked(stem, key, generation, refs, nullptr, nullptr);
    main_file.close();
    if (!ok) {
        for (Journal& j : journals) j.valid = true;  // keep for a later attempt
        return finish(false, false);
    }
    finish(true, true);
    collect_garbage(stem);
    return true;
}

bool merge_stem(const std::wstring& stem, bool force, bool settled) {
    return merge_stem_impl(stem, force, settled, false);
}

bool claim_fold(const std::wstring& stem) {
    const std::wstring marker = stem + L".fold";
    std::uint64_t written = 0;
    const std::uint64_t now = now_filetime();
    if (file::attributes(marker, nullptr, &written) && now >= written && now - written < kFoldLeaseAge) return false;
    // Free (no merge or fold holds it) and writable.
    file::File lock = try_lock(stem);
    if (!lock) return false;
    file::File claim = file::open(marker, file::kWrite, file::kRead | file::kDelete, file::Create::create_always,
                                  file::Flags::normal);
    file::close(lock);
    if (!claim) return false;
    const bool written_now = file::write_all(claim, "f", 1);   // sets the write time the lease runs from
    file::close(claim);
    return written_now;
}

void release_fold(const std::wstring& stem) { file::remove(stem + L".fold"); }

bool fold_stem(const std::wstring& stem) {
    const bool folded = merge_stem_impl(stem, /*force=*/true, /*settled=*/false, /*helper=*/true);
    release_fold(stem);
    return folded;
}

} // namespace transmute::fx::cache_detail
