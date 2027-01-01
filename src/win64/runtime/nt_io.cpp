#include "win64/runtime/nt_io.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/file_api.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/process.hpp"
#include "win64/runtime/threads.hpp"

#include <array>

namespace transmute::win64 {
namespace {
using Word=std::uint32_t;
constexpr Word end_of_file=0xc0000011, access_violation=0xc0000005;

// Of the failures that a named pipe has at once.
Word error_from_status(Word status) {
    switch (status) {
    case 0xc0000005: return 998;
    case 0xc0000008: return 6;
    case 0xc0000022: return 5;
    case 0xc00000ad: return 230;
    case 0xc00000b0: return 233;
    case 0xc00000b1: case 0xc00000d9: return 232;
    case 0xc00000b3: return 536;
    case 0xc0000120: return 995;
    case 0xc000014b: return 109;
    default: return 87;
    }
}

Word status_from_error(Word error) {
    switch (error) {
    case 0: return 0;
    case 5: return 0xc0000022;
    case 6: return 0xc0000008;
    case 8: return 0xc0000017;
    case 1455: return 0xc000012d;
    case 32: return 0xc0000043;
    case 33: return 0xc0000054;
    case 38: return end_of_file;
    case 50: return 0xc00000bb;
    case 109: return 0xc000014b;
    case 112: return 0xc000007f;
    case 232: return 0xc00000b1;
    case 233: return 0xc00000b0;
    case 995: return 0xc0000120;
    case 998: return access_violation;
    default: return 0xc000000d;
    }
}

} // namespace

Va native_io(std::string_view name, Call& c, ProcessApi& process, FileApi& files, ThreadApi& threads) {
    const bool extended = name=="ReadFileEx" || name=="WriteFileEx";
    const bool write = name=="NtWriteFile" || name=="WriteFileEx";
    const auto request=c.arg(extended ? 3 : 4);
    const auto apc=c.arg(extended ? 4 : 2);
    const auto event=extended ? Va{0} : c.arg(1);
    const auto context=extended ? request : c.arg(3);
    const auto length=static_cast<Word>(c.arg(extended ? 2 : 6));
    const auto buffer=c.arg(extended ? 1 : 5);
    auto& memory=c.memory;
    auto failure=[&](Word error)->Va {
        if (!extended) return status_from_error(error);
        c.error(error);
        return 0;
    };
    if (extended && (!request || !apc)) return failure(87);
    try {
        memory.check_write(request,16);
        const auto position=extended ? request+16 : c.arg(7);
        const auto at=position ? memory.read<Va>(position) : FileTransfer::current;
        FileTransfer io{memory,c.arg(0),buffer,at,length,write,apc!=0,extended};
        std::function<void()> signal;
        if (event) {
            signal=threads.io_event(event);
            if (!signal) return failure(6);
        }
        if (NamedPipes::owns(io.handle)) {
            NamedPipes::Io pipe{write ? NamedPipes::Io::write : NamedPipes::Io::read,io.handle,buffer,length,request,signal};
            if (extended) pipe.routine = threads.io_apc(apc,request);
            else if (apc) pipe.routine = threads.native_apc(apc,context,request);
            else pipe.port = context != 0;
            if (apc && !pipe.routine) return failure(8);
            const auto status = *process.pipe_io(c,pipe);
            if (!extended) return status;
            if (status < 0x40000000 || status == 0x80000005) return 1;
            c.error(error_from_status(status));
            return 0;
        }
        // Keep completion publication ordered: finish the data transfer,
        // store the IO_STATUS_BLOCK, then signal the event/port or queue
        // the routine for an alertable wait on the issuing guest thread.
        if (!files.native_transfer(io)) {
            // Standard handles and pipes are streams, never seekable disk
            // files. Keep the translated Win32 error local to this request.
            const std::array<Va,5> args{io.handle,buffer,length,request+8,0};
            Call stream(memory,args);
            auto result=process.dispatch(write ? "WriteFile" : "ReadFile",stream);
            if (!result) return failure(6);
            if (!*result) return failure(stream.error());
            io.done=memory.read<Word>(request+8);
        }
        const Word status=(!write && length && !io.done) ? end_of_file : 0;
        const std::array<Va,2> iosb{status,io.done};
        if (auto* dst = direct_span(memory,request,sizeof(iosb),fast_write)) std::memcpy(dst,iosb.data(),sizeof(iosb));
        else memory.write(request,iosb);
        if (signal) signal();
        if (apc && (!status || extended)) {
            const bool queued=extended ?
                threads.queue_io_apc(apc,status ? 38u : 0u,io.done,request) :
                threads.queue_io_apc(apc,context,request,0);
            if (!queued) return failure(8);
        } else if (context && !status && io.completion.port) {
            files.completion_ports().complete(io.completion,context,io.done);
        }
        return extended ? 1 : status;
    } catch (const FileError& e) { return failure(e.code); }
      catch (const MemoryFault&) { return failure(998); }
      catch (const std::bad_alloc&) { return failure(8); }
}

} // namespace transmute::win64
