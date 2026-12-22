#include "win64/runtime/files.hpp"
#include "win64/host/darwin/state_file.hpp"

#include <algorithm>
#include <array>
#include <barrier>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <vector>

using namespace transmute::win64;
namespace fs = std::filesystem;

namespace {

constexpr unsigned read_access = 0x80000000, write_access = 0x40000000, rw = read_access | write_access;
constexpr unsigned create_new = 1, create_always = 2, open_existing = 3, open_always = 4, truncate_existing = 5;

void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

template<class F> void error(unsigned expected, F&& operation) {
    try { operation(); }
    catch (const FileError& e) {
        if (e.code == expected) return;
        throw std::runtime_error("expected Win32 error " + std::to_string(expected) + ", got " + e.what());
    }
    throw std::runtime_error("missing Win32 error " + std::to_string(expected));
}

struct Scratch {
    fs::path path;
    explicit Scratch(const fs::path& base) {
        path = base / ("win64-fs-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        check(fs::create_directory(path), "cannot create scratch directory");
    }
    ~Scratch() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

std::string bytes(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    check(bool(input), "missing host result");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void first_creators(const fs::path& directory) {
    // O_CREAT with O_NOFOLLOW alone sporadically fails with ENOENT on APFS
    // when two participants try to create the very first lock sidecar.
    const int root = ::open(directory.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    check(root >= 0, "missing lock race scratch");
    constexpr unsigned pairs = 64;
    std::array<ino_t,pairs> inode[2]{};
    std::barrier gate(2);
    auto worker = [&](unsigned owner) {
        for (unsigned i = 0; i < pairs; ++i) {
            const auto leaf = "state-" + std::to_string(i);
            gate.arrive_and_wait();
            const auto fd = darwin::open_state_file(root,leaf.c_str());
            if (fd < 0) continue;
            struct stat st{};
            if (!fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_nlink == 1 && !(st.st_mode & 0077))
                inode[owner][i] = st.st_ino;
            ::close(fd);
        }
    };
    const auto start = std::chrono::steady_clock::now();
    std::thread thread(worker,1);
    worker(0);
    thread.join();
    ::close(root);
    for (unsigned i = 0; i < pairs; ++i)
        check(inode[0][i] && inode[0][i] == inode[1][i], "different or missing lock sidecars");
    std::printf("state_creators=%u state_create_us=%.1f\n",pairs,std::chrono::duration<double,std::micro>(
        std::chrono::steady_clock::now() - start).count());
}

void encoding() {
    check(utf8(u"Привет 🧪") == "Привет 🧪", "UTF-8 conversion");
    check(utf16("文件 🍎") == u"文件 🍎", "UTF-16 conversion");
    const std::string binary("a\0b", 3);
    check(utf8(utf16(binary)) == binary, "embedded NUL lost");
    check(utf8({}).empty() && utf16({}).empty(), "empty conversion");
    for (auto bad : {"\xc0\xaf", "\xed\xa0\x80", "\xf4\x90\x80\x80", "\xe2\x82"})
        error(1113, [&] { utf16(bad); });
    for (char16_t c : {0xd800, 0xdfff}) error(1113, [&] { utf8({&c, 1}); });
}

void paths(Files& files, const fs::path& root) {
    check(files.current_directory() == u"C:\\", "unexpected initial cwd");
    check(files.absolute(u"c:/one/../two/./a") == u"C:\\two\\a", "path normalization");
    check(files.absolute(u"\\\\?\\C:\\long\\file") == u"C:\\long\\file", "extended drive path");
    files.make_directory(u"Данные");
    files.set_current_directory(u"c:\\ДАННЫЕ");
    files.make_directory(u"réSumé");
    files.set_current_directory(u"RE\u0301SUME\u0301");
    auto file = files.open(u"試験 🧪.TXT", rw, 0, create_new);
    check(file->write("ok", 2) == 2, "unicode write");
    file.reset();
    check(bytes(root / "Данные" / "réSumé" / "試験 🧪.TXT") == "ok", "unexpected host Unicode path");
    check(files.info(u"試験 🧪.txt").size == 2, "case insensitive lookup");
    check(files.find(u"*.txt").size() == 1, "wildcard match failed");
    files.set_current_directory(u"..");
    check(files.info(u"résumé").attributes & 0x10, "missing directory attribute");
    error(145, [&] { files.remove(u"résumé", true); });
    files.set_current_directory(u"\\");
    error(183, [&] { files.make_directory(u"данные"); });
    error(3, [&] { files.open(u"missing\\file", read_access, 1, open_existing); });
    error(2, [&] { files.info(u"missing"); });
    error(2, [&] { files.find(u"nothing.*"); });
    error(15, [&] { files.absolute(u"D:\\other"); });
    error(123, [&] { files.absolute(std::u16string_view(u"a\0b", 3)); });
    for (auto name : {u"CON", u"nul.txt", u"COM1", u"LPT².log"})
        error(2, [&] { files.open(name, rw, 0, create_always); });
    for (auto name : {u"file:other", u"f*o", u"f|o"})
        error(123, [&] { files.open(name, rw, 0, create_always); });
}

void confinement(Files& files, const fs::path& root) {
    const auto outside = root.parent_path() / "outside";
    fs::create_directory(outside);
    const auto sentinel = outside / "owned.txt";
    std::ofstream(sentinel) << "unchanged";
    fs::create_directory_symlink(outside, root / "junction");
    fs::create_symlink(sentinel, root / "file-link");
    fs::create_hard_link(sentinel, root / "hard-link");
    // Above the root directory is the root directory, not the host's.
    for (auto name : {u"..\\outside\\owned.txt", u"C:/../outside/owned.txt"}) {
        error(3, [&] { files.open(name, rw, 0, create_always); });
        error(3, [&] { files.info(name); });
        error(3, [&] { files.remove(name); });
    }
    error(53, [&] { files.open(u"\\\\server\\share", rw, 0, create_always); });
    for (auto name : {u"junction/owned.txt", u"file-link", u"hard-link"}) {
        error(5, [&] { files.open(name, rw, 0, create_always); });
        error(5, [&] { files.info(name); });
        error(5, [&] { files.remove(name); });
    }
    error(5, [&] { files.make_directory(u"junction/new"); });
    error(5, [&] { files.move(u"Данные", u"junction/new"); });
    error(5, [&] { files.set_current_directory(u"junction"); });
    check(!fs::exists(outside / "new") && bytes(sentinel) == "unchanged", "prefix escape");
    const auto visible = files.find(u"*");
    check(visible.size() == 1 && (visible.front().attributes & 0x10), "unsafe directory entry exposed");
    fs::remove(root / "hard-link");

    // A native directory cursor is tied to both the prefix and the opened
    // object. A rename followed by path substitution must not retarget it.
    Files foreign(outside);
    auto other = foreign.open(u"C:\\", read_access, 7, open_existing, 0x02000000);
    error(5, [&] { files.find(*other, u"*"); });
    error(5, [&] { files.final_name(*other); });
    files.make_directory(u"folder");
    files.open(u"folder/inside", rw, 7, create_new)->write("owned", 5);
    auto dir = files.open(u"folder", read_access, 7, open_existing, 0x02000000);
    auto metadata = files.open(u"folder", 0x80, 7, open_existing, 0x02000000);
    error(5, [&] { files.find(*metadata,u"*"); });
    error(87, [&] { files.find(*dir,u"..\\*"); });
    files.move(u"folder",u"renamed-dir");
    fs::create_directory_symlink(outside, root / "folder");
    const auto pinned = files.find(*dir,u"*");
    check(pinned.size() == 3 && pinned.back().name == u"inside", "directory cursor escaped by rename");
    fs::remove(root / "folder");
    check(files.final_name(*dir) == u"C:\\renamed-dir", "renamed directory identity");
    auto inside = files.open(u"renamed-dir/inside", read_access, 7, open_existing);
    fs::rename(root / "renamed-dir/inside", outside / "moved");
    error(5, [&] { files.final_name(*inside); });
    fs::remove(outside / "moved");
    files.remove(u"renamed-dir",true);
}

// The byte pattern, FNV-1a checksum and offset-5000 answer come from the
// existing tests/fx/corpus/src/file_io.c and its checked-in Windows result.
void io(Files& files, const fs::path& root) {
    std::vector<unsigned char> data(200'000);
    for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<unsigned char>((i * 7) ^ (i >> 8));
    auto file = files.open(u"Data.bin", rw, 1, create_always);
    check(!file->existed(), "new file existed");
    const auto start = std::chrono::steady_clock::now();
    check(file->write(data.data(), data.size()) == data.size() && file->size() == data.size(), "write");
    check(file->seek(5000, 0) == 5000, "seek to 5000");
    std::array<unsigned char, 16> chunk{};
    constexpr std::array<unsigned char, 16> answer{0xab, 0xac, 0xd5, 0xde, 0xc7, 0xc8, 0xf1, 0xfa,
                                                  0xe3, 0xe4, 0xed, 0x16, 0x1f, 0x00, 0x09, 0x32};
    check(file->read(chunk.data(), chunk.size()) == 16 && chunk == answer, "offset-5000 result");
    check(file->read_at(chunk.data(), 8, 77) == 8 && std::equal(chunk.begin(), chunk.begin()+8, data.begin()+77),
          "overlapped read");
    check(file->seek(0, 1) == 5016, "offset read changed position");
    check(file->seek(-10, 2) == 199990 && file->read(chunk.data(), 16) == 10 && chunk[0] == 119, "short read");
    check(file->read(chunk.data(), 16) == 0, "EOF");
    check(file->write_at("tail", 4, data.size()) == 4 && file->seek(0, 1) == data.size(), "offset write");
    file->flush();
    const auto sample = bytes(root / "Data.bin");
    check(sample.size() == 200004 && sample.substr(200000) == "tail", "host tail mismatch");
    std::uint32_t hash = 2166136261u;
    for (std::size_t i = 0; i < 200000; ++i) hash = (hash ^ static_cast<unsigned char>(sample[i])) * 16777619u;
    check(hash == 0x2de52785, "host checksum mismatch");
    const auto elapsed = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start);
    std::printf("bytes=%zu fnv=%08x io_verify_us=%.1f\n", sample.size(), hash, elapsed.count());

    error(32, [&] { files.open(u"data.BIN", rw, 3, create_always); });
    error(32, [&] { files.open(u"data.BIN", read_access, 1, open_existing); });
    error(32, [&] { files.remove(u"data.bin"); });
    error(32, [&] { files.move(u"data.bin", u"renamed"); });
    check(file->size() == 200004, "share violation truncated file");
    auto reader = files.open(u"data.BIN", read_access, 3, open_existing);
    error(5, [&] { reader->write("bad", 3); });
    error(5, [&] { reader->truncate(); });
    error(131, [&] { reader->seek(-1, 0); });
    error(87, [&] { reader->seek(0, 3); });
    reader.reset();
    file.reset();
    files.move(u"Data.bin", u"DATA.BIN");
    check(files.find(u"data.bin").front().name == u"DATA.BIN", "case-only rename lost spelling");
    files.move(u"data.bin", u"renamed");
    // Existing hidden destinations must fail before truncation. An installer
    // stages updates under a different name, then renames after verification.
    files.make_directory(u"更新");
    auto prior = files.open(u"更新/old", rw, 0, create_new);
    prior->write("previous", 8);
    prior.reset();
    files.set_attributes(u"更新/old", 2);
    error(5, [&] { files.copy(u"renamed", u"更新/old", false); });
    error(5, [&] { files.open(u"更新/old", rw, 0, create_always, 0x80); });
    check(bytes(root / "更新" / "old") == "previous", "hidden destination truncated");
    files.set_attributes(u"更新/old", 0x80);
    files.set_attributes(u"renamed", 1 | 2 | 0x20);
    const auto source_info = files.info(u"renamed");
    files.copy(u"renamed", u"更新/staged", false);
    files.move(u"更新/staged", u"更新/old", true);
    const auto updated = files.info(u"更新/old");
    check(updated.write_time == source_info.write_time && updated.attributes == source_info.attributes &&
          bytes(root / "更新" / "old") == sample, "staged update lost data or metadata");
    files.set_attributes(u"更新/old", 0x80);
    files.remove(u"更新/old");
    files.remove(u"更新", true);
    files.set_attributes(u"renamed", 0x80);
    error(32, [&] { files.copy(u"renamed", u"RENAMED", false); });
    files.copy(u"renamed", u"copy.bin", true);
    check(bytes(root / "copy.bin") == sample, "copied bytes");
    error(80, [&] { files.copy(u"renamed", u"copy.bin", true); });
    error(183, [&] { files.move(u"renamed", u"copy.bin"); });
    check(files.find(u"*.b?n").size() == 1, "single-character wildcard");
    check(files.find(u"*.*").size() == 3, "*.* must include extensionless files");
    files.move(u"renamed", u"copy.bin", true);
    files.set_attributes(u"copy.bin", 1 | 2);
    check((files.info(u"copy.bin").attributes & 3) == 3, "read-only/hidden metadata");
    error(5, [&] { files.open(u"copy.bin", rw, 0, open_existing); });
    error(5, [&] { files.remove(u"copy.bin"); });
    files.set_attributes(u"copy.bin", 0x80);
    file = files.open(u"copy.bin", rw, 0, open_always);
    check(file->existed() && file->size() == 200004, "OPEN_ALWAYS truncated existing file");
    file->seek(3, 0);
    file->truncate();
    check(file->size() == 3, "truncate position");
    constexpr std::uint64_t jan_2024 = 133485408000000000ULL;
    file->set_times(jan_2024, jan_2024, jan_2024);
    auto info = file->info();
    check(info.write_time == jan_2024 && info.access_time == jan_2024 && info.creation_time == jan_2024,
          "FILETIME conversion");
    file.reset();
    file = files.open(u"copy.bin", rw, 0, truncate_existing);
    check(file->size() == 0, "TRUNCATE_EXISTING");
    file.reset();
    files.remove(u"copy.bin");
    error(2, [&] { files.open(u"copy.bin", rw, 0, truncate_existing); });

    auto metadata = files.open(u"Данные", 0x80, 7, open_existing, 0x02000000);
    check(metadata->info().attributes & 0x10, "directory metadata handle");
    error(5, [&] { metadata->read(chunk.data(), 16); });
    error(5, [&] { metadata->set_times(0, 0, jan_2024); });
    auto append = files.open(u"append", 4, 0, create_new);
    append->write("abc", 3);
    append->seek(0, 0);
    append->write("def", 3);
    check(bytes(root / "append") == "abcdef", "FILE_APPEND_DATA ignored");
    error(5, [&] { append->truncate(); });
    append.reset();
    files.remove(u"append");
    auto large = files.open(u"large", rw, 0, create_new);
    constexpr std::uint64_t position = (1ULL << 32) + 77;
    check(large->seek(position, 0) == position, "64-bit position");
    large->write("z", 1);
    check(large->size() == position + 1 && large->read_at(chunk.data(), 2, position - 1) == 2 &&
          chunk[0] == 0 && chunk[1] == 'z', "sparse file beyond 4 GiB");
    large->set_size(8);
    check(large->size() == 8 && large->seek(0, 1) == position+1, "set size changed offset");
    error(87, [&] { large->set_size(-1); });
    large.reset();
    files.remove(u"large");
}

} // namespace

int main(int argc, char** argv) try {
    Scratch scratch(argc > 1 ? fs::path(argv[1]) : fs::current_path());
    const auto root = scratch.path / "drive-c";
    first_creators(scratch.path);
    encoding();
    Files files(root);
    paths(files, root);
    confinement(files, root);
    io(files, root);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "files: %s\n", e.what());
    return 1;
}
