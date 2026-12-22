#include "win64/runtime/http_client.hpp"
#include "win64/runtime/cookies.hpp"

#include "win64/abi/call.hpp"
#include "win64/host/darwin/tls.hpp"
#include "win64/runtime/resolver.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Dword = std::uint32_t;
using std::string;

// WinINet ERROR_INTERNET_*/ERROR_HTTP_* numbers. WinHTTP shares most of them;
// winhttp_error() folds the rest into ERROR_WINHTTP_* equivalents.
constexpr Dword not_enough_memory = 8, invalid_parameter = 87, not_supported = 50, insufficient = 122,
    e_timeout = 12002, e_invalid_url = 12005, e_scheme = 12006, e_name = 12007,
    e_invalid_option = 12009, e_handle_type = 12018, e_handle_state = 12019,
    e_cannot_connect = 12029, e_aborted = 12030, e_reset = 12031, e_date = 12037, e_cn = 12038,
    e_invalid_ca = 12045, e_header_not_found = 12150, e_invalid_response = 12152, e_invalid_header = 12153,
    e_invalid_query = 12154, e_header_exists = 12155, e_redirect_failed = 12156, e_channel = 12157,
    e_secure_failure = 12175, e_operation_cancelled = 12017;

constexpr Dword add_if_new = 0x10000000, add = 0x20000000, coalesce_comma = 0x40000000,
    replace = 0x80000000u, coalesce_semicolon = 0x01000000;
constexpr Dword flag_secure = 0x00800000, flag_no_redirect = 0x00200000, flag_no_cookies = 0x00080000,
    flag_ignore_cn = 0x00001000, flag_ignore_date = 0x00002000;
constexpr Dword security_unknown_ca = 0x100, security_cn = 0x1000, security_date = 0x2000;
constexpr Dword query_number = 0x20000000, query_systemtime = 0x40000000, query_request = 0x80000000u,
    query_number64 = 0x08000000, query_custom = 65535;
constexpr Va first_handle = 0x1c0004, handle_limit = 0x1d0000;

struct Failure { Dword code; };
[[noreturn]] void fail(Dword code) { throw Failure{code}; }

struct Header { string name, value; };

bool iequal(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(),a.end(),b.begin(),[](char x, char y) {
        return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
    });
}

string trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return string(s);
}

string utf8(std::u16string_view text) {
    string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        char32_t c = text[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < text.size() && text[i + 1] >= 0xdc00 && text[i + 1] < 0xe000)
            c = 0x10000 + ((c - 0xd800) << 10) + (text[++i] - 0xdc00);
        if (c < 0x80) out.push_back(static_cast<char>(c));
        else if (c < 0x800) { out.push_back(static_cast<char>(0xc0 | c >> 6)); out.push_back(static_cast<char>(0x80 | (c & 63))); }
        else if (c < 0x10000) {
            out.push_back(static_cast<char>(0xe0 | c >> 12));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 63)));
            out.push_back(static_cast<char>(0x80 | (c & 63)));
        } else {
            out.push_back(static_cast<char>(0xf0 | c >> 18));
            out.push_back(static_cast<char>(0x80 | ((c >> 12) & 63)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 63)));
            out.push_back(static_cast<char>(0x80 | (c & 63)));
        }
    }
    return out;
}

// Header bytes are reported as ISO-8859-1 in wide results.
std::u16string latin1(std::string_view text) {
    std::u16string out;
    out.reserve(text.size());
    for (unsigned char c : text) out.push_back(c);
    return out;
}

// HTTP_QUERY_* / WINHTTP_QUERY_* levels that name a header.
constexpr std::string_view query_names[] = {
    "Mime-Version","Content-Type","Content-Transfer-Encoding","Content-ID","Content-Description",
    "Content-Length","Content-Language","Allow","Public","Date","Expires","Last-Modified","Message-ID",
    "URI","Derived-From","Cost","Link","Pragma","","","","","","Connection","Accept","Accept-Charset",
    "Accept-Encoding","Accept-Language","Authorization","Content-Encoding","Forwarded","From",
    "If-Modified-Since","Location","Orig-URI","Referer","Retry-After","Server","Title","User-Agent",
    "WWW-Authenticate","Proxy-Authenticate","Accept-Ranges","Set-Cookie","Cookie","","Refresh",
    "Content-Disposition","Age","Cache-Control","Content-Base","Content-Location","Content-MD5",
    "Content-Range","ETag","Host","If-Match","If-None-Match","If-Range","If-Unmodified-Since",
    "Max-Forwards","Proxy-Authorization","Range","Transfer-Encoding","Upgrade","Vary","Via","Warning",
    "Expect","Proxy-Connection","Unless-Modified-Since"
};

// ------------------------------------------------------------- transports
struct Transport {
    virtual ~Transport() = default;
    virtual void send(const char* data, std::size_t size, unsigned timeout) = 0;
    // Bytes read, 0 at end of stream. Throws Failure.
    virtual std::size_t receive(char* data, std::size_t size, unsigned timeout) = 0;
    virtual void abort() = 0;
    // The numeric address of the server, where it is known.
    virtual std::optional<string> address() const { return std::nullopt; }
};

int poll_timeout(unsigned ms) { return ms ? static_cast<int>(std::min<unsigned>(ms,INT32_MAX)) : -1; }

Dword socket_failure(int error) {
    switch (error) {
    case ETIMEDOUT: return e_timeout;
    case ECONNREFUSED: case ENETUNREACH: case EHOSTUNREACH: case ENETDOWN: case EHOSTDOWN: return e_cannot_connect;
    case ECONNRESET: return e_reset;
    default: return e_aborted;
    }
}

struct Tcp final : Transport {
    int fd;
    std::atomic<bool> aborted{};
    explicit Tcp(int socket) : fd(socket) {}
    ~Tcp() override { ::close(fd); }

    void wait(short events, unsigned timeout) {
        pollfd p{fd,events,0};
        for (;;) {
            if (aborted) fail(e_operation_cancelled);
            const int n = ::poll(&p,1,poll_timeout(timeout));
            if (n > 0) return;
            if (n == 0) fail(e_timeout);
            if (errno != EINTR) fail(e_aborted);
        }
    }
    void send(const char* data, std::size_t size, unsigned timeout) override {
        while (size) {
            wait(POLLOUT,timeout);
            const auto n = ::send(fd,data,size,0);
            if (n < 0) {
                if (errno == EAGAIN || errno == EINTR) continue;
                fail(aborted ? e_operation_cancelled : socket_failure(errno));
            }
            data += n;
            size -= static_cast<std::size_t>(n);
        }
    }
    std::size_t receive(char* data, std::size_t size, unsigned timeout) override {
        for (;;) {
            wait(POLLIN,timeout);
            const auto n = ::recv(fd,data,size,0);
            if (n >= 0) {
                if (aborted) fail(e_operation_cancelled);
                return static_cast<std::size_t>(n);
            }
            if (errno == EAGAIN || errno == EINTR) continue;
            fail(aborted ? e_operation_cancelled : socket_failure(errno));
        }
    }
    void abort() override {
        aborted = true;
        ::shutdown(fd,SHUT_RDWR);
    }
    std::optional<string> address() const override {
        sockaddr_storage peer{};
        socklen_t size = sizeof(peer);
        char text[NI_MAXHOST];
        if (::getpeername(fd,reinterpret_cast<sockaddr*>(&peer),&size) != 0 ||
            ::getnameinfo(reinterpret_cast<sockaddr*>(&peer),size,text,sizeof(text),nullptr,0,NI_NUMERICHOST) != 0)
            return std::nullopt;
        return text;
    }

    static std::unique_ptr<Transport> open(const string& host, std::uint16_t port, unsigned timeout) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags = AI_ADDRCONFIG;
        addrinfo* list = nullptr;
        const auto service = std::to_string(port);
        if (::getaddrinfo(host.c_str(),service.c_str(),&hints,&list) != 0 || !list) fail(e_name);
        Dword last = e_cannot_connect;
        std::unique_ptr<Transport> result;
        for (auto* a = list; a && !result; a = a->ai_next) {
            const int fd = ::socket(a->ai_family,a->ai_socktype,a->ai_protocol);
            if (fd < 0) continue;
            const int one = 1;
            ::setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&one,sizeof(one));
            ::setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&one,sizeof(one));
            ::fcntl(fd,F_SETFD,FD_CLOEXEC);
            ::fcntl(fd,F_SETFL,::fcntl(fd,F_GETFL) | O_NONBLOCK);
            int error = 0;
            if (::connect(fd,a->ai_addr,a->ai_addrlen) != 0) {
                error = errno;
                if (error == EINPROGRESS) {
                    pollfd p{fd,POLLOUT,0};
                    const int n = ::poll(&p,1,poll_timeout(timeout));
                    socklen_t length = sizeof(error);
                    if (n == 0) error = ETIMEDOUT;
                    else if (n < 0 || ::getsockopt(fd,SOL_SOCKET,SO_ERROR,&error,&length) != 0) error = errno;
                }
            }
            if (error) {
                last = socket_failure(error);
                ::close(fd);
                continue;
            }
            result = std::make_unique<Tcp>(fd);
        }
        ::freeaddrinfo(list);
        if (!result) fail(last);
        return result;
    }
};

struct Tls final : Transport {
    std::shared_ptr<tls::Stream> stream;
    static Dword code(tls::Failure f) {
        switch (f) {
        case tls::Failure::None: return 0;
        case tls::Failure::Resolve: return e_name;
        case tls::Failure::Refused: case tls::Failure::Unreachable: return e_cannot_connect;
        case tls::Failure::Timeout: return e_timeout;
        case tls::Failure::Aborted: return e_operation_cancelled;
        case tls::Failure::UnknownAuthority: return e_invalid_ca;
        case tls::Failure::Expired: return e_date;
        case tls::Failure::NameMismatch: return e_cn;
        case tls::Failure::Handshake: return e_channel;
        case tls::Failure::Reset: return e_reset;
        }
        return e_aborted;
    }
    void send(const char* data, std::size_t size, unsigned timeout) override {
        if (const auto f = stream->send(data,size,timeout); f != tls::Failure::None) fail(code(f));
    }
    std::size_t receive(char* data, std::size_t size, unsigned timeout) override {
        tls::Failure f;
        const auto n = stream->receive(data,size,timeout,f);
        if (n < 0) fail(code(f));
        return static_cast<std::size_t>(n);
    }
    void abort() override { stream->abort(); }

    static std::unique_ptr<Transport> open(const string& host, std::uint16_t port, Dword security, unsigned timeout) {
        unsigned ignore = 0;
        if (security & security_unknown_ca) ignore |= tls::ignore_authority;
        if (security & security_date) ignore |= tls::ignore_date;
        if (security & security_cn) ignore |= tls::ignore_name;
        tls::Failure f;
        auto stream = tls::Stream::connect(host,port,ignore,timeout,f);
        if (!stream) fail(code(f));
        auto result = std::make_unique<Tls>();
        result->stream = std::move(stream);
        return result;
    }
};

// ---------------------------------------------------------------- URLs
struct Url {
    bool secure{};
    string host, path;
    std::uint16_t port{};
};

std::optional<Url> parse_url(std::string_view text) {
    Url url;
    const auto colon = text.find("://");
    if (colon == text.npos) return std::nullopt;
    const auto scheme = text.substr(0,colon);
    if (iequal(scheme,"https")) url.secure = true;
    else if (!iequal(scheme,"http")) return std::nullopt;
    text.remove_prefix(colon + 3);
    const auto end = text.find_first_of("/?#");
    auto authority = text.substr(0,end);
    auto rest = end == text.npos ? std::string_view() : text.substr(end);
    if (const auto at = authority.rfind('@'); at != authority.npos) authority.remove_prefix(at + 1);
    url.port = url.secure ? 443 : 80;
    std::string_view host = authority;
    if (!authority.empty() && authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == authority.npos) return std::nullopt;
        host = authority.substr(1,close - 1);
        authority.remove_prefix(close + 1);
        if (!authority.empty() && authority.front() != ':') return std::nullopt;
        if (!authority.empty()) authority.remove_prefix(1);
        else authority = {};
        if (!authority.empty()) {
            unsigned port = 0;
            for (char c : authority) { if (c < '0' || c > '9') return std::nullopt; port = port * 10 + (c - '0'); }
            if (!port || port > 65535) return std::nullopt;
            url.port = static_cast<std::uint16_t>(port);
        }
    } else if (const auto p = authority.rfind(':'); p != authority.npos) {
        host = authority.substr(0,p);
        unsigned port = 0;
        const auto digits = authority.substr(p + 1);
        for (char c : digits) { if (c < '0' || c > '9') return std::nullopt; port = port * 10 + (c - '0'); }
        if (!digits.empty()) {
            if (!port || port > 65535) return std::nullopt;
            url.port = static_cast<std::uint16_t>(port);
        }
    }
    if (host.empty()) return std::nullopt;
    url.host = string(host);
    if (const auto hash = rest.find('#'); hash != rest.npos) rest = rest.substr(0,hash);
    url.path = rest.empty() ? "/" : rest.front() == '?' ? "/" + string(rest) : string(rest);
    return url;
}

string authority(const string& host, std::uint16_t port, bool secure) {
    string text = host.find(':') != string::npos ? "[" + host + "]" : host;
    if (port != (secure ? 443 : 80)) text += ":" + std::to_string(port);
    return text;
}

// ------------------------------------------------------------- handles
enum class Kind { Session = 1, Connect = 2, Request = 3 };

struct Settings {
    unsigned connect = 60000, send = 30000, receive = 30000;
    Dword security{};
    bool redirects = true;
    Dword redirect_policy = 1; // WinHTTP: never, disallow HTTPS to HTTP, always
    bool cookies = true;       // kept and sent without the program's help
};

enum class Framing { None, Length, Chunked, Close };

// Steps of a request, as the codes of the two libraries' status callbacks.
struct Step { Dword inet, http; };
constexpr Step resolving{10,1}, resolved{11,2}, connecting{20,4}, connected{21,8}, sending{30,0x10}, sent{31,0x20},
    receiving{40,0x40}, received{41,0x80}, closing{50,0x100}, closed{51,0x200}, redirecting{110,0x4000};

} // namespace

// A handle. The library's own code calls it that.
class HttpSessions::Object {
public:
    Kind kind;
    bool winhttp;
    std::shared_ptr<Object> parent;
    Settings settings;
    Va context{};
    std::recursive_mutex mutex;
    // Session
    string agent;
    std::shared_ptr<CookieJar> jar;
    // Connection (and the request's current target)
    string host, user, password;
    std::uint16_t port{};
    bool default_port{};
    // Request
    string verb, path, version, referrer;
    std::vector<string> accept;
    bool secure{};
    Dword flags{};
    std::vector<Header> headers;       // caller-added request headers
    std::vector<Header> sent;          // as last sent
    std::mutex link;                   // guards replacing `transport` against close()
    std::unique_ptr<Transport> transport;
    bool ended{};                      // closed or stopped: no new connection
    // Status callbacks. Children start with those of their parent.
    bool asynchronous{};
    Watcher watcher;
    std::mutex watching;               // guards the watcher and the notices
    std::vector<Notice> notices;
    enum class Stage { Idle, Sending, Received } stage = Stage::Idle;
    string body;                       // request body supplied up front
    std::uint64_t total{}, written{};
    bool streamed{};
    // Response
    int status{};
    string response_version, reason;
    std::vector<Header> response;
    Framing framing{Framing::None};
    std::uint64_t remaining{};
    enum class Chunk { Size, Data, DataEnd, Trailer } chunk = Chunk::Size;
    string raw, ready;
    bool eof{};

    Object(Kind k, bool w) : kind(k), winhttp(w) {}

    void adopt(std::shared_ptr<Object> from) {
        parent = std::move(from);
        settings = parent->settings;
        asynchronous = parent->asynchronous;
        if (winhttp) context = parent->context;
        std::lock_guard lock(parent->watching);
        watcher = parent->watcher;
    }
    void note(Step step, string text = {}, std::optional<Dword> number = {}) {
        Notice notice{winhttp ? step.http : step.inet,std::move(text),{}};
        if (number) {
            notice.data.resize(4);
            std::memcpy(notice.data.data(),&*number,4);
        }
        std::lock_guard lock(watching);
        if (watcher.callback) notices.push_back(std::move(notice));
    }

    void attach(std::unique_ptr<Transport> t) {
        std::lock_guard lock(link);
        if (t && ended) fail(e_operation_cancelled);
        transport = std::move(t);
    }
    void disconnect() {
        if (!transport) return;
        note(closing);
        attach(nullptr);
        note(closed);
    }
    // Called by InternetCloseHandle/WinHttpCloseHandle from any thread.
    void abort() {
        std::lock_guard lock(link);
        ended = true;
        if (transport) transport->abort();
    }

    CookieJar* cookies() const {
        return settings.cookies && !(flags & flag_no_cookies) ? parent->parent->jar.get() : nullptr;
    }
    CookieJar::Place place() const { return {host,path,secure}; }
    string url() const {
        return (secure ? "https://" : "http://") + authority(host,port,secure) + path;
    }
};

namespace {
using Handle = HttpSessions::Object;

std::optional<string> find_header(const std::vector<Header>& list, std::string_view name, unsigned index = 0) {
    for (const auto& h : list)
        if (iequal(h.name,name) && index-- == 0) return h.value;
    return std::nullopt;
}

bool has_header(const std::vector<Header>& list, std::string_view name) { return find_header(list,name).has_value(); }

// Apply HTTP_ADDREQ_* semantics for each "Name: value" line.
void add_headers(std::vector<Header>& list, std::string_view text, Dword modifiers) {
    std::vector<Header> lines;
    while (!text.empty()) {
        auto end = text.find('\n');
        auto line = text.substr(0,end);
        text = end == text.npos ? std::string_view() : text.substr(end + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty()) continue;
        const auto colon = line.find(':');
        if (colon == line.npos || colon == 0) fail(e_invalid_header);
        lines.push_back({trim(line.substr(0,colon)),trim(line.substr(colon + 1))});
    }
    if (lines.empty() && !(modifiers & replace)) fail(invalid_parameter);
    for (auto& h : lines) {
        const auto it = std::ranges::find_if(list,[&](const Header& e) { return iequal(e.name,h.name); });
        const bool exists = it != list.end();
        if (modifiers & add_if_new) {
            if (exists) fail(e_header_exists);
            list.push_back(std::move(h));
        } else if (modifiers & replace) {
            if (exists) {
                if (h.value.empty()) list.erase(it);
                else it->value = h.value;
            } else if (modifiers & add) {
                if (!h.value.empty()) list.push_back(std::move(h));
            } else fail(e_header_not_found);
        } else if (modifiers & (coalesce_comma | coalesce_semicolon)) {
            if (exists) it->value += (modifiers & coalesce_semicolon ? "; " : ", ") + h.value;
            else list.push_back(std::move(h));
        } else {
            list.push_back(std::move(h));
        }
    }
}

// The Windows encoding of an HTTP date, for HTTP_QUERY_FLAG_SYSTEMTIME.
std::optional<std::array<std::uint16_t,8>> http_date(const string& text) {
    std::tm tm{};
    const char* formats[] = {"%a, %d %b %Y %H:%M:%S", "%A, %d-%b-%y %H:%M:%S", "%a %b %d %H:%M:%S %Y"};
    for (const char* f : formats) {
        tm = {};
        if (::strptime(text.c_str(),f,&tm)) {
            const auto t = ::timegm(&tm);
            std::tm utc{};
            ::gmtime_r(&t,&utc);
            return std::array<std::uint16_t,8>{static_cast<std::uint16_t>(utc.tm_year + 1900),
                static_cast<std::uint16_t>(utc.tm_mon + 1),static_cast<std::uint16_t>(utc.tm_wday),
                static_cast<std::uint16_t>(utc.tm_mday),static_cast<std::uint16_t>(utc.tm_hour),
                static_cast<std::uint16_t>(utc.tm_min),static_cast<std::uint16_t>(utc.tm_sec),0};
        }
    }
    return std::nullopt;
}

} // namespace

struct HttpSessions::Impl {
    Network network;
    std::mutex mutex;
    std::map<Va,Ref> handles;
    Va next{first_handle};
    Settings defaults;
    std::shared_ptr<CookieJar> cookies = std::make_shared<CookieJar>(); // of every WinINet session

    Va insert(std::shared_ptr<Handle> handle) {
        std::lock_guard lock(mutex);
        if (handles.size() >= (handle_limit - first_handle) / 4) fail(not_enough_memory);
        while (handles.contains(next)) next = next + 4 >= handle_limit ? first_handle : next + 4;
        const auto value = next;
        handles.emplace(value,std::move(handle));
        next = next + 4 >= handle_limit ? first_handle : next + 4;
        return value;
    }
    std::shared_ptr<Handle> find(Va value, bool winhttp) {
        std::lock_guard lock(mutex);
        const auto it = handles.find(value);
        if (it == handles.end() || it->second->winhttp != winhttp) fail(6); // ERROR_INVALID_HANDLE
        return it->second;
    }
    std::shared_ptr<Handle> request(Va value, bool winhttp) {
        auto h = find(value,winhttp);
        if (h->kind != Kind::Request) fail(e_handle_type);
        return h;
    }

    // --------------------------------------------------------- transport
    void connect(Handle& r) {
        if (network == Network::Private) {
            // No route leaves the guest. Names other than loopback ones do not resolve.
            std::array<std::uint8_t,4> v4;
            std::array<std::uint8_t,16> v6;
            const bool local = iequal(r.host,"localhost") || iequal(r.host,net::guest_host_name) ||
                net::parse_ipv4(r.host,v4) || net::parse_ipv6(r.host,v6);
            fail(local ? e_cannot_connect : e_name);
        }
        r.note(resolving,r.host);
        Dword security = r.settings.security;
        if (r.flags & flag_ignore_cn) security |= security_cn;
        if (r.flags & flag_ignore_date) security |= security_date;
        try {
            r.attach(r.secure ? Tls::open(r.host,r.port,security,r.settings.connect)
                              : Tcp::open(r.host,r.port,r.settings.connect));
        } catch (const Failure& f) {
            if (f.code != e_name) { r.note(resolved,r.host); r.note(connecting,r.host); }
            // WINHTTP_CALLBACK_STATUS_FLAG_*: what is wrong with the certificate.
            const Dword wrong = f.code == e_invalid_ca ? 8 : f.code == e_cn ? 0x10 : f.code == e_date ? 0x20 :
                                f.code == e_channel ? 0x80000000u : 0;
            if (wrong && r.winhttp) r.note({0,0x10000},{},wrong);
            throw;
        }
        const auto address = r.transport->address().value_or(r.host);
        r.note(resolved,address);
        r.note(connecting,address);
        r.note(connected,address);
    }

    // Open a connection and send the request head and any body given up front.
    void begin(Handle& r) {
        r.disconnect();
        r.response.clear();
        r.status = 0;
        r.raw.clear();
        r.ready.clear();
        r.eof = false;
        r.written = 0;
        connect(r);
        const auto& session = *r.parent->parent;
        std::vector<Header> head;
        if (!has_header(r.headers,"Host")) head.push_back({"Host",authority(r.host,r.port,r.secure)});
        if (!session.agent.empty() && !has_header(r.headers,"User-Agent")) head.push_back({"User-Agent",session.agent});
        if (!r.referrer.empty() && !has_header(r.headers,"Referer")) head.push_back({"Referer",r.referrer});
        if (!r.accept.empty() && !has_header(r.headers,"Accept")) {
            string accept;
            for (const auto& a : r.accept) accept += (accept.empty() ? "" : ", ") + a;
            head.push_back({"Accept",accept});
        }
        // WinINet's cookies take the place of the program's; WinHTTP sends both.
        auto cookies = r.cookies() ? r.cookies()->header(r.place(),true,r.winhttp) : string();
        for (const auto& h : r.headers) {
            const bool own = !cookies.empty() && iequal(h.name,"Cookie");
            if (own && !r.winhttp) continue;
            head.push_back(h);
            if (own) { head.back().value += "; "+cookies; cookies.clear(); }
        }
        if (!cookies.empty()) head.push_back({"Cookie",cookies});
        const bool body_verb = r.verb == "POST" || r.verb == "PUT" || r.verb == "PATCH";
        if ((r.total || body_verb) && !has_header(r.headers,"Content-Length") &&
            !has_header(r.headers,"Transfer-Encoding"))
            head.push_back({"Content-Length",std::to_string(r.total)});
        string text = r.verb + " " + r.path + " " + r.version + "\r\n";
        for (const auto& h : head) text += h.name + ": " + h.value + "\r\n";
        text += "\r\n";
        r.sent = std::move(head);
        r.note(sending);
        r.transport->send(text.data(),text.size(),r.settings.send);
        if (!r.body.empty()) r.transport->send(r.body.data(),r.body.size(),r.settings.send);
        r.written = r.body.size();
        r.note(sent,{},static_cast<Dword>(text.size()+r.body.size()));
        r.stage = Handle::Stage::Sending;
    }

    void write(Handle& r, const char* data, std::size_t size) {
        if (r.ended) fail(e_operation_cancelled);
        if (r.stage != Handle::Stage::Sending || !r.transport) fail(e_handle_state);
        r.streamed = true;
        r.transport->send(data,size,r.settings.send);
        r.written += size;
    }

    // Read the response head; skips interim 1xx responses.
    void read_head(Handle& r) {
        for (;;) {
            std::size_t end;
            for (;;) {
                end = r.raw.find("\r\n\r\n");
                std::size_t skip = 4;
                if (end == string::npos) {
                    end = r.raw.find("\n\n");
                    skip = 2;
                }
                if (end != string::npos) {
                    end += skip;
                    break;
                }
                if (r.raw.size() > 256 * 1024) fail(e_invalid_response);
                char buffer[16384];
                const auto n = r.transport->receive(buffer,sizeof(buffer),r.settings.receive);
                if (!n) fail(r.raw.empty() ? e_aborted : e_invalid_response);
                r.raw.append(buffer,n);
            }
            const string head = r.raw.substr(0,end);
            r.raw.erase(0,end);
            std::vector<string> lines;
            for (std::size_t at = 0; at < head.size();) {
                auto next = head.find('\n',at);
                if (next == string::npos) next = head.size();
                auto line = head.substr(at,next - at);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                at = next + 1;
                if (line.empty()) continue;
                if ((line[0] == ' ' || line[0] == '\t') && !lines.empty() && lines.size() > 1) {
                    lines.back() += " " + trim(line);
                    continue;
                }
                lines.push_back(line);
            }
            if (lines.empty() || !lines[0].starts_with("HTTP/")) fail(e_invalid_response);
            const auto& status = lines[0];
            const auto sp = status.find(' ');
            if (sp == string::npos || sp + 4 > status.size()) fail(e_invalid_response);
            int code = 0;
            for (std::size_t i = sp + 1; i < sp + 4; ++i) {
                if (status[i] < '0' || status[i] > '9') fail(e_invalid_response);
                code = code * 10 + (status[i] - '0');
            }
            if (code >= 100 && code < 200 && code != 101) continue;
            r.status = code;
            r.response_version = status.substr(0,sp);
            r.reason = sp + 4 < status.size() ? trim(std::string_view(status).substr(sp + 5)) : "";
            r.response.clear();
            for (std::size_t i = 1; i < lines.size(); ++i) {
                const auto colon = lines[i].find(':');
                if (colon == string::npos) continue;
                r.response.push_back({trim(std::string_view(lines[i]).substr(0,colon)),
                                      trim(std::string_view(lines[i]).substr(colon + 1))});
                if (auto* jar = r.cookies(); jar && iequal(r.response.back().name,"Set-Cookie"))
                    (void)jar->set(r.place(),r.response.back().value,true);
            }
            break;
        }
        r.eof = false;
        r.chunk = Handle::Chunk::Size;
        if (r.verb == "HEAD" || r.status == 204 || r.status == 304) r.framing = Framing::None;
        else if (const auto te = find_header(r.response,"Transfer-Encoding");
                 te && te->size() >= 7 && iequal(std::string_view(*te).substr(te->size() - 7),"chunked"))
            r.framing = Framing::Chunked;
        else if (const auto length = find_header(r.response,"Content-Length")) {
            r.framing = Framing::Length;
            r.remaining = 0;
            for (char c : *length) {
                if (c < '0' || c > '9') fail(e_invalid_response);
                r.remaining = r.remaining * 10 + static_cast<unsigned>(c - '0');
            }
        } else r.framing = Framing::Close;
        if (r.framing == Framing::None || (r.framing == Framing::Length && !r.remaining)) r.eof = true;
        decode(r);
        r.stage = Handle::Stage::Received;
    }

    // Move received bytes into decoded body bytes.
    static void decode(Handle& r) {
        if (r.eof && r.framing != Framing::Close) { r.raw.clear(); return; }
        switch (r.framing) {
        case Framing::None: r.raw.clear(); r.eof = true; return;
        case Framing::Close: r.ready += r.raw; r.raw.clear(); return;
        case Framing::Length: {
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(r.remaining,r.raw.size()));
            r.ready.append(r.raw,0,n);
            r.raw.erase(0,n);
            r.remaining -= n;
            if (!r.remaining) { r.eof = true; r.raw.clear(); }
            return;
        }
        case Framing::Chunked:
            for (;;) {
                if (r.chunk == Handle::Chunk::Data) {
                    const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(r.remaining,r.raw.size()));
                    r.ready.append(r.raw,0,n);
                    r.raw.erase(0,n);
                    r.remaining -= n;
                    if (r.remaining) return;
                    r.chunk = Handle::Chunk::DataEnd;
                }
                const auto line_end = r.raw.find('\n');
                if (line_end == string::npos) return;
                auto line = r.raw.substr(0,line_end);
                r.raw.erase(0,line_end + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (r.chunk == Handle::Chunk::DataEnd) {
                    if (!line.empty()) fail(e_invalid_response);
                    r.chunk = Handle::Chunk::Size;
                } else if (r.chunk == Handle::Chunk::Size) {
                    std::uint64_t size = 0;
                    std::size_t digits = 0;
                    for (char c : line) {
                        int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                                c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
                        if (v < 0) break;
                        if (++digits > 15) fail(e_invalid_response);
                        size = size * 16 + static_cast<unsigned>(v);
                    }
                    if (!digits) fail(e_invalid_response);
                    if (size) { r.remaining = size; r.chunk = Handle::Chunk::Data; }
                    else r.chunk = Handle::Chunk::Trailer;
                } else if (line.empty()) {
                    r.eof = true;
                    r.raw.clear();
                    return;
                }
            }
        }
    }

    // Receive more body bytes; returns false at the end of the body.
    static bool fill(Handle& r) {
        if (r.eof) return false;
        char buffer[65536];
        const auto n = r.transport->receive(buffer,sizeof(buffer),r.settings.receive);
        if (!n) {
            // A body framed by length or chunks that ends early is truncated.
            if (r.framing != Framing::Close && r.winhttp) fail(e_aborted);
            r.eof = true;
            return false;
        }
        r.raw.append(buffer,n);
        decode(r);
        return true;
    }

    std::size_t read(Handle& r, char* out, std::size_t size, bool whole) {
        if (r.stage != Handle::Stage::Received) fail(e_handle_state);
        std::size_t done = 0;
        while (done < size) {
            if (r.ready.empty()) {
                if (r.eof || (done && !whole)) break;
                fill(r);
                continue;
            }
            const auto n = std::min(size - done,r.ready.size());
            std::memcpy(out + done,r.ready.data(),n);
            r.ready.erase(0,n);
            done += n;
        }
        if (r.eof && r.ready.empty())
            if (const auto how = find_header(r.response,"Connection"); how && iequal(*how,"close")) r.disconnect();
        return done;
    }

    std::size_t available(Handle& r) {
        if (r.stage != Handle::Stage::Received) fail(e_handle_state);
        while (r.ready.empty() && !r.eof) fill(r);
        return r.ready.size();
    }

    // Read the response and follow redirects the handle allows.
    void finish(Handle& r) {
        if (r.stage != Handle::Stage::Sending) fail(e_handle_state);
        for (int hop = 0;; ++hop) {
            r.note(receiving);
            read_head(r);
            r.note(received,{},static_cast<Dword>(r.ready.size()));
            const bool redirect = r.status == 301 || r.status == 302 || r.status == 303 ||
                                  r.status == 307 || r.status == 308;
            if (!redirect || !r.settings.redirects || (r.flags & flag_no_redirect) ||
                (r.winhttp && r.settings.redirect_policy == 0)) return;
            const auto location = find_header(r.response,"Location");
            if (!location || location->empty()) return;
            auto target = resolve(r,*location);
            if (!target) return;
            if (r.secure && !target->secure && !(r.winhttp && r.settings.redirect_policy == 2)) return;
            const bool keep_method = r.status == 307 || r.status == 308;
            if (keep_method && r.streamed) return;
            if (hop == 10) fail(e_redirect_failed);
            if (!keep_method && r.verb != "HEAD" && (r.status == 303 || r.verb == "POST")) {
                r.verb = "GET";
                r.body.clear();
                r.total = 0;
                std::erase_if(r.headers,[](const Header& h) {
                    return iequal(h.name,"Content-Length") || iequal(h.name,"Content-Type");
                });
            }
            if (!iequal(target->host,r.host) || target->port != r.port)
                std::erase_if(r.headers,[](const Header& h) { return iequal(h.name,"Authorization"); });
            r.disconnect();
            r.host = target->host;
            r.port = target->port;
            r.secure = target->secure;
            r.path = target->path;
            r.note(redirecting,r.url());
            begin(r);
        }
    }

    static std::optional<Url> resolve(const Handle& r, const string& location) {
        if (location.find("://") != string::npos) return parse_url(location);
        if (location.starts_with("//")) return parse_url((r.secure ? "https:" : "http:") + location);
        Url url{r.secure,r.host,"",r.port};
        if (location.starts_with("/")) url.path = location;
        else {
            auto base = r.path.substr(0,r.path.find('?'));
            base = base.substr(0,base.rfind('/') + 1);
            url.path = (base.empty() ? "/" : base) + location;
        }
        if (const auto hash = url.path.find('#'); hash != string::npos) url.path.resize(hash);
        return url;
    }

    // ------------------------------------------------------------ queries
    // Returns the requested header text, or the raw block for raw levels.
    std::optional<string> query_text(Handle& r, Dword level, const string& custom, unsigned index, bool& more) {
        const bool request = level & query_request;
        const auto base = level & 0xffff;
        more = false;
        if (!request && r.stage != Handle::Stage::Received) fail(e_handle_state);
        if (request && r.stage == Handle::Stage::Idle && base != 45) fail(e_handle_state);
        const auto& list = request ? r.sent : r.response;
        const string first = request ? r.verb + " " + r.path + " " + r.version
                                     : r.response_version + " " + std::to_string(r.status) + (r.reason.empty() ? "" : " " + r.reason);
        auto single = [&](std::optional<string> v) { return index == 0 ? v : std::nullopt; };
        switch (base) {
        case 18: return single(request ? r.version : r.response_version);
        case 19: return single(request ? std::nullopt : std::optional<string>(std::to_string(r.status)));
        case 20: return single(request ? std::nullopt : std::optional<string>(r.reason));
        case 45: return single(r.verb);
        case 21: case 22: {
            if (index) return std::nullopt;
            const string separator = base == 21 ? string(1,'\0') : "\r\n";
            string text = first + separator;
            for (const auto& h : list) text += h.name + ": " + h.value + separator;
            text += separator;
            if (base == 21) text.pop_back(); // the terminator supplies the final NUL
            return text;
        }
        case query_custom: {
            auto value = find_header(list,custom,index);
            more = value && find_header(list,custom,index + 1);
            return value;
        }
        default:
            if (base >= std::size(query_names) || query_names[base].empty()) fail(e_invalid_query);
            auto value = find_header(list,query_names[base],index);
            more = value && find_header(list,query_names[base],index + 1);
            return value;
        }
    }

    // Shared body of HttpQueryInfo and WinHttpQueryHeaders.
    Va query(Call& c, Handle& r, Dword level, Va name, Va buffer, Va length_ptr, Va index_ptr, bool wide) {
        auto& m = c.memory;
        if (!length_ptr) fail(invalid_parameter);
        const auto modifiers = level & 0xffff0000u & ~query_request;
        string custom;
        if ((level & 0xffff) == query_custom) {
            if (!name) fail(invalid_parameter);
            custom = wide ? utf8(c.wide(name,1024)) : c.narrow(name,1024);
        }
        const unsigned index = index_ptr ? m.read<Dword>(index_ptr) : 0;
        bool more = false;
        const auto value = query_text(r,level,custom,index,more);
        if (!value) fail(e_header_not_found);
        const auto capacity = m.read<Dword>(length_ptr);
        if (modifiers & (query_number | query_number64)) {
            const bool wide64 = modifiers & query_number64;
            std::uint64_t number = 0;
            std::size_t digits = 0;
            for (char ch : *value) {
                if (ch < '0' || ch > '9') break;
                number = number * 10 + static_cast<unsigned>(ch - '0');
                ++digits;
            }
            if (!digits) fail(e_invalid_header);
            const Dword need = wide64 ? 8 : 4;
            if (!buffer || capacity < need) { m.write<Dword>(length_ptr,need); fail(insufficient); }
            if (wide64) m.write<std::uint64_t>(buffer,number);
            else m.write<Dword>(buffer,static_cast<Dword>(number));
            m.write<Dword>(length_ptr,need);
        } else if (modifiers & query_systemtime) {
            const auto time = http_date(*value);
            if (!time) fail(e_invalid_header);
            if (!buffer || capacity < 16) { m.write<Dword>(length_ptr,16); fail(insufficient); }
            m.write(buffer,time->data(),16);
            m.write<Dword>(length_ptr,16);
        } else if (wide) {
            const auto text = latin1(*value);
            const auto need = static_cast<Dword>((text.size() + 1) * 2);
            if (!buffer || capacity < need) { m.write<Dword>(length_ptr,need); fail(insufficient); }
            m.write(buffer,text.data(),text.size() * 2);
            m.write<char16_t>(buffer + text.size() * 2,0);
            m.write<Dword>(length_ptr,need - 2);
        } else {
            const auto need = static_cast<Dword>(value->size() + 1);
            if (!buffer || capacity < need) { m.write<Dword>(length_ptr,need); fail(insufficient); }
            m.write(buffer,value->data(),value->size());
            m.write<char>(buffer + value->size(),0);
            m.write<Dword>(length_ptr,need - 1);
        }
        if (index_ptr) m.write<Dword>(index_ptr,index + 1);
        (void)more;
        return 1;
    }

    // ------------------------------------------------------------ options
    static unsigned timeout_value(Dword v) { return v == 0xffffffffu ? 0 : v; }

    Va set_option(Call& c, Name name, std::shared_ptr<Handle> h, Dword option, Va buffer, Dword length) {
        auto& m = c.memory;
        const bool winhttp = name.starts_with("WinHttp");
        const bool wide = winhttp || name.ends_with('W');
        auto dword = [&] {
            if (!buffer || length < 4) fail(invalid_parameter);
            return m.read<Dword>(buffer);
        };
        auto text = [&] {
            if (!buffer) fail(invalid_parameter);
            if (wide) {
                std::u16string s(length,u'\0');
                if (length) m.read(buffer,s.data(),length * 2);
                if (!length) s = c.wide(buffer,4096);
                if (const auto nul = s.find(u'\0'); nul != s.npos) s.resize(nul);
                return utf8(s);
            }
            string s(length,'\0');
            if (length) m.read(buffer,s.data(),length);
            if (!length) s = c.narrow(buffer,4096);
            if (const auto nul = s.find('\0'); nul != s.npos) s.resize(nul);
            return s;
        };
        // Options that tune connection reuse or buffering only.
        constexpr Dword advisory_inet[] = {3,4,11,12,37,38,39,50,65,73,74,81,91};
        constexpr Dword advisory_winhttp[] = {4,12,13,58,68,73,74,77,80,84,85,89,90,91,92,118,133};
        const auto advisory = [&](Dword o) {
            return winhttp ? std::ranges::find(advisory_winhttp,o) != std::end(advisory_winhttp)
                           : std::ranges::find(advisory_inet,o) != std::end(advisory_inet);
        };
        if (!h) {
            // WinINet keeps process-wide defaults for sessions opened later.
            if (!winhttp && (option == 2 || option == 5 || option == 6 || option == 7 || option == 8)) {
                const auto value = timeout_value(dword());
                std::lock_guard lock(mutex);
                (option == 2 ? defaults.connect : option == 6 || option == 8 ? defaults.receive : defaults.send) = value;
                return 1;
            }
            if (advisory(option)) return 1;
            fail(e_invalid_option);
        }
        std::lock_guard lock(h->mutex);
        auto& s = h->settings;
        if (winhttp) {
            switch (option) {
            case 2: dword(); return 1; // resolve timeout: the host resolver has its own
            case 3: s.connect = timeout_value(dword()); return 1;
            case 5: s.send = timeout_value(dword()); return 1;
            case 6: case 7: s.receive = timeout_value(dword()); return 1;
            case 31: s.security = dword(); return 1;
            case 41: h->agent = text(); return 1;
            case 45: if (!buffer || length < 8) fail(invalid_parameter); h->context = m.read<Va>(buffer); return 1;
            case 63: // WINHTTP_OPTION_DISABLE_FEATURE
                if (dword() & 1) s.cookies = false;
                if (dword() & 2) s.redirects = false;
                return 1;
            case 79: return 1;
            case 88: s.redirect_policy = std::min<Dword>(dword(),2); return 1;
            }
        } else {
            switch (option) {
            case 2: s.connect = timeout_value(dword()); return 1;
            case 5: case 7: s.send = timeout_value(dword()); return 1;
            case 6: case 8: s.receive = timeout_value(dword()); return 1;
            case 28: h->user = text(); return 1;
            case 29: h->password = text(); return 1;
            case 31: s.security = dword(); return 1;
            case 41: h->agent = text(); return 1;
            case 45: if (!buffer || length < 8) fail(invalid_parameter); h->context = m.read<Va>(buffer); return 1;
            }
        }
        if (advisory(option)) return 1;
        fail(e_invalid_option);
    }

    Va query_option(Call& c, Name name, Handle& h, Dword option, Va buffer, Va length_ptr) {
        auto& m = c.memory;
        const bool winhttp = name.starts_with("WinHttp");
        const bool wide = winhttp || name.ends_with('W');
        if (!length_ptr) fail(invalid_parameter);
        const auto capacity = m.read<Dword>(length_ptr);
        auto put = [&](const void* data, Dword size) -> Va {
            if (!buffer || capacity < size) { m.write<Dword>(length_ptr,size); fail(insufficient); }
            m.write(buffer,data,size);
            m.write<Dword>(length_ptr,size);
            return 1;
        };
        auto put_text = [&](const string& s) -> Va {
            if (wide) {
                const auto w = latin1(s);
                const auto need = static_cast<Dword>((w.size() + 1) * 2);
                if (!buffer || capacity < need) { m.write<Dword>(length_ptr,need); fail(insufficient); }
                m.write(buffer,w.data(),w.size() * 2);
                m.write<char16_t>(buffer + w.size() * 2,0);
                m.write<Dword>(length_ptr,winhttp ? static_cast<Dword>(w.size()) : need - 2);
                return 1;
            }
            const auto need = static_cast<Dword>(s.size() + 1);
            if (!buffer || capacity < need) { m.write<Dword>(length_ptr,need); fail(insufficient); }
            m.write(buffer,s.c_str(),need);
            m.write<Dword>(length_ptr,need - 1);
            return 1;
        };
        std::lock_guard lock(h.mutex);
        const auto& s = h.settings;
        auto dword = [&](Dword v) { return put(&v,4); };
        if (option == 9) {
            Dword type = winhttp ? static_cast<Dword>(h.kind) : h.kind == Kind::Session ? 1 : h.kind == Kind::Connect ? 3 : 13;
            return dword(type);
        }
        if (option == 34) {
            if (h.kind != Kind::Request) fail(e_handle_type);
            return put_text(h.url());
        }
        if (option == 31) return dword(s.security);
        if (option == 45) return put(&h.context,8);
        if (option == 41) return put_text(h.agent);
        if (winhttp) {
            switch (option) {
            case 3: return dword(s.connect);
            case 5: return dword(s.send);
            case 6: case 7: return dword(s.receive);
            case 88: return dword(s.redirect_policy);
            }
        } else {
            switch (option) {
            case 2: return dword(s.connect);
            case 5: case 7: return dword(s.send);
            case 6: case 8: return dword(s.receive);
            }
        }
        fail(e_invalid_option);
    }

    // -------------------------------------------------------------- APIs
    string text_arg(Call& c, Va p, bool wide, std::size_t limit = 65536) {
        if (!p) return {};
        return wide ? utf8(c.wide(p,limit)) : c.narrow(p,limit);
    }
    string text_arg(Call& c, Va p, Dword length, bool wide) {
        if (!p) return {};
        if (length == 0xffffffffu || length == 0) return text_arg(c,p,wide);
        if (wide) {
            std::u16string s(length,u'\0');
            c.memory.read(p,s.data(),length * 2);
            return utf8(s);
        }
        string s(length,'\0');
        c.memory.read(p,s.data(),length);
        return s;
    }

    std::shared_ptr<Handle> new_request(std::shared_ptr<Handle> connection, string verb, string object,
                                        string version, Dword flags, bool winhttp) {
        auto r = std::make_shared<Handle>(Kind::Request,winhttp);
        r->adopt(connection);
        r->flags = flags;
        r->secure = flags & flag_secure;
        r->host = connection->host;
        r->port = connection->default_port ? (r->secure ? 443 : 80) : connection->port;
        r->verb = verb.empty() ? "GET" : std::move(verb);
        if (object.empty()) object = "/";
        else if (object.front() != '/' && object.find("://") == string::npos) object = "/" + object;
        r->path = std::move(object);
        r->version = version.empty() ? "HTTP/1.1" : std::move(version);
        return r;
    }

    // InternetSetCookie[Ex](url, name, data[, flags, reserved]) and
    // InternetGetCookie[Ex](url, name, buffer, size*[, flags, reserved]).
    CookieJar::Place cookie_place(Call& c, bool wide) {
        const auto text = text_arg(c,c.arg(0),wide);
        const auto url = parse_url(text);
        if (!url) fail(text.empty() || text.find(':') != text.npos ? invalid_parameter : e_scheme);
        return {url->host,url->path,url->secure};
    }
    static constexpr Dword http_only = 0x2000; // INTERNET_COOKIE_HTTPONLY
    Va set_cookie(Name name, Call& c, bool wide) {
        const bool extended = name.starts_with("InternetSetCookieEx");
        if (!c.arg(0) || !c.arg(2)) fail(invalid_parameter);
        const auto place = cookie_place(c,wide);
        auto text = text_arg(c,c.arg(2),wide);
        if (c.arg(1)) text = text_arg(c,c.arg(1),wide)+"="+text;
        const bool http = extended && static_cast<Dword>(c.arg(3)) & http_only;
        const auto result = cookies->set(place,text,http);
        if (result == CookieJar::Result::Accepted) return 1; // COOKIE_STATE_ACCEPT too
        c.error(result == CookieJar::Result::Invalid ? invalid_parameter : 4317); // ERROR_INVALID_OPERATION
        return extended ? 5 : 0; // COOKIE_STATE_REJECT
    }
    Va get_cookie(Name name, Call& c, bool wide) {
        const bool extended = name.starts_with("InternetGetCookieEx");
        if (!c.arg(0) || !c.arg(3)) fail(invalid_parameter);
        const auto text = cookies->header(cookie_place(c,wide),extended && static_cast<Dword>(c.arg(4)) & http_only);
        if (text.empty()) {
            c.memory.write<Dword>(c.arg(3),0);
            fail(259); // ERROR_NO_MORE_ITEMS
        }
        const auto value = latin1(text);
        const auto needed = static_cast<Dword>(value.size()+1), bytes = needed*(wide ? 2 : 1);
        const auto room = c.memory.read<Dword>(c.arg(3));
        const bool fits = c.arg(2) && room >= needed;
        c.memory.write<Dword>(c.arg(3),fits ? needed : bytes);
        if (!c.arg(2)) return 1;
        if (!fits) fail(insufficient);
        if (wide) c.memory.write(c.arg(2),value.c_str(),bytes);
        else c.memory.write(c.arg(2),text.c_str(),bytes);
        return 1;
    }

    Va call(Name name, Call& c) {
        const bool winhttp = name.starts_with("WinHttp");
        const bool wide = winhttp || name.ends_with('W');
        auto& m = c.memory;

        if (name.starts_with("InternetSetCookie")) return set_cookie(name,c,wide);
        if (name.starts_with("InternetGetCookie")) return get_cookie(name,c,wide);
        // (window, request, error, flags, data**): the question about the error
        // is not asked, which is what cancelling it amounts to.
        if (name == "InternetErrorDlg") return static_cast<Dword>(c.arg(2)) ? 1223 : 0;
        if (name.starts_with("Ftp") || name.starts_with("Gopher") || name.starts_with("InternetFindNextFile")) {
            // InternetConnect opens HTTP servers only, so no handle is one
            // of a file server.
            (void)find(c.arg(0),false);
            fail(e_handle_type);
        }
        if (name == "InternetOpenW" || name == "InternetOpenA" || name == "WinHttpOpen") {
            const auto flags = static_cast<Dword>(c.arg(4));
            auto h = std::make_shared<Handle>(Kind::Session,winhttp);
            {
                std::lock_guard lock(mutex);
                h->settings = defaults;
            }
            h->asynchronous = flags & 0x10000000;
            h->agent = text_arg(c,c.arg(0),wide);
            h->jar = winhttp ? std::make_shared<CookieJar>() : cookies;
            return insert(std::move(h));
        }
        if (name == "InternetConnectW" || name == "InternetConnectA" || name == "WinHttpConnect") {
            auto session = find(c.arg(0),winhttp);
            if (session->kind != Kind::Session) fail(e_handle_type);
            const auto host = text_arg(c,c.arg(1),wide);
            if (host.empty()) fail(winhttp ? invalid_parameter : e_invalid_url);
            const auto port = static_cast<std::uint16_t>(c.arg(2));
            if (!winhttp && static_cast<Dword>(c.arg(5)) != 3) fail(not_supported); // HTTP only
            auto h = std::make_shared<Handle>(Kind::Connect,winhttp);
            h->adopt(session);
            h->host = host.front() == '[' && host.back() == ']' ? host.substr(1,host.size() - 2) : host;
            h->port = port;
            h->default_port = port == 0;
            if (!winhttp) {
                h->user = text_arg(c,c.arg(3),wide);
                h->password = text_arg(c,c.arg(4),wide);
                h->context = c.arg(7);
            }
            return insert(std::move(h));
        }
        if (name == "HttpOpenRequestW" || name == "HttpOpenRequestA" || name == "WinHttpOpenRequest") {
            auto connection = find(c.arg(0),winhttp);
            if (connection->kind != Kind::Connect) fail(e_handle_type);
            auto r = new_request(connection,text_arg(c,c.arg(1),wide),text_arg(c,c.arg(2),wide),
                                 text_arg(c,c.arg(3),wide),static_cast<Dword>(c.arg(6)),winhttp);
            r->referrer = text_arg(c,c.arg(4),wide);
            if (const auto types = c.arg(5))
                for (Va at = types; ; at += 8) {
                    const auto p = m.read<Va>(at);
                    if (!p) break;
                    r->accept.push_back(text_arg(c,p,wide,1024));
                    if (r->accept.size() > 64) break;
                }
            if (!winhttp) r->context = c.arg(7);
            return insert(std::move(r));
        }
        if (name == "InternetOpenUrlW" || name == "InternetOpenUrlA") {
            auto session = find(c.arg(0),false);
            if (session->kind != Kind::Session) fail(e_handle_type);
            const auto text = text_arg(c,c.arg(1),wide);
            const auto url = parse_url(text);
            if (!url) fail(text.find("://") == string::npos ? e_invalid_url : e_scheme);
            auto connection = std::make_shared<Handle>(Kind::Connect,false);
            connection->adopt(session);
            connection->host = url->host;
            connection->port = url->port;
            auto flags = static_cast<Dword>(c.arg(4));
            if (url->secure) flags |= flag_secure;
            auto r = new_request(connection,"GET",url->path,"HTTP/1.1",flags,false);
            r->context = c.arg(5);
            std::lock_guard lock(r->mutex);
            if (c.arg(2)) add_headers(r->headers,text_arg(c,c.arg(2),static_cast<Dword>(c.arg(3)),wide),replace | add);
            // The caller sends an asynchronous request itself.
            if (r->asynchronous && r->context) return insert(std::move(r));
            begin(*r);
            finish(*r);
            return insert(std::move(r));
        }
        if (name == "HttpAddRequestHeadersW" || name == "HttpAddRequestHeadersA" || name == "WinHttpAddRequestHeaders") {
            auto r = request(c.arg(0),winhttp);
            if (!c.arg(1)) fail(invalid_parameter);
            std::lock_guard lock(r->mutex);
            add_headers(r->headers,text_arg(c,c.arg(1),static_cast<Dword>(c.arg(2)),wide),static_cast<Dword>(c.arg(3)));
            return 1;
        }
        if (name == "HttpSendRequestW" || name == "HttpSendRequestA" || name == "WinHttpSendRequest") {
            auto r = request(c.arg(0),winhttp);
            std::lock_guard lock(r->mutex);
            if (c.arg(1)) add_headers(r->headers,text_arg(c,c.arg(1),static_cast<Dword>(c.arg(2)),wide),replace | add);
            const auto optional_size = static_cast<Dword>(c.arg(4));
            r->body.assign(optional_size,'\0');
            if (optional_size) {
                if (!c.arg(3)) fail(invalid_parameter);
                m.read(c.arg(3),r->body.data(),optional_size);
            }
            r->streamed = false;
            r->total = winhttp ? std::max<std::uint64_t>(static_cast<Dword>(c.arg(5)),optional_size) : optional_size;
            if (winhttp && c.arg(6)) r->context = c.arg(6);
            begin(*r);
            if (!winhttp) finish(*r);
            return 1;
        }
        if (name == "HttpSendRequestExW" || name == "HttpSendRequestExA") {
            auto r = request(c.arg(0),false);
            std::lock_guard lock(r->mutex);
            r->body.clear();
            r->total = 0;
            r->streamed = false;
            if (const auto in = c.arg(1)) {
                // INTERNET_BUFFERS: header text and the announced body size.
                const auto header = m.read<Va>(in + 16);
                const auto header_length = m.read<Dword>(in + 24);
                if (header) add_headers(r->headers,text_arg(c,header,header_length,wide),replace | add);
                const auto data = m.read<Va>(in + 32);
                const auto data_length = m.read<Dword>(in + 40);
                r->total = std::max<std::uint64_t>(m.read<Dword>(in + 44),data_length);
                if (data && data_length) {
                    r->body.assign(data_length,'\0');
                    m.read(data,r->body.data(),data_length);
                }
            }
            begin(*r);
            return 1;
        }
        if (name == "HttpEndRequestW" || name == "HttpEndRequestA" || name == "WinHttpReceiveResponse") {
            auto r = request(c.arg(0),winhttp);
            std::lock_guard lock(r->mutex);
            finish(*r);
            return 1;
        }
        if (name == "InternetWriteFile" || name == "WinHttpWriteData") {
            auto r = request(c.arg(0),winhttp);
            std::lock_guard lock(r->mutex);
            const auto size = static_cast<Dword>(c.arg(2));
            string data(size,'\0');
            if (size) {
                if (!c.arg(1)) fail(invalid_parameter);
                m.read(c.arg(1),data.data(),size);
            }
            write(*r,data.data(),size);
            if (c.arg(3)) m.write<Dword>(c.arg(3),size);
            return 1;
        }
        if (name == "HttpQueryInfoW" || name == "HttpQueryInfoA") {
            auto r = request(c.arg(0),false);
            std::lock_guard lock(r->mutex);
            const auto level = static_cast<Dword>(c.arg(1));
            // A custom query names the header in the output buffer.
            return query(c,*r,level,(level & 0xffff) == query_custom ? c.arg(2) : 0,c.arg(2),c.arg(3),c.arg(4),wide);
        }
        if (name == "WinHttpQueryHeaders") {
            auto r = request(c.arg(0),true);
            std::lock_guard lock(r->mutex);
            return query(c,*r,static_cast<Dword>(c.arg(1)),c.arg(2),c.arg(3),c.arg(4),c.arg(5),true);
        }
        if (name == "InternetReadFile" || name == "WinHttpReadData") {
            auto r = request(c.arg(0),winhttp);
            std::lock_guard lock(r->mutex);
            const auto size = static_cast<Dword>(c.arg(2));
            if (!c.arg(3) && !winhttp) fail(invalid_parameter);
            if (size && !c.arg(1)) fail(invalid_parameter);
            string data(size,'\0');
            const auto n = read(*r,data.data(),size,!winhttp);
            if (n) m.write(c.arg(1),data.data(),n);
            if (c.arg(3)) m.write<Dword>(c.arg(3),static_cast<Dword>(n));
            return 1;
        }
        if (name == "InternetReadFileExA" || name == "InternetReadFileExW") {
            auto r = request(c.arg(0),false);
            std::lock_guard lock(r->mutex);
            const auto buffers = c.arg(1);
            if (!buffers) fail(invalid_parameter);
            const auto out = m.read<Va>(buffers + 32);
            const auto size = m.read<Dword>(buffers + 40);
            string data(size,'\0');
            const auto n = read(*r,data.data(),size,true);
            if (n) m.write(out,data.data(),n);
            m.write<Dword>(buffers + 40,static_cast<Dword>(n));
            return 1;
        }
        if (name == "InternetQueryDataAvailable" || name == "WinHttpQueryDataAvailable") {
            auto r = request(c.arg(0),winhttp);
            std::lock_guard lock(r->mutex);
            const auto n = available(*r);
            if (c.arg(1)) m.write<Dword>(c.arg(1),static_cast<Dword>(std::min<std::size_t>(n,UINT32_MAX)));
            return 1;
        }
        if (name == "InternetCloseHandle" || name == "WinHttpCloseHandle") {
            std::shared_ptr<Handle> h;
            {
                std::lock_guard lock(mutex);
                const auto it = handles.find(c.arg(0));
                if (it == handles.end() || it->second->winhttp != winhttp) fail(6);
                h = std::move(it->second);
                handles.erase(it);
            }
            // A thread blocked on this request fails with ERROR_INTERNET_OPERATION_CANCELLED.
            if (h->kind == Kind::Request) h->abort();
            return 1;
        }
        if (name == "InternetSetOptionW" || name == "InternetSetOptionA" || name == "WinHttpSetOption") {
            std::shared_ptr<Handle> h = c.arg(0) ? find(c.arg(0),winhttp) : nullptr;
            return set_option(c,name,h,static_cast<Dword>(c.arg(1)),c.arg(2),static_cast<Dword>(c.arg(3)));
        }
        if (name == "InternetQueryOptionW" || name == "InternetQueryOptionA" || name == "WinHttpQueryOption") {
            if (!c.arg(0)) fail(e_invalid_option);
            auto h = find(c.arg(0),winhttp);
            return query_option(c,name,*h,static_cast<Dword>(c.arg(1)),c.arg(2),c.arg(3));
        }
        if (name == "WinHttpSetTimeouts") {
            auto h = find(c.arg(0),true);
            const auto value = [&](unsigned i) {
                const auto v = static_cast<std::int32_t>(c.arg(i));
                if (v < -1) fail(invalid_parameter);
                return v <= 0 ? 0u : static_cast<unsigned>(v);
            };
            const auto connect_ms = value(2), send_ms = value(3), receive_ms = value(4);
            value(1);
            std::lock_guard lock(h->mutex);
            h->settings.connect = connect_ms;
            h->settings.send = send_ms;
            h->settings.receive = receive_ms;
            return 1;
        }
        if (name == "WinHttpCheckPlatform") return 1;
        // Proxy discovery: the guest has no Internet Explorer settings, no
        // configured default proxy and no auto-proxy script (Qt Network
        // calls all three whenever it resolves them).
        if (name == "WinHttpGetIEProxyConfigForCurrentUser") {
            // WINHTTP_CURRENT_USER_IE_PROXY_CONFIG: fAutoDetect, then three
            // string pointers the caller would release with GlobalFree.
            if (!c.arg(0)) fail(invalid_parameter);
            const std::array<Va,4> none{};
            m.write(c.arg(0),none);
            return 1;
        }
        if (name == "WinHttpGetDefaultProxyConfiguration") {
            // WINHTTP_PROXY_INFO: WINHTTP_ACCESS_TYPE_NO_PROXY, no strings.
            if (!c.arg(0)) fail(invalid_parameter);
            const std::array<Va,3> direct{1,0,0};
            m.write(c.arg(0),direct);
            return 1;
        }
        if (name == "WinHttpGetProxyForUrl" || name == "WinHttpDetectAutoProxyConfigUrl") fail(12180); // ERROR_WINHTTP_AUTODETECTION_FAILED
        if (name == "InternetGetLastResponseInfoW" || name == "InternetGetLastResponseInfoA") {
            // Only FTP and Gopher servers leave extended response text.
            if (!c.arg(0) || !c.arg(2)) fail(invalid_parameter);
            m.write<Dword>(c.arg(0),0);
            const auto capacity = m.read<Dword>(c.arg(2));
            if (c.arg(1) && capacity) {
                if (wide) m.write<char16_t>(c.arg(1),0);
                else m.write<char>(c.arg(1),0);
            }
            m.write<Dword>(c.arg(2),0);
            return 1;
        }
        if (name == "InternetAttemptConnect") return network == Network::Host ? 0 : e_name;
        fail(invalid_parameter);
    }
};

HttpSessions::HttpSessions(Network network) : impl_(std::make_unique<Impl>()) { impl_->network = network; }
HttpSessions::~HttpSessions() = default;

void HttpSessions::request_stop() {
    std::lock_guard lock(impl_->mutex);
    for (const auto& [value,handle] : impl_->handles) handle->abort();
}
HttpSessions::Ref HttpSessions::object(Va handle) {
    std::lock_guard lock(impl_->mutex);
    const auto it = impl_->handles.find(handle);
    return it == impl_->handles.end() ? nullptr : it->second;
}
bool HttpSessions::asynchronous(const Object& object) { return object.asynchronous; }
bool HttpSessions::is_request(const Object& object) { return object.kind == Kind::Request; }
bool HttpSessions::buffered(const Object& object) {
    std::lock_guard lock(const_cast<Object&>(object).mutex);
    return object.stage == Object::Stage::Received && (object.eof || !object.ready.empty());
}
Va HttpSessions::context(const Object& object) { return object.context; }
HttpSessions::Watcher HttpSessions::watcher(const Object& object) {
    std::lock_guard lock(const_cast<Object&>(object).watching);
    return object.watcher;
}
HttpSessions::Watcher HttpSessions::watch(Object& object, Watcher next) {
    std::lock_guard lock(object.watching);
    return std::exchange(object.watcher,next);
}
std::vector<HttpSessions::Notice> HttpSessions::take_notices(Object& object) {
    std::lock_guard lock(object.watching);
    return std::exchange(object.notices,{});
}

bool HttpSessions::supports(std::string_view name) {
    constexpr std::string_view api[]{
        "InternetOpenW","InternetOpenA","InternetConnectW","InternetConnectA","HttpOpenRequestW",
        "HttpOpenRequestA","HttpAddRequestHeadersW","HttpAddRequestHeadersA","HttpSendRequestW",
        "HttpSendRequestA","HttpSendRequestExW","HttpSendRequestExA","HttpEndRequestW","HttpEndRequestA",
        "InternetWriteFile","HttpQueryInfoW","HttpQueryInfoA","InternetReadFile","InternetReadFileExA",
        "InternetReadFileExW","InternetQueryDataAvailable","InternetCloseHandle","InternetOpenUrlW",
        "InternetOpenUrlA","InternetSetOptionW","InternetSetOptionA","InternetQueryOptionW",
        "InternetQueryOptionA","InternetGetLastResponseInfoW","InternetGetLastResponseInfoA",
        "InternetAttemptConnect","InternetErrorDlg",
        "InternetSetCookieA","InternetSetCookieW","InternetSetCookieExA","InternetSetCookieExW",
        "InternetGetCookieA","InternetGetCookieW","InternetGetCookieExA","InternetGetCookieExW",
        "InternetFindNextFileA","InternetFindNextFileW",
        "FtpCommandA","FtpCommandW","FtpCreateDirectoryA","FtpCreateDirectoryW","FtpDeleteFileA","FtpDeleteFileW",
        "FtpFindFirstFileA","FtpFindFirstFileW","FtpGetCurrentDirectoryA","FtpGetCurrentDirectoryW",
        "FtpGetFileA","FtpGetFileW","FtpGetFileSize","FtpOpenFileA","FtpOpenFileW","FtpPutFileA","FtpPutFileW",
        "FtpRemoveDirectoryA","FtpRemoveDirectoryW","FtpRenameFileA","FtpRenameFileW",
        "FtpSetCurrentDirectoryA","FtpSetCurrentDirectoryW",
        "GopherFindFirstFileA","GopherFindFirstFileW","GopherGetAttributeA","GopherGetAttributeW",
        "GopherOpenFileA","GopherOpenFileW",
        "WinHttpOpen","WinHttpConnect","WinHttpOpenRequest","WinHttpAddRequestHeaders","WinHttpSendRequest",
        "WinHttpReceiveResponse","WinHttpWriteData","WinHttpQueryHeaders","WinHttpReadData",
        "WinHttpQueryDataAvailable","WinHttpCloseHandle","WinHttpSetOption","WinHttpQueryOption",
        "WinHttpSetTimeouts","WinHttpCheckPlatform","WinHttpGetIEProxyConfigForCurrentUser",
        "WinHttpGetDefaultProxyConfiguration","WinHttpGetProxyForUrl","WinHttpDetectAutoProxyConfigUrl"
    };
    return std::ranges::find(api,name) != std::end(api);
}

std::optional<Va> HttpSessions::dispatch(std::string_view name, Call& c) {
    if (!supports(name)) return std::nullopt;
    const bool winhttp = name.starts_with("WinHttp");
    try {
        return impl_->call(name,c);
    } catch (const Failure& f) {
        Dword code = f.code;
        if (winhttp) {
            // WinHTTP reports certificate and channel problems as one failure.
            if (code == e_date || code == e_cn || code == e_invalid_ca || code == e_channel) code = e_secure_failure;
            if (code == e_reset) code = e_aborted;
        }
        c.error(code);
    } catch (const MemoryFault&) {
        c.error(998);
    } catch (const std::bad_alloc&) {
        c.error(not_enough_memory);
    } catch (const std::runtime_error&) {
        c.error(invalid_parameter); // unterminated guest string
    }
    return 0;
}

} // namespace transmute::win64
