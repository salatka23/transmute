#include "win64/media/am.hpp"
#include "win64/media/registry.hpp"

#include <algorithm>

// What the streams of sound and pictures have in common: IAMMediaStream, a
// pin, and the samples of a program that wait for data.
namespace transmute::win64::media::am {
namespace {

std::u16string pin_name(const Stream& s) { return (s.type == type_write ? u"O" : u"I") + guid_text(s.purpose); }

extern const Interface enum_type;
struct EnumOneType : Object {
    Format format;
    bool given{};
    std::vector<const Interface*> interfaces() const override { return {&enum_type}; }

    Va Next(Context& x) {
        if (!x.arg(2) || !x.arg(3)) return e_pointer;
        const auto count = x.u32(1);
        const Dword n = count && !given;
        if (n) x.put(2, format.allocate(x)), given = true;
        x.put(3, n);
        return n == count ? s_ok : s_false;
    }
    Va Skip(Context& x) { return given |= x.u32(1) != 0, s_ok; }
    Va Reset(Context&) { return given = false, s_ok; }
    Va Clone(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto copy = x.core.make<EnumOneType>();
        copy->format = format, copy->given = given;
        return x.give(x.arg(1), copy, enum_type);
    }
};
constexpr Method enum_methods[] = {MEDIA_METHOD(EnumOneType, Next), MEDIA_METHOD(EnumOneType, Skip), MEDIA_METHOD(EnumOneType, Reset),
                                   MEDIA_METHOD(EnumOneType, Clone)};
constexpr Interface enum_type{"StreamEnumMediaTypes", guid(0x89c31040, 0x846b, 0x11ce, {0x97, 0xd3, 0x00, 0xaa, 0x00, 0x55, 0x59, 0x5a}), nullptr, enum_methods};

} // namespace

// ---- IAMMediaStream ----------------------------------------------------

Va Stream::GetMultiMediaStream(Context& x) {
    if (!x.arg(1)) return e_pointer;
    const auto of = x.core.find(parent) ? parent : 0;
    x.put(1, of);
    if (of) x.add_ref(of);
    return s_ok;
}
Va Stream::GetInformation(Context& x) {
    x.put(1, purpose);
    x.put(2, type);
    return s_ok;
}
Va Stream::Initialize(Context& x) {
    if (!x.arg(3)) return e_pointer;
    purpose = x.id(3);
    type = x.u32(4);
    return s_ok;
}
Va Stream::SetState(Context& x) {
    const auto to = State(x.u32(1));
    if (state == State::stopped && (to == State::paused || to == State::running)) ended = false;
    state = to;
    if (state == State::stopped) drop_data(x);
    serve(x);
    return s_ok;
}
Va Stream::JoinAMMultiMediaStream(Context& x) { return parent = x.arg(1), s_ok; }
Va Stream::JoinFilter(Context& x) { return filter = x.arg(1), s_ok; }
Va Stream::JoinFilterGraph(Context& x) { return graph = x.arg(1), s_ok; }

void Stream::closing(Context& x) {
    drop_data(x);
    disconnect(x);
}

// ---- IPin --------------------------------------------------------------

Va Stream::ReceiveConnection(Context& x) {
    if (!x.arg(1) || !x.arg(2)) return e_pointer;
    if (peer) return e_already_connected;
    if (!is_output(x, x.arg(1))) return e_direction;
    auto f = Format::read(x.memory, x.arg(2));
    if (const auto hr = accept(x, f)) return hr;
    peer = Ptr::add(x, x.arg(1));
    format = std::move(f);
    ended = false;
    joined(x);
    return s_ok;
}
void Stream::disconnect(Context& x) {
    peer.reset();
    if (const auto old = std::move(allocator)) x.invoke(old.get(), 6);
    parted(x);
}
Va Stream::Disconnect(Context& x) {
    if (!peer) return s_false;
    disconnect(x);
    return s_ok;
}
Va Stream::ConnectedTo(Context& x) {
    if (!x.put(1, peer.get())) return e_pointer;
    if (!peer) return e_not_connected;
    x.add_ref(peer.get());
    return s_ok;
}
Va Stream::ConnectionMediaType(Context& x) {
    if (!x.arg(1)) return e_pointer;
    if (!peer) return e_not_connected;
    format.write(x, x.arg(1));
    return s_ok;
}
Va Stream::QueryPinInfo(Context& x) {
    const auto out = x.arg(1);
    if (!out) return e_pointer;
    const auto of = own_filter(x) ? filter : 0;
    x.memory.write(out, of);
    x.memory.write(out + 8, Dword{}); // an input
    put_text(x.memory, out + 12, 128, pin_name(*this), true);
    if (of) x.add_ref(of);
    return s_ok;
}
Va Stream::QueryDirection(Context& x) { return x.put(1, Dword{}) ? s_ok : e_pointer; }
Va Stream::QueryId(Context& x) {
    if (!x.arg(1)) return e_pointer;
    x.put(1, x.task_string(pin_name(*this)));
    return s_ok;
}
Va Stream::EnumMediaTypes(Context& x) {
    if (!x.arg(1)) return e_pointer;
    const auto list = x.core.make<EnumOneType>();
    list->format = proposed();
    return x.give(x.arg(1), list, enum_type);
}
Va Stream::EndOfStream(Context& x) {
    if (flushing || ended) return e_fail;
    ended = true;
    serve(x);
    if (const auto f = own_filter(x)) f->end_of_stream(x);
    return s_ok;
}
Va Stream::BeginFlush(Context& x) {
    const bool before = std::exchange(ended, false);
    flushing = true;
    drop_data(x);
    if (const auto f = own_filter(x)) f->flush(x, before);
    serve(x);
    return s_ok;
}
Va Stream::EndFlush(Context&) { return flushing = false, s_ok; }
Va Stream::NewSegment(Context& x) {
    segment = {Time(x.arg(1)), Time(x.arg(2)), x.call.fp<double>(3)};
    return s_ok;
}

// ---- IMemInputPin ------------------------------------------------------

Va Stream::GetAllocator(Context& x) {
    if (!x.arg(1)) return e_pointer;
    x.put(1, make_allocator(x)->pointer(allocator_type));
    return s_ok;
}
Va Stream::NotifyAllocator(Context& x) {
    if (!x.arg(1)) return e_pointer;
    allocator = Ptr::add(x, x.arg(1));
    return s_ok;
}
Va Stream::ReceiveMultiple(Context& x) {
    if (!x.arg(1)) return e_pointer;
    const auto to = pointer(stream_input_type);
    Va hr = s_ok;
    Long n = 0;
    for (const auto count = x.i32(2); n < count; ++n)
        if ((hr = Dword(x.invoke(to, 6, x.memory.read<Va>(x.arg(1) + 8 * n)))) != s_ok) break;
    x.put(3, n);
    return hr;
}
Va Stream::ReceiveCanBlock(Context&) { return blocks() ? s_ok : s_false; }

// ---- Samples -----------------------------------------------------------

void Sample::closing(Context& x) {
    stream->leave(*this);
    x.close(std::exchange(done_, 0));
    x.close(std::exchange(thread_, 0));
}

void Sample::settle_status(Context& x, Dword result) {
    status = result;
    if (done_) x.set_event(done_);
    if (event_) x.set_event(event_);
    if (routine_) x.kernel("QueueUserAPC", std::exchange(routine_, 0), thread_, routine_data_);
}

void Sample::complete(Context& x, Dword result) {
    updated = result == s_ok;
    if (continuous && updated) { // it stays pending for the next piece
        stream->waiting.push_back(std::static_pointer_cast<Sample>(shared_from_this()));
        if (event_) x.set_event(event_);
        return;
    }
    settle_status(x, result);
}

Va Sample::GetMediaStream(Context& x) {
    if (!x.put(1, held.get())) return e_pointer;
    x.add_ref(held.get());
    return s_ok;
}

Va Sample::GetSampleTimes(Context& x) {
    x.put(1, start);
    x.put(2, stop);
    if (!x.arg(3)) return s_ok;
    if (const auto f = stream->own_filter(x)) f->now(x, x.arg(3));
    else x.put(3, Time{});
    return s_ok;
}

Va Sample::Update(Context& x) {
    const auto flags = x.u32(1);
    const auto event = x.arg(2), routine = x.arg(3);
    const auto keep = shared_from_this();
    if (!done_) {
        const auto made = x.make_event(true, true);
        if (done_) x.close(made);
        else done_ = made;
    }
    Va thread{};
    if (routine) {
        constexpr Dword thread_set_context = 0x10;
        thread = x.kernel("OpenThread", thread_set_context, 0, Dword(x.kernel("GetCurrentThreadId")));
    }
    const auto refused = [&]() -> Dword {
        if (const auto hr = prepare(x)) return hr;
        if (event && routine) return e_invalid_arg;
        if (stream->state != State::running) return e_not_streaming;
        if (!stream->peer || (stream->ended && !stream->has_data())) return ms_end_of_stream;
        return status == ms_pending ? e_busy : s_ok;
    }();
    if (refused) {
        if (refused == ms_end_of_stream && status != ms_pending) status = refused;
        x.close(thread);
        return refused;
    }
    status = ms_pending;
    updated = touched = false;
    // Whoever waits for one piece gets no more.
    const bool returns = flags & update_async || event || routine;
    continuous = returns && flags & update_continuous;
    event_ = event, routine_ = routine, routine_data_ = x.arg(4);
    const auto last = std::exchange(thread_, thread);
    x.reset_event(done_);
    x.close(last);
    stream->waiting.push_back(std::static_pointer_cast<Sample>(shared_from_this()));
    stream->serve(x);
    if (returns) return ms_pending;
    while (status == ms_pending) x.wait(done_, infinite);
    return status;
}

Va Sample::CompletionStatus(Context& x) {
    const auto flags = x.u32(1);
    const auto keep = shared_from_this();
    if (status != ms_pending) return status;
    if (flags & (status_no_update_ok | status_abort)) {
        // One that is being filled just now completes by itself.
        const auto before = stream->waiting.size();
        stream->leave(*this);
        if (stream->waiting.size() != before) settle_status(x, updated || touched ? s_ok : ms_no_update);
    } else if (flags & status_wait) {
        continuous = false;
        x.wait(done_, x.u32(2));
    }
    return status;
}

// ---- Interfaces --------------------------------------------------------

namespace {
constexpr Method stream_methods[] = {
    MEDIA_METHOD(Stream, GetMultiMediaStream), MEDIA_METHOD(Stream, GetInformation), MEDIA_MISSING(SetSameFormat), MEDIA_METHOD(Stream, AllocateSample),
    MEDIA_MISSING(CreateSharedSample), MEDIA_MISSING(SendEndOfStream)};
constexpr Method am_stream_methods[] = {MEDIA_METHOD(Stream, Initialize), MEDIA_METHOD(Stream, SetState), MEDIA_METHOD(Stream, JoinAMMultiMediaStream),
                                        MEDIA_METHOD(Stream, JoinFilter), MEDIA_METHOD(Stream, JoinFilterGraph)};
constexpr Method pin_methods[] = {
    MEDIA_METHOD(Stream, Connect), MEDIA_METHOD(Stream, ReceiveConnection), MEDIA_METHOD(Stream, Disconnect), MEDIA_METHOD(Stream, ConnectedTo),
    MEDIA_METHOD(Stream, ConnectionMediaType), MEDIA_METHOD(Stream, QueryPinInfo), MEDIA_METHOD(Stream, QueryDirection), MEDIA_METHOD(Stream, QueryId),
    MEDIA_METHOD(Stream, QueryAccept), MEDIA_METHOD(Stream, EnumMediaTypes), MEDIA_MISSING(QueryInternalConnections), MEDIA_METHOD(Stream, EndOfStream),
    MEDIA_METHOD(Stream, BeginFlush), MEDIA_METHOD(Stream, EndFlush), MEDIA_METHOD(Stream, NewSegment)};
constexpr Method input_methods[] = {
    MEDIA_METHOD(Stream, GetAllocator), MEDIA_METHOD(Stream, NotifyAllocator), MEDIA_MISSING(GetAllocatorRequirements), MEDIA_METHOD(Stream, Receive),
    MEDIA_METHOD(Stream, ReceiveMultiple), MEDIA_METHOD(Stream, ReceiveCanBlock)};
constexpr Method sample_methods[] = {MEDIA_METHOD(Sample, GetMediaStream), MEDIA_METHOD(Sample, GetSampleTimes), MEDIA_MISSING(SetSampleTimes),
                                     MEDIA_METHOD(Sample, Update), MEDIA_METHOD(Sample, CompletionStatus)};
} // namespace
constexpr Interface stream_base_type{"IMediaStream", iid_stream_base, nullptr, stream_methods};
constexpr Interface media_stream_type{"IAMMediaStream", iid_am_stream, &stream_base_type, am_stream_methods};
constexpr Interface stream_pin_type{"StreamPin", iid_pin, nullptr, pin_methods};
constexpr Interface stream_input_type{"StreamInputPin", iid_input_pin, nullptr, input_methods};
constexpr Interface stream_sample_type{"IStreamSample", iid_stream_sample, nullptr, sample_methods};

} // namespace transmute::win64::media::am
