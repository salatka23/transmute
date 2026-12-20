#include "win64/runtime/file_copy.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/file_api.hpp"

#include <array>

namespace transmute::win64 {
namespace {

// Callback handles refer to the open endpoints throughout the transfer. Guest
// code may seek, query, duplicate, or even close them during a nested call.
struct Borrowed {
    FileApi& handles;
    Va token{};
    std::shared_ptr<File> object{};

    Va get(Files& files,const std::shared_ptr<File>& file,unsigned access) {
        if (!token) {
            object=file;
            token=handles.add_file(file,files.final_name(*file),access);
        }
        return token;
    }

    ~Borrowed() {
        if (token) try { handles.close_file(token,*object,true); }
        catch (const FileError&) {} // closed or reused in the callback
    }
};

} // namespace

void copy_file(Files& files,FileApi& handles,Call& c,bool extended,bool wide,const std::atomic<bool>& stopping) {
    if (!c.arg(0) || !c.arg(1)) throw FileError(123,"missing copy path");
    const auto from=wide ? c.wide(c.arg(0)) : utf16(c.narrow(c.arg(0)));
    const auto to=wide ? c.wide(c.arg(1)) : utf16(c.narrow(c.arg(1)));
    const auto flags=extended ? unsigned(c.arg(5)) : unsigned(c.arg(2))!=0;
    const auto callback=extended ? c.arg(2) : 0;
    const auto data=extended ? c.arg(3) : 0;
    const auto cancellation=extended ? c.arg(4) : 0;
    FileCopy request{from,to,flags};
    request.cancelled=[&] {
        return stopping.load() || (cancellation && c.memory.read<unsigned>(cancellation));
    };
    Borrowed input{handles},output{handles};
    if (callback) {
        request.progress=[&](const auto& source,const auto& destination,Va total,Va done,bool first) {
            const auto src=input.get(files,source,(flags & 4) ? 0xc0000000 : 0x80000000);
            const auto dst=output.get(files,destination,0x40000000);
            // One unnamed data stream. The stream number starts at one, and
            // CALLBACK_STREAM_SWITCH precedes all CALLBACK_CHUNK_FINISHED calls.
            const std::array<Va,9> arguments{total,done,total,done,1,first,src,dst,data};
            const auto result=unsigned(c.callback(callback,arguments));
            if (result>FileCopy::quiet) throw FileError(87,"invalid progress decision");
            return FileCopy::Decision(result);
        };
    }
    files.copy(request);
}

} // namespace transmute::win64
