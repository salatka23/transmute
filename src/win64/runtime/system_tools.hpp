#pragma once

// Small Windows programs that others start by name, such as reg.exe. Their
// files in the prefix are stubs, generated here, which call one service of
// this runtime; the program itself is host code that works through the same
// exports as any guest program.
#include "win64/runtime/service_table.hpp"

#include <filesystem>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace transmute::win64::system_tools {

using Context = CoreOps::Context;
using Text = std::u16string;
using View = std::u16string_view;

struct Tool {
    std::string_view path; // in the prefix
    bool console;
    unsigned (*run)(Context&, const std::vector<Text>& arguments); // the exit code
};
std::span<const Tool> tools();

// Adds the stubs that are missing from a prefix with a system folder.
void install(const std::filesystem::path& prefix);

// ---- What a program needs ----
// Standard output or error, in the console's code page unless it is one.
void print(Context& x, View text, bool error = false);
// A line of standard input, without its end; false at the end of input.
bool read_line(Context& x, Text& line);
// The question of a program that asks before it overwrites or deletes.
bool confirm(Context& x, View question);
std::optional<std::vector<std::byte>> read_file(Context& x, const Text& path);
bool write_file(Context& x, const Text& path, std::span<const std::byte> data);

// Guest memory for the arguments of one call.
class Buffer {
public:
    Buffer(Context& x, std::size_t bytes) : memory_(CoreOps::scratch(x,std::max<std::size_t>(bytes,16))) {}
    Buffer(Context& x, View text) : Buffer(x,2*text.size()+2) {
        x.m.write(address(),text.data(),2*text.size());
        x.m.write(address()+2*text.size(),char16_t{});
    }
    Va address() const { return memory_.address; }
private:
    decltype(CoreOps::scratch(std::declval<Context&>(),Va{})) memory_;
};

unsigned reg(Context& x, const std::vector<Text>& arguments);
unsigned regedit(Context& x, const std::vector<Text>& arguments);

} // namespace transmute::win64::system_tools
