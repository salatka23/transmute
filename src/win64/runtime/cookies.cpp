#include "win64/runtime/cookies.hpp"

#include <algorithm>
#include <cctype>
#include <ctime>

namespace transmute::win64 {
namespace {

std::string lower(std::string_view text) {
    std::string out(text);
    for (auto& c : out) c = char(std::tolower(static_cast<unsigned char>(c)));
    return out;
}
std::string_view trim(std::string_view text) {
    const auto space = [](char c) { return c == ' ' || c == '\t'; };
    while (!text.empty() && space(text.front())) text.remove_prefix(1);
    while (!text.empty() && space(text.back())) text.remove_suffix(1);
    return text;
}
std::string directory(std::string_view path) {
    path = path.substr(0,path.find('?'));
    const auto slash = path.rfind('/');
    return slash == path.npos ? "/" : std::string(path.substr(0,slash+1));
}
bool below(std::string_view host, std::string_view domain) {
    return host == domain || (host.size() > domain.size() && host.ends_with(domain) &&
                              host[host.size()-domain.size()-1] == '.');
}
bool address(std::string_view host) {
    return host.find(':') != host.npos || host.find_first_not_of("0123456789.") == host.npos;
}
std::optional<std::time_t> date(std::string_view text) {
    for (const char* form : {"%a, %d %b %Y %H:%M:%S","%a, %d-%b-%Y %H:%M:%S","%a, %d-%b-%y %H:%M:%S","%a %b %d %H:%M:%S %Y"}) {
        std::tm tm{};
        if (::strptime(std::string(text).c_str(),form,&tm)) return ::timegm(&tm);
    }
    return std::nullopt;
}

} // namespace

CookieJar::Result CookieJar::set(const Place& from, std::string_view text, bool http) {
    if (from.host.empty()) return Result::Invalid;
    const auto host = lower(from.host);
    Cookie cookie;
    cookie.domain = host;
    cookie.exact = true;
    cookie.path = directory(from.path);

    const auto take = [&] {
        const auto end = text.find(';');
        const auto part = trim(text.substr(0,end));
        text.remove_prefix(end == text.npos ? text.size() : end+1);
        return part;
    };
    const auto pair = take();
    const auto equals = pair.find('=');
    cookie.bare = equals == pair.npos;
    cookie.name = trim(pair.substr(0,equals));
    if (!cookie.bare) cookie.value = trim(pair.substr(equals+1));
    if (cookie.name.empty()) return Result::Invalid;

    const auto now = Clock::now();
    bool aged = false; // Max-Age is stronger than Expires
    while (!text.empty()) {
        const auto part = take();
        const auto at = part.find('=');
        const auto name = lower(trim(part.substr(0,at)));
        const auto value = at == part.npos ? std::string_view() : trim(part.substr(at+1));
        if (name == "domain" && !value.empty()) {
            auto domain = lower(value);
            if (domain.front() == '.') domain.erase(0,1);
            if (domain != host && (address(host) || domain.find('.') == domain.npos || !below(host,domain)))
                return Result::Invalid;
            cookie.exact = false;
            cookie.domain = std::move(domain);
        } else if (name == "path" && value.starts_with('/')) cookie.path = value;
        else if (name == "secure") cookie.secure = true;
        else if (name == "httponly") cookie.http = true;
        else if (name == "max-age") {
            long long seconds = 0;
            const bool minus = value.starts_with('-');
            const auto digits = value.substr(minus);
            if (digits.empty() || digits.find_first_not_of("0123456789") != digits.npos) continue;
            for (const char c : digits) seconds = std::min(seconds*10+(c-'0'),3153600000LL); // a century
            cookie.expires = now+std::chrono::seconds(minus ? -1 : seconds);
            aged = true;
        } else if (name == "expires" && !aged) {
            if (const auto when = date(value)) cookie.expires = Clock::from_time_t(*when);
        }
    }
    if (cookie.http && !http) return Result::Refused;

    std::lock_guard lock(mutex_);
    const auto same = std::ranges::find_if(cookies_,[&](const Cookie& c) {
        return c.name == cookie.name && c.domain == cookie.domain && c.exact == cookie.exact && c.path == cookie.path;
    });
    if (same != cookies_.end()) {
        if (same->http && !http) return Result::Refused;
        cookies_.erase(same);
    }
    if (cookie.expires && *cookie.expires <= now) return Result::Accepted; // it only removes
    constexpr std::size_t most = 3000;
    if (cookies_.size() >= most) cookies_.erase(cookies_.begin());
    cookies_.push_back(std::move(cookie));
    return Result::Accepted;
}

std::string CookieJar::header(const Place& to, bool http, bool newest_first) {
    const auto host = lower(to.host), folder = directory(to.path);
    const auto path = to.path.substr(0,to.path.find('?'));
    const auto now = Clock::now();
    std::lock_guard lock(mutex_);
    std::erase_if(cookies_,[&](const Cookie& c) { return c.expires && *c.expires <= now; });
    std::vector<const Cookie*> found;
    for (const auto& c : cookies_) {
        if (c.exact ? c.domain != host : !below(host,c.domain)) continue;
        if (!folder.starts_with(c.path) && path != c.path) continue;
        if ((c.secure && !to.secure) || (c.http && !http)) continue;
        found.push_back(&c);
    }
    if (newest_first) std::ranges::reverse(found);
    std::string out;
    for (const auto* c : found) {
        if (!out.empty()) out += "; ";
        out += c->name;
        if (!c->bare) out += '='+c->value;
    }
    return out;
}

} // namespace transmute::win64
