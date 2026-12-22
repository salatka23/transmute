// The status callbacks and the asynchronous sessions of WinINet and WinHTTP,
// from https://learn.microsoft.com/windows/win32/wininet/asynchronous-operation
// and https://learn.microsoft.com/windows/win32/winhttp/about-winhttp.
// http_client.cpp carries the requests out. A request of an asynchronous
// session gets a guest thread with its first call that has to wait: the
// thread makes those calls one after the other and reports how they end.
#include "win64/runtime/http_client.hpp"
#include "win64/runtime/service_util.hpp"

#include <deque>
#include <map>

namespace transmute::win64 {
namespace {

using Context = CoreOps::Context;
using Dword = std::uint32_t;
using Ref = HttpSessions::Ref;
using Name = std::string_view;
constexpr Name K = "kernel32.dll", H = "winhttp.dll", I = "wininet.dll", P = "http.requests";
constexpr Dword io_pending = 997, cancelled = 12017;

// Codes the two libraries number differently.
struct Codes { Dword created, closing; };
constexpr Codes inet_codes{60,70}, http_codes{0x400,0x800};
constexpr Dword request_complete = 100; // WinINet's end of every call
constexpr Dword headers_available = 0x20000, data_available = 0x40000, read_complete = 0x80000,
    write_complete = 0x100000, request_error = 0x200000, send_complete = 0x400000; // WinHTTP's

struct Job {
    Name name;
    std::array<Va,7> args{};
    Va result{1}; // what WinINet reports for a success
};
struct Worker {
    Va handle{};
    Ref object;
    std::deque<Job> jobs;
    Va wake{}; // an event
    bool closing{}, busy{};
};
struct Workers {
    std::map<Va,std::shared_ptr<Worker>> all; // by a number of their own
    std::map<Va,Va> current;                  // the worker of an open handle
    Va next{};
};
template <class F> auto with(Context& x, F&& f) { return CoreOps::with_state<Workers>(x,"http.workers",std::forward<F>(f)); }

bool is_winhttp(Name name) { return name.starts_with("WinHttp"); }

void call_back(Context& x, Va handle, HttpSessions::Object& object, bool winhttp, Dword status, Va info, Dword size) {
    const auto watcher = HttpSessions::watcher(object);
    const auto context = HttpSessions::context(object);
    if (!watcher.callback || x.t.exited || (winhttp ? !(watcher.mask & status) : !context)) return;
    const std::array<Va,5> args{handle,context,status,info,size};
    x.c.callback(watcher.callback,args);
}
void tell(Context& x, Va handle, HttpSessions::Object& object, bool winhttp, Dword status, std::span<const std::uint8_t> data = {}) {
    if (data.empty()) return call_back(x,handle,object,winhttp,status,0,0);
    const auto space = CoreOps::scratch(x,data.size());
    x.m.write(space.address,data.data(),data.size());
    call_back(x,handle,object,winhttp,status,space.address,Dword(data.size()));
}
template <class T> void tell(Context& x, Va handle, HttpSessions::Object& object, bool winhttp, Dword status, const T& value) {
    tell(x,handle,object,winhttp,status,std::span(reinterpret_cast<const std::uint8_t*>(&value),sizeof value));
}
// Pass on what the request has met since the last call.
void pass_on(Context& x, Va handle, HttpSessions::Object& object, bool winhttp) {
    for (const auto& notice : HttpSessions::take_notices(object)) {
        if (notice.text.empty()) { tell(x,handle,object,winhttp,notice.status,std::span(notice.data)); continue; }
        const bool wide = winhttp || HttpSessions::watcher(object).wide;
        const auto text = service::encoded(service::widen(notice.text),wide);
        const auto space = CoreOps::scratch(x,text.size());
        x.m.write(space.address,text.data(),text.size());
        // In characters, with the terminator for WinINet only.
        const auto length = text.size()/(wide ? 2 : 1) - (winhttp ? 1 : 0);
        call_back(x,handle,object,winhttp,notice.status,space.address,Dword(length));
    }
}
void tell_closed(Context& x, Va handle, HttpSessions::Object& object, bool winhttp) {
    pass_on(x,handle,object,winhttp);
    tell(x,handle,object,winhttp,winhttp ? http_codes.closing : inet_codes.closing,handle);
}

// Make one call for a program and report its end.
void perform(Context& x, const Worker& worker, Job job, bool closing) {
    auto& object = *worker.object;
    const bool winhttp = is_winhttp(job.name);
    const bool counts = job.name == "WinHttpReadData" || job.name == "WinHttpWriteData" || job.name == "WinHttpQueryDataAvailable";
    const unsigned counter = job.name == "WinHttpQueryDataAvailable" ? 1 : 3;
    const auto space = CoreOps::scratch(x,8); // the count, which the program passes no place for
    const auto wanted = job.args[counter];
    if (counts) job.args[counter] = space.address;
    Dword error = cancelled;
    bool good = false;
    if (!closing) {
        Call call(x.m,job.args);
        good = Dword(CoreOps::http(x).dispatch(job.name,call).value_or(0)) != 0;
        error = good ? 0 : call.error();
    }
    pass_on(x,worker.handle,object,winhttp);
    if (!winhttp) {
        const std::array<Va,2> result{good ? job.result : 0,error}; // INTERNET_ASYNC_RESULT
        return tell(x,worker.handle,object,false,request_complete,result);
    }
    const auto count = x.m.read<Dword>(space.address);
    if (counts && good && wanted) x.m.write(wanted,count);
    if (!good) {
        // API_RECEIVE_RESPONSE and so on, then the error.
        const Va api = job.name == "WinHttpReceiveResponse" ? 1 : job.name == "WinHttpQueryDataAvailable" ? 2 :
                       job.name == "WinHttpReadData" ? 3 : job.name == "WinHttpWriteData" ? 4 : 5;
        return tell(x,worker.handle,object,true,request_error,std::array<Va,2>{api,error});
    }
    if (job.name == "WinHttpSendRequest") tell(x,worker.handle,object,true,send_complete);
    else if (job.name == "WinHttpReceiveResponse") tell(x,worker.handle,object,true,headers_available);
    else if (job.name == "WinHttpReadData") call_back(x,worker.handle,object,true,read_complete,job.args[1],count);
    else tell(x,worker.handle,object,true,job.name == "WinHttpWriteData" ? write_complete : data_available,count);
}

// The body of a request's thread.
Va run(Context& x) {
    const auto id = x.arg(0);
    const auto worker = with(x,[&](Workers& s) { return s.all.at(id); });
    while (!x.t.exited) {
        std::optional<Job> job;
        const bool closing = with(x,[&](Workers& s) {
            worker->busy = !worker->jobs.empty();
            if (worker->busy) { job = worker->jobs.front(); worker->jobs.pop_front(); }
            else if (worker->closing) s.all.erase(id);
            return worker->closing;
        });
        if (job) perform(x,*worker,*job,closing);
        else if (!closing) CoreOps::invoke(x,K,"WaitForSingleObject",{worker->wake,0xffffffff});
        else {
            tell_closed(x,worker->handle,*worker->object,x.arg(0) & 1);
            CoreOps::invoke(x,K,"CloseHandle",{worker->wake});
            break;
        }
    }
    return 0;
}

// Leave a call to the request's thread. False without one.
bool leave(Context& x, Va handle, const Ref& object, Job job, bool winhttp) {
    const auto fresh = CoreOps::invoke(x,K,"CreateEventW",{0,0,0,0});
    if (!fresh) return false;
    Va start = 0;
    const auto wake = with(x,[&](Workers& s) {
        auto& id = s.current[handle];
        if (!id) {
            start = id = (s.next += 2) | Va(winhttp);
            s.all[id] = std::make_shared<Worker>(Worker{handle,object,{},fresh,false});
        }
        auto& worker = *s.all.at(id);
        worker.jobs.push_back(std::move(job));
        return worker.wake;
    });
    if (!start) {
        CoreOps::invoke(x,K,"SetEvent",{wake});
        CoreOps::invoke(x,K,"CloseHandle",{fresh});
        return true;
    }
    const auto thread = CoreOps::invoke(x,K,"CreateThread",{0,0,CoreOps::service_address(x,P,"run"),start,0,0});
    if (thread) {
        CoreOps::invoke(x,K,"CloseHandle",{thread});
        return true;
    }
    with(x,[&](Workers& s) { s.current.erase(handle); s.all.erase(start); return 0; });
    CoreOps::invoke(x,K,"CloseHandle",{fresh});
    return false;
}

// The calls that end later in an asynchronous session.
bool waits(Name name) {
    static constexpr Name names[]{
        "HttpSendRequestA","HttpSendRequestW","HttpSendRequestExA","HttpSendRequestExW","HttpEndRequestA","HttpEndRequestW",
        "InternetReadFile","InternetReadFileExA","InternetReadFileExW","InternetQueryDataAvailable",
        "WinHttpSendRequest","WinHttpReceiveResponse","WinHttpReadData","WinHttpWriteData","WinHttpQueryDataAvailable"};
    return std::ranges::find(names,name) != std::end(names);
}
bool creates(Name name) {
    return name.starts_with("InternetConnect") || name.starts_with("HttpOpenRequest") || name.starts_with("InternetOpenUrl") ||
           name == "WinHttpConnect" || name == "WinHttpOpenRequest";
}

// Close one handle and send its last notice.
bool close(Context& x, Va handle, const Ref& object, bool winhttp) {
    const std::array<Va,1> arg{handle};
    Call call(x.m,arg);
    if (!CoreOps::http(x).dispatch(winhttp ? "WinHttpCloseHandle" : "InternetCloseHandle",call).value_or(0)) return false;
    const auto wake = with(x,[&](Workers& s) -> Va {
        const auto it = s.current.find(handle);
        if (it == s.current.end()) return 0;
        auto& worker = *s.all.at(it->second);
        worker.closing = true;
        s.current.erase(it);
        return worker.wake;
    });
    if (wake) CoreOps::invoke(x,K,"SetEvent",{wake}); // that thread has the last word
    else tell_closed(x,handle,*object,winhttp);
    return true;
}
Va close_handle(Context& x) {
    auto& http = CoreOps::http(x);
    const auto handle = x.arg(0);
    const bool winhttp = is_winhttp(x.name);
    const auto object = http.object(handle);
    if (!object) return x.fail(6);
    const auto error = x.c.error();
    // WinINet closes what was opened with the handle too. The handles are
    // all gone before the first notice.
    std::vector<std::pair<Va,Ref>> closing;
    if (!winhttp) for (const auto child : http.below(*object)) closing.emplace_back(child,http.object(child));
    for (const auto& [child,its] : closing) if (its) close(x,child,its,false);
    if (!close(x,handle,object,winhttp)) return x.fail(6);
    x.c.error(winhttp ? 0 : error);
    return 1;
}

Va http_call(Context& x) {
    auto& http = CoreOps::http(x);
    const auto handle = x.arg(0);
    const bool winhttp = is_winhttp(x.name);
    const auto object = http.object(handle);
    const auto later = [&](const HttpSessions::Object& o) {
        return HttpSessions::asynchronous(o) && (winhttp || HttpSessions::context(o));
    };
    // WinINet answers a read at once when it needs no network, or when there
    // is no response and none is on its way.
    const auto at_once = [&] {
        if (winhttp || !x.name.starts_with("Internet")) return false;
        if (HttpSessions::answered(*object)) return HttpSessions::buffered(*object);
        return with(x,[&](Workers& s) {
            const auto it = s.current.find(handle);
            return it == s.current.end() || !(s.all.at(it->second)->busy || !s.all.at(it->second)->jobs.empty());
        });
    };
    if (object && HttpSessions::is_request(*object) && waits(x.name) && later(*object) && !at_once()) {
        Job job{x.name,{handle,x.arg(1),x.arg(2),x.arg(3),x.arg(4),x.arg(5),x.arg(6)}};
        if (x.name == "WinHttpSendRequest" || x.name == "HttpSendRequestA" || x.name == "HttpSendRequestW") {
            // The headers are the caller's again when the call returns.
            if (x.arg(1)) {
                const std::array<Va,4> headers{handle,x.arg(1),x.arg(2),0xa0000000}; // replace or add
                Call call(x.m,headers);
                const Name add = winhttp ? "WinHttpAddRequestHeaders" : x.wide() ? "HttpAddRequestHeadersW" : "HttpAddRequestHeadersA";
                if (!http.dispatch(add,call).value_or(0)) return x.fail(call.error());
                job.args[1] = job.args[2] = 0;
            }
        }
        if (!leave(x,handle,object,job,winhttp)) return x.fail(8);
        const bool reading = x.name == "WinHttpReadData" || x.name == "WinHttpWriteData" || x.name == "WinHttpQueryDataAvailable";
        x.c.error(winhttp && !reading ? 0 : io_pending);
        return winhttp;
    }
    const auto result = http.dispatch(x.name,x.c).value_or(0);
    const auto error = x.c.error();
    if (creates(x.name) && result)
        if (const auto child = http.object(result)) {
            // WinINet names the handle the call was made with.
            tell(x,winhttp ? result : handle,*child,winhttp,winhttp ? http_codes.created : inet_codes.created,result);
            if (x.name.starts_with("InternetOpenUrl")) {
                if (later(*child)) {
                    if (!leave(x,result,child,{"HttpSendRequestW",{result},result},false)) return x.fail(8);
                    return x.fail(io_pending);
                }
                pass_on(x,result,*child,false);
            }
        }
    if (object) pass_on(x,handle,*object,winhttp);
    x.c.error(winhttp && result ? 0 : error);
    return result;
}

Va set_callback(Context& x) { // (handle, function[, notifications, reserved])
    const bool winhttp = is_winhttp(x.name);
    const auto object = CoreOps::http(x).object(x.arg(0));
    if (!object) return x.fail(6,~Va{}); // INVALID_STATUS_CALLBACK
    const auto before = HttpSessions::watch(*object,{x.arg(1),winhttp ? x.arg32(2) : 0,x.name.ends_with('W')});
    if (winhttp) x.c.error(0);
    return before.callback;
}

} // namespace

std::span<const CoreOps::Entry> CoreOps::http_requests() {
    static constexpr Entry table[]{
        {I,"InternetSetStatusCallback",set_callback},{I,"InternetSetStatusCallbackA",set_callback},
        {I,"InternetSetStatusCallbackW",set_callback},{H,"WinHttpSetStatusCallback",set_callback},
        {I,"InternetConnectA",http_call},{I,"InternetConnectW",http_call},
        {I,"HttpOpenRequestA",http_call},{I,"HttpOpenRequestW",http_call},
        {I,"InternetOpenUrlA",http_call},{I,"InternetOpenUrlW",http_call},
        {I,"HttpSendRequestA",http_call},{I,"HttpSendRequestW",http_call},
        {I,"HttpSendRequestExA",http_call},{I,"HttpSendRequestExW",http_call},
        {I,"HttpEndRequestA",http_call},{I,"HttpEndRequestW",http_call},
        {I,"InternetWriteFile",http_call},{I,"InternetReadFile",http_call},
        {I,"InternetReadFileExA",http_call},{I,"InternetReadFileExW",http_call},
        {I,"InternetQueryDataAvailable",http_call},{I,"InternetCloseHandle",close_handle},
        {H,"WinHttpConnect",http_call},{H,"WinHttpOpenRequest",http_call},{H,"WinHttpSendRequest",http_call},
        {H,"WinHttpReceiveResponse",http_call},{H,"WinHttpWriteData",http_call},{H,"WinHttpReadData",http_call},
        {H,"WinHttpQueryDataAvailable",http_call},{H,"WinHttpCloseHandle",close_handle},
        {P,"run",run}};
    return table;
}

} // namespace transmute::win64
