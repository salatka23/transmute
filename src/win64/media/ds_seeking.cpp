#include "win64/media/ds.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

// IMediaSeeking for sources, and for renderers that pass it on.
namespace transmute::win64::media::ds {

// ---- Sources -----------------------------------------------------------

Time Seeking::shown(Time t) const {
    const auto u = unit(time_format).value_or(1);
    return u == 1 ? t : Time(std::llround(double(t) / u));
}

Va Seeking::GetCapabilities(Context& x) { return x.put(1, capabilities) ? s_ok : e_pointer; }
Va Seeking::CheckCapabilities(Context& x) {
    if (!x.arg(1)) return e_pointer;
    const auto wanted = x.memory.read<Dword>(x.arg(1)), both = wanted & capabilities;
    x.put(1, both);
    return !both ? e_fail : both == wanted ? s_ok : s_false;
}
Va Seeking::IsFormatSupported(Context& x) {
    if (!x.arg(1)) return e_pointer;
    return unit(x.id(1)) ? s_ok : s_false;
}
Va Seeking::QueryPreferredFormat(Context& x) { return x.put(1, time_media) ? s_ok : e_pointer; }
Va Seeking::GetTimeFormat(Context& x) { return x.put(1, time_format) ? s_ok : e_pointer; }
Va Seeking::IsUsingTimeFormat(Context& x) {
    if (!x.arg(1)) return e_pointer;
    return x.id(1) == time_format ? s_ok : s_false;
}
Va Seeking::SetTimeFormat(Context& x) {
    if (!x.arg(1)) return e_pointer;
    if (!unit(x.id(1))) return e_invalid_arg;
    time_format = x.id(1);
    return s_ok;
}
Va Seeking::GetDuration(Context& x) { return x.put(1, shown(duration)) ? s_ok : e_pointer; }
Va Seeking::GetStopPosition(Context& x) { return x.put(1, shown(stop)) ? s_ok : e_pointer; }
Va Seeking::GetCurrentPosition(Context& x) { return x.put(1, shown(current)) ? s_ok : e_pointer; }
Va Seeking::ConvertTimeFormat(Context& x) {
    if (!x.arg(1)) return e_pointer;
    const auto to = unit(x.arg(2) ? x.id(2) : time_format), from = unit(x.arg(4) ? x.id(4) : time_format);
    if (!to || !from) return e_invalid_arg;
    const auto value = Time(x.arg(3));
    x.put(1, *to == *from ? value : Time(std::llround(double(value) * *from / *to)));
    return s_ok;
}
Va Seeking::SetPositions(Context& x) {
    const auto u = unit(time_format).value_or(1);
    const auto now = x.u32(2), end = x.u32(4);
    const auto given = [&](unsigned i) { return Time(std::llround(double(x.memory.read<Time>(x.arg(i))) * (u == 1 ? 1 : u))); };
    const auto exact = [&](unsigned i) { return u == 1 ? x.memory.read<Time>(x.arg(i)) : given(i); };
    auto new_current = current, new_stop = stop;
    if (now & position_mask) {
        if (!x.arg(1)) return e_pointer;
        if ((now & position_mask) == position_incremental) return e_invalid_arg;
        new_current = exact(1) + ((now & position_mask) == position_relative ? current : 0);
    }
    if (end & position_mask) {
        if (!x.arg(3)) return e_pointer;
        const auto how = end & position_mask;
        new_stop = exact(3) + (how == position_relative ? stop : how == position_incremental ? new_current : 0);
    }
    if (new_current < 0 || new_stop < 0) return e_invalid_arg;
    const bool moved = now & position_mask, ends = end & position_mask;
    current = new_current, stop = new_stop;
    if (moved || ends) if (const auto hr = seek(x, now); failed(hr)) return hr;
    if (now & position_return_time) x.put(1, shown(current));
    if (end & position_return_time) x.put(3, shown(stop));
    return s_ok;
}
Va Seeking::GetPositions(Context& x) {
    x.put(1, shown(current));
    x.put(2, shown(stop));
    return s_ok;
}
Va Seeking::GetAvailable(Context& x) {
    x.put(1, Time{});
    x.put(2, shown(duration));
    return s_ok;
}
Va Seeking::SetRate(Context& x) {
    const auto wanted = x.call.fp<double>(1);
    if (!(wanted > 0)) return e_invalid_arg;
    rate = wanted;
    return rate_changed(x);
}
Va Seeking::GetRate(Context& x) { return x.put(1, rate) ? s_ok : e_pointer; }
Va Seeking::GetPreroll(Context&) { return e_not_impl; }

// ---- Renderers ---------------------------------------------------------

Dword Passing::upstream(Context& x, Ptr& out) {
    const auto pin = passing_pin();
    if (!pin) return e_not_connected;
    const auto peer = connected_to(x, pin);
    if (!peer) return e_not_connected;
    return failed(x.query(peer.get(), iid_seeking, out)) ? e_not_impl : s_ok;
}
Va Passing::pass(Context& x, unsigned slot) {
    Ptr to;
    if (const auto hr = upstream(x, to)) return hr;
    return Dword(x.invoke(to.get(), slot, x.arg(1), x.arg(2), x.arg(3), x.arg(4)));
}
Va Passing::GetCapabilities(Context& x) { return pass(x, 3); }
Va Passing::CheckCapabilities(Context& x) { return pass(x, 4); }
Va Passing::IsFormatSupported(Context& x) { return pass(x, 5); }
Va Passing::QueryPreferredFormat(Context& x) { return pass(x, 6); }
Va Passing::GetTimeFormat(Context& x) { return pass(x, 7); }
Va Passing::IsUsingTimeFormat(Context& x) { return pass(x, 8); }
Va Passing::SetTimeFormat(Context& x) { return pass(x, 9); }
Va Passing::GetDuration(Context& x) { return pass(x, 10); }
Va Passing::GetStopPosition(Context& x) { return pass(x, 11); }
Va Passing::GetCurrentPosition(Context& x) { return pass(x, 12); }
Va Passing::ConvertTimeFormat(Context& x) { return pass(x, 13); }
Va Passing::SetPositions(Context& x) { return pass(x, 14); }
Va Passing::GetPositions(Context& x) { return pass(x, 15); }
Va Passing::GetAvailable(Context& x) { return pass(x, 16); }
Va Passing::SetRate(Context& x) {
    Ptr to;
    if (const auto hr = upstream(x, to)) return hr;
    return Dword(x.invoke_fp(to.get(), 17, {std::bit_cast<Va>(x.call.fp<double>(1))}, {{0, 8}, 0}));
}
Va Passing::GetRate(Context& x) { return pass(x, 18); }
Va Passing::GetPreroll(Context& x) { return pass(x, 19); }

// ---- IMediaPosition ----------------------------------------------------

namespace {
Dword own_seeking(Context& x, Ptr& out) { return x.query(x.arg(0), iid_seeking, out); }
} // namespace

Va Positioned::put_time(Context& x, unsigned slot) {
    if (!x.arg(1)) return e_pointer;
    Ptr s;
    if (const auto hr = own_seeking(x, s); failed(hr)) return hr;
    Scratch cell(x, 8);
    const auto hr = Dword(x.invoke(s.get(), slot, cell));
    if (!failed(hr)) x.put(1, double(x.memory.read<Time>(cell)) / double(second));
    return hr;
}
Va Positioned::Duration(Context& x) { return put_time(x, 10); }
Va Positioned::CurrentPosition(Context& x) { return put_time(x, 12); }
Va Positioned::StopTime(Context& x) { return put_time(x, 11); }
Va Positioned::PrerollTime(Context& x) { return put_time(x, 19); }
Va Positioned::SetPrerollTime(Context&) { return e_not_impl; }
Va Positioned::SetCurrentPosition(Context& x) {
    Ptr s;
    if (const auto hr = own_seeking(x, s); failed(hr)) return hr;
    Scratch cell(x, 8);
    x.memory.write(cell, Time(std::llround(x.call.fp<double>(1) * double(second))));
    return Dword(x.invoke(s.get(), 14, cell, position_absolute, 0, position_none));
}
Va Positioned::SetStopTime(Context& x) {
    Ptr s;
    if (const auto hr = own_seeking(x, s); failed(hr)) return hr;
    Scratch cell(x, 8);
    x.memory.write(cell, Time(std::llround(x.call.fp<double>(1) * double(second))));
    return Dword(x.invoke(s.get(), 14, 0, position_none, cell, position_absolute));
}
Va Positioned::SetRate(Context& x) {
    Ptr s;
    if (const auto hr = own_seeking(x, s); failed(hr)) return hr;
    return Dword(x.invoke_fp(s.get(), 17, {std::bit_cast<Va>(x.call.fp<double>(1))}, {{0, 8}, 0}));
}
Va Positioned::Rate(Context& x) {
    Ptr s;
    if (const auto hr = own_seeking(x, s); failed(hr)) return hr;
    return Dword(x.invoke(s.get(), 18, x.arg(1)));
}
namespace {
Va can_seek(Context& x, Dword capability) {
    if (!x.arg(1)) return e_pointer;
    Ptr s;
    if (const auto hr = own_seeking(x, s); failed(hr)) return hr;
    Scratch cell(x, 8);
    const auto hr = Dword(x.invoke(s.get(), 3, cell));
    if (failed(hr)) return hr;
    x.put(1, x.memory.read<Dword>(cell) & capability ? 0xffffffffu : 0u);
    return s_ok;
}
} // namespace
Va Positioned::CanSeekForward(Context& x) { return can_seek(x, seek_forwards); }
Va Positioned::CanSeekBackward(Context& x) { return can_seek(x, seek_backwards); }

namespace {
extern const Interface pass_thru_type;
struct PassThru : Object, Passing {
    Ptr pin;
    std::vector<const Interface*> interfaces() const override { return {&pass_thru_type, &passing_seeking_type, &position_type}; }
    Va passing_pin() override { return pin.get(); }
    Va Init(Context& x) {
        if (pin) return e_fail;
        // Not counted, as the pin belongs to the filter this is part of.
        pin = Ptr::add(x, x.arg(2));
        return s_ok;
    }
};
constexpr Method pass_thru_methods[] = {MEDIA_METHOD(PassThru, Init)};
constexpr Interface pass_thru_type{"ISeekingPassThru", guid(0x36b73883, 0xc2c8, 0x11cf, {0x8b, 0x46, 0x00, 0x80, 0x5f, 0x6c, 0xef, 0x60}), nullptr,
                                   pass_thru_methods};

constexpr Method position_methods[] = {
    {"get_Duration", bound<Positioned, &Positioned::Duration>}, {"put_CurrentPosition", bound<Positioned, &Positioned::SetCurrentPosition>},
    {"get_CurrentPosition", bound<Positioned, &Positioned::CurrentPosition>}, {"get_StopTime", bound<Positioned, &Positioned::StopTime>},
    {"put_StopTime", bound<Positioned, &Positioned::SetStopTime>}, {"get_PrerollTime", bound<Positioned, &Positioned::PrerollTime>},
    {"put_PrerollTime", bound<Positioned, &Positioned::SetPrerollTime>}, {"put_Rate", bound<Positioned, &Positioned::SetRate>},
    {"get_Rate", bound<Positioned, &Positioned::Rate>}, {"CanSeekForward", bound<Positioned, &Positioned::CanSeekForward>},
    {"CanSeekBackward", bound<Positioned, &Positioned::CanSeekBackward>}};

} // namespace

constexpr Interface seeking_type{"SourceMediaSeeking", iid_seeking, nullptr, SeekingTable<Seeking>::methods};
constexpr Interface passing_seeking_type{"PassingMediaSeeking", iid_seeking, nullptr, SeekingTable<Passing>::methods};
constexpr Interface position_type{"IMediaPosition", iid_media_position, &dispatch_type, position_methods};

std::span<const Class> ds_seeking_classes() {
    static constexpr Class classes[] = {{class_seeking_pass_thru, [](Context& x) -> std::shared_ptr<Object> { return x.core.make<PassThru>(); }}};
    return classes;
}

} // namespace transmute::win64::media::ds
