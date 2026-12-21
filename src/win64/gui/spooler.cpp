#include "win64/gui/spooler.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <iterator>

// Public behaviour: https://learn.microsoft.com/windows/win32/printdocs/print-spooler-api-functions

namespace transmute::win64::spooler {
namespace {

using Word = std::uint32_t;
constexpr Va server = 0x53504c0000; // handle of the local print server
constexpr Word invalid_handle = 6, invalid_parameter = 87, file_not_found = 2, invalid_printer_name = 1801;
std::atomic<unsigned> server_opens{};

constexpr std::string_view names[]{
    "OpenPrinterW", "OpenPrinterA", "OpenPrinter2W", "ClosePrinter", "EnumPrintersW", "EnumPrintersA",
    "GetDefaultPrinterW", "GetDefaultPrinterA", "DocumentPropertiesW", "DocumentPropertiesA",
    "DeviceCapabilitiesW", "DeviceCapabilitiesA", "GetPrinterW", "GetPrinterA", "GetJobW", "GetJobA",
    "EnumJobsW", "EnumJobsA", "StartDocPrinterW", "StartDocPrinterA", "EndDocPrinter", "StartPagePrinter",
    "EndPagePrinter", "WritePrinter", "AbortPrinter", "EnumFormsW", "EnumFormsA",
};

Va fail(Call& c, Word error, Va result = 0) {
    c.error(error);
    return result;
}

} // namespace

bool supports(std::string_view name) { return std::ranges::find(names, name) != std::end(names); }

std::optional<Va> dispatch(std::string_view name, Call& c) {
    if (!supports(name)) return std::nullopt;
    if (name.starts_with("OpenPrinter")) {
        if (!c.arg(1)) return fail(c, invalid_parameter);
        c.memory.write<Va>(c.arg(1), 0);
        if (c.arg(0)) return fail(c, invalid_printer_name);
        ++server_opens;
        c.memory.write<Va>(c.arg(1), server);
        return 1;
    }
    if (name == "ClosePrinter") {
        if (c.arg(0) != server || !server_opens) return fail(c, invalid_handle);
        --server_opens;
        return 1;
    }
    if (name.starts_with("EnumPrinters") || name.starts_with("EnumJobs") || name.starts_with("EnumForms")) {
        // (flags|handle, name|first, level, buffer, size, needed, returned):
        // there is nothing to enumerate, so zero bytes and entries.
        const bool printers = name.starts_with("EnumPrinters");
        if (!printers && name.starts_with("EnumForms") && c.arg(0) != server) return fail(c, invalid_handle);
        if (name.starts_with("EnumJobs")) return fail(c, invalid_handle);
        const unsigned needed_at = printers ? 5 : 4, returned_at = printers ? 6 : 5;
        if (!c.arg(needed_at) || !c.arg(returned_at)) return fail(c, invalid_parameter);
        c.memory.write<Word>(c.arg(needed_at), 0);
        c.memory.write<Word>(c.arg(returned_at), 0);
        return 1;
    }
    if (name.starts_with("GetDefaultPrinter")) {
        if (!c.arg(1)) return fail(c, invalid_parameter);
        return fail(c, file_not_found);
    }
    if (name.starts_with("DocumentProperties")) return fail(c, invalid_printer_name, Va(-1));
    if (name.starts_with("DeviceCapabilities")) return fail(c, invalid_printer_name, Va(-1));
    if (name.starts_with("GetPrinter")) {
        if (c.arg(0) != server || !server_opens) return fail(c, invalid_handle);
        return fail(c, invalid_parameter); // the server has no printer information levels
    }
    if (name.starts_with("GetJob")) return fail(c, c.arg(0) == server && server_opens ? invalid_parameter : invalid_handle);
    // Document and page operations need a printer handle.
    return fail(c, invalid_handle);
}

} // namespace transmute::win64::spooler
