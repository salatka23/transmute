#include "win64/host/darwin/time_zone.hpp"

#include "win64/runtime/core_foundation.hpp"

#include <cmath>
#include <memory>
#include <type_traits>

namespace transmute::win64::host {
namespace {
struct Release { void operator()(CFTypeRef object) const { CFRelease(object); } };
template <class Ref> using Owned = std::unique_ptr<std::remove_pointer_t<Ref>,Release>;
} // namespace

std::string system_time_zone() {
    const Owned<CFTimeZoneRef> zone(CFTimeZoneCopySystem());
    char text[128]{};
    if (!zone || !CFStringGetCString(CFTimeZoneGetName(zone.get()),text,sizeof text,kCFStringEncodingUTF8)) return "UTC";
    return text;
}

std::vector<ZoneState> time_zone_states(const std::string& name, std::int64_t from, std::int64_t to) {
    const Owned<CFStringRef> text(CFStringCreateWithCString(nullptr,name.c_str(),kCFStringEncodingUTF8));
    if (!text) return {};
    const Owned<CFTimeZoneRef> zone(CFTimeZoneCreateWithName(nullptr,text.get(),false));
    if (!zone) return {};
    std::vector<ZoneState> out;
    const auto add = [&](CFAbsoluteTime at) {
        out.push_back({std::int64_t(std::llround(at+kCFAbsoluteTimeIntervalSince1970)),
                       int(std::lround(CFTimeZoneGetSecondsFromGMT(zone.get(),at))),
                       int(std::lround(CFTimeZoneGetDaylightSavingTimeOffset(zone.get(),at)))});
    };
    CFAbsoluteTime at = double(from)-kCFAbsoluteTimeIntervalSince1970;
    const CFAbsoluteTime end = double(to)-kCFAbsoluteTimeIntervalSince1970;
    add(at);
    while (out.size() < 1000) {
        const auto next = CFTimeZoneGetNextDaylightSavingTimeTransition(zone.get(),at);
        if (next <= at || next >= end) break;
        add(at = next);
    }
    return out;
}

} // namespace transmute::win64::host
