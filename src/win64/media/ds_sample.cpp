#include "win64/media/ds.hpp"

#include <algorithm>
#include <cstring>

// The memory allocator and its media samples.
namespace transmute::win64::media::ds {
namespace {

enum : Dword { splice_point = 1, preroll = 2, discontinuity = 4, type_changed = 8, time_valid = 0x10, stop_valid = 0x100 };

struct Sample2 { // AM_SAMPLE2_PROPERTIES
    Dword size, type_flags, flags;
    Long actual;
    Time start, stop;
    Dword stream, reserved;
    Va format, data;
    Long capacity;
    Dword reserved2;
};
static_assert(sizeof(Sample2) == 64);

struct MediaSample;
struct MemoryAllocator;

// The buffers of one commitment. Samples keep them after a Decommit.
struct Buffers {
    Scratch memory;
    std::vector<std::shared_ptr<MediaSample>> free;
    Long outstanding{};
    MemoryAllocator* home{}; // while committed
};

struct MediaSample : Object {
    std::shared_ptr<Buffers> buffers;
    Va data{};
    Long capacity{}, actual{};
    Dword flags{}, type_flags{}, stream{};
    Time start{}, stop{};
    std::optional<std::pair<Time, Time>> media;
    std::optional<Format> format;
    std::optional<Scratch> format_view; // for GetProperties

    std::vector<const Interface*> interfaces() const override { return {&media_sample_type}; }
    bool reclaimed(Context& x) override;

    void set_flag(Dword bit, bool on) { flags = on ? flags | bit : flags & ~bit; }
    Va GetPointer(Context& x) { return x.put(1, data) ? s_ok : e_pointer; }
    Va GetSize(Context&) { return Va(capacity); }
    Va GetTime(Context& x) {
        if (!(flags & time_valid)) return e_no_sample_time;
        const bool stops = flags & stop_valid;
        if (!x.put(1, start)) return e_pointer;
        x.put(2, stops ? stop : start + 1);
        return stops ? s_ok : s_no_stop_time;
    }
    Va SetTime(Context& x) {
        flags &= ~(time_valid | stop_valid);
        if (!x.arg(1)) return s_ok;
        start = x.memory.read<Time>(x.arg(1));
        flags |= time_valid;
        if (!x.arg(2)) return s_ok;
        stop = x.memory.read<Time>(x.arg(2));
        flags |= stop_valid;
        return s_ok;
    }
    Va IsSyncPoint(Context&) { return flags & splice_point ? s_ok : s_false; }
    Va SetSyncPoint(Context& x) { return set_flag(splice_point, x.u32(1)), s_ok; }
    Va IsPreroll(Context&) { return flags & preroll ? s_ok : s_false; }
    Va SetPreroll(Context& x) { return set_flag(preroll, x.u32(1)), s_ok; }
    Va GetActualDataLength(Context&) { return Dword(actual); }
    Va SetActualDataLength(Context& x) {
        if (x.i32(1) > capacity) return e_overflow;
        actual = x.i32(1);
        return s_ok;
    }
    Va GetMediaType(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.put(1, format ? format->allocate(x) : Va{});
        return format ? s_ok : s_false;
    }
    Va SetMediaType(Context& x) {
        set_format(x, x.arg(1));
        return s_ok;
    }
    void set_format(Context& x, Va address) {
        format.reset();
        if (address) format = Format::read(x.memory, address);
        format_view.reset();
        set_flag(type_changed, address);
    }
    Va IsDiscontinuity(Context&) { return flags & discontinuity ? s_ok : s_false; }
    Va SetDiscontinuity(Context& x) { return set_flag(discontinuity, x.u32(1)), s_ok; }
    Va GetMediaTime(Context& x) {
        if (!media) return e_no_media_time;
        x.put(1, media->first);
        x.put(2, media->second);
        return s_ok;
    }
    Va SetMediaTime(Context& x) {
        media.reset();
        if (!x.arg(1)) return s_ok;
        if (!x.arg(2)) return e_pointer;
        media = {x.memory.read<Time>(x.arg(1)), x.memory.read<Time>(x.arg(2))};
        return s_ok;
    }

    Va GetProperties(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (format && !format_view) {
            // The type and its block in one piece that lives as long as the type does.
            format_view.emplace(x, Format::bytes + format->block.size());
            auto plain = *format;
            plain.block.clear();
            plain.write(x, *format_view);
            if (!format->block.empty()) {
                x.memory.write(*format_view + Format::bytes, format->block.data(), format->block.size());
                x.memory.write(*format_view + 72, Dword(format->block.size()));
                x.memory.write(*format_view + 80, *format_view + Format::bytes);
            }
        }
        Sample2 p{Dword(std::min<std::size_t>(x.u32(1), sizeof p)), type_flags, flags, actual, start, stop, stream, 0, format_view ? Va(*format_view) : 0, data, capacity, 0};
        x.memory.write(x.arg(2), &p, std::min<std::size_t>(x.u32(1), sizeof p));
        return s_ok;
    }
    Va SetProperties(Context& x) {
        const auto given = std::min<std::size_t>(x.u32(1), sizeof(Sample2));
        if (!x.arg(2)) return e_pointer;
        if (given < 4) return e_invalid_arg;
        Sample2 p{};
        x.memory.read(x.arg(2), &p, given);
        const auto has = [&](std::size_t end) { return given >= end; };
        // Where the buffer is cannot be changed.
        if ((has(56) && p.data && p.data != data) || (has(60) && p.capacity && p.capacity != capacity)) return e_invalid_arg;
        if (has(16) && p.actual > capacity) return e_overflow;
        if (has(8)) type_flags = p.type_flags;
        if (has(12)) flags = p.flags & ~type_changed;
        if (has(16)) actual = p.actual;
        if (has(24)) start = p.start;
        if (has(32)) stop = p.stop;
        if (has(36)) stream = p.stream;
        if (has(48)) {
            if (p.flags & type_changed) {
                if (!format_view || p.format != *format_view) set_format(x, p.format);
                else flags |= type_changed;
            } else {
                set_format(x, 0);
            }
        }
        return s_ok;
    }
    void recycle() {
        flags = type_flags = stream = 0;
        start = stop = 0;
        media.reset(), format.reset(), format_view.reset();
    }
};

struct MemoryAllocator : Object {
    Properties properties;
    std::shared_ptr<Buffers> buffers;
    Va ready{}; // set while GetBuffer need not wait
    Ptr callback;
    Chosen chosen;
    std::vector<const Interface*> interfaces() const override { return {&allocator_type}; }

    Va SetProperties(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        auto wanted = x.memory.read<Properties>(x.arg(1));
        if (wanted.align <= 0 || wanted.align & (wanted.align - 1)) return e_bad_align;
        if (wanted.size < 0 || wanted.count < 0 || wanted.prefix < 0) return e_invalid_arg;
        if (buffers && buffers->home) return e_committed;
        if (buffers && buffers->outstanding) return e_outstanding;
        const auto whole = (std::int64_t(wanted.size) + wanted.prefix + wanted.align - 1) & -std::int64_t(wanted.align);
        if (whole > 0x7fffffff) return e_out_of_memory;
        wanted.size = Long(whole - wanted.prefix);
        if (chosen) if (const auto hr = chosen(x, wanted); failed(hr)) return hr;
        properties = wanted;
        x.put(2, properties);
        return s_ok;
    }
    Va GetProperties(Context& x) { return x.put(1, properties) ? s_ok : e_pointer; }

    Va Commit(Context& x) {
        if (buffers && buffers->home) return s_ok;
        if (properties.size <= 0) return e_size_not_set;
        const auto stride = std::size_t(properties.size) + properties.prefix;
        if (stride * properties.count > 0x40000000) return e_out_of_memory;
        auto made = std::make_shared<Buffers>(Scratch(x, stride * properties.count + properties.align));
        const auto base = (Va(made->memory) + properties.align - 1) & -Va(properties.align);
        for (Long i = properties.count; i--;) {
            auto s = x.core.make<MediaSample>();
            s->buffers = made;
            s->data = base + i * stride + properties.prefix;
            s->capacity = s->actual = properties.size;
            made->free.push_back(std::move(s));
        }
        made->home = this;
        buffers = std::move(made);
        update(x);
        return s_ok;
    }
    Va Decommit(Context& x) {
        if (!buffers || !buffers->home) return s_ok;
        buffers->home = nullptr;
        buffers->outstanding += Long(buffers->free.size()); // reclaimed() takes them off again
        for (const auto& s : std::exchange(buffers->free, {})) x.core.release(x, *s);
        update(x);
        return s_ok;
    }

    Va GetBuffer(Context& x) {
        const auto out = x.arg(1);
        if (!out) return e_pointer;
        x.memory.write(out, Va{});
        for (;;) {
            if (!buffers || !buffers->home) return e_not_committed;
            if (!buffers->free.empty()) break;
            if (x.u32(4) & 4) return e_timeout; // AM_GBF_NOWAIT
            if (!ready) {
                const auto event = x.make_event(true);
                if (ready) x.close(event);
                else ready = event;
                continue;
            }
            x.reset_event(ready);
            if (buffers && buffers->home && buffers->free.empty()) x.wait(ready, infinite);
        }
        const auto sample = buffers->free.back();
        buffers->free.pop_back();
        ++buffers->outstanding;
        x.memory.write(out, sample->pointer(media_sample_type)); // with the reference it has had since it was made
        return s_ok;
    }
    Va ReleaseBuffer(Context&) { return s_ok; }
    Va SetNotify(Context& x) { return callback = Ptr::add(x, x.arg(1)), s_ok; }
    Va GetFreeCount(Context& x) {
        return x.put(1, buffers && buffers->home ? Dword(buffers->free.size()) : 0) ? s_ok : e_pointer;
    }

    void update(Context& x) { if (ready) x.set_event(ready); }
    void closing(Context& x) override {
        Decommit(x);
        x.close(std::exchange(ready, 0));
    }
};

bool MediaSample::reclaimed(Context& x) {
    --buffers->outstanding;
    recycle();
    if (!buffers->home) return false;
    auto& home = *buffers->home;
    buffers->free.push_back(std::static_pointer_cast<MediaSample>(shared_from_this()));
    const auto keep = home.shared_from_this();
    home.update(x);
    if (home.callback) {
        const auto to = Ptr::add(x, home.callback.get());
        x.invoke(to.get(), 3);
    }
    return true;
}

constexpr Method sample_methods[] = {
    MEDIA_METHOD(MediaSample, GetPointer), MEDIA_METHOD(MediaSample, GetSize), MEDIA_METHOD(MediaSample, GetTime), MEDIA_METHOD(MediaSample, SetTime),
    MEDIA_METHOD(MediaSample, IsSyncPoint), MEDIA_METHOD(MediaSample, SetSyncPoint), MEDIA_METHOD(MediaSample, IsPreroll),
    MEDIA_METHOD(MediaSample, SetPreroll), MEDIA_METHOD(MediaSample, GetActualDataLength), MEDIA_METHOD(MediaSample, SetActualDataLength),
    MEDIA_METHOD(MediaSample, GetMediaType), MEDIA_METHOD(MediaSample, SetMediaType), MEDIA_METHOD(MediaSample, IsDiscontinuity),
    MEDIA_METHOD(MediaSample, SetDiscontinuity), MEDIA_METHOD(MediaSample, GetMediaTime), MEDIA_METHOD(MediaSample, SetMediaTime)};
constexpr Interface sample1_type{"IMediaSample", iid_media_sample, nullptr, sample_methods};
constexpr Method sample2_methods[] = {MEDIA_METHOD(MediaSample, GetProperties), MEDIA_METHOD(MediaSample, SetProperties)};
constexpr Method allocator_methods[] = {
    MEDIA_METHOD(MemoryAllocator, SetProperties), MEDIA_METHOD(MemoryAllocator, GetProperties), MEDIA_METHOD(MemoryAllocator, Commit),
    MEDIA_METHOD(MemoryAllocator, Decommit), MEDIA_METHOD(MemoryAllocator, GetBuffer), MEDIA_METHOD(MemoryAllocator, ReleaseBuffer)};
constexpr Interface allocator1_type{"IMemAllocator", iid_allocator, nullptr, allocator_methods};
constexpr Method allocator2_methods[] = {MEDIA_METHOD(MemoryAllocator, SetNotify), MEDIA_METHOD(MemoryAllocator, GetFreeCount)};

} // namespace

constexpr Interface media_sample_type{"IMediaSample2", iid_media_sample2, &sample1_type, sample2_methods};
constexpr Interface allocator_type{"IMemAllocatorCallbackTemp", guid(0x379a0cf0, 0xc1de, 0x11d2, {0xab, 0xf5, 0x00, 0xa0, 0xc9, 0x05, 0xf3, 0x75}),
                                   &allocator1_type, allocator2_methods};

std::shared_ptr<Object> make_allocator(Context& x, Chosen chosen) {
    auto a = x.core.make<MemoryAllocator>();
    a->chosen = std::move(chosen);
    return a;
}

Ptr make_sample(Context& x, std::span<const Byte> data) {
    const auto s = x.core.make<MediaSample>();
    s->buffers = std::make_shared<Buffers>(Scratch(x, std::max<std::size_t>(data.size(), 1)));
    s->buffers->outstanding = 1;
    s->data = s->buffers->memory;
    s->capacity = s->actual = Long(data.size());
    x.memory.write(s->data, data.data(), data.size());
    return Ptr::take(s->pointer(media_sample_type));
}

SampleInfo read_sample(Context& x, Va sample) {
    SampleInfo i;
    if (const auto ours = x.core.as<MediaSample>(sample)) {
        const auto& s = *ours;
        i.data = s.data, i.size = Dword(std::max(s.actual, Long{}));
        if (s.flags & time_valid) i.start = s.start;
        if (s.flags & stop_valid) i.stop = s.stop;
        if (s.media) i.media_start = s.media->first, i.media_stop = s.media->second;
        i.sync = s.flags & splice_point, i.preroll = s.flags & preroll, i.gap = s.flags & discontinuity;
        i.format = s.format;
        return i;
    }
    Scratch cell(x, sizeof(Sample2));
    if (const auto all = x.query(sample, iid_media_sample2)) {
        x.memory.write(cell, Sample2{});
        if (!failed(Dword(x.invoke(all.get(), 19, sizeof(Sample2), cell)))) {
            const auto s = x.memory.read<Sample2>(cell);
            i.data = s.data, i.size = Dword(std::max(s.actual, Long{}));
            if (s.flags & time_valid) i.start = s.start;
            if (s.flags & stop_valid) i.stop = s.stop;
            i.sync = s.flags & splice_point, i.preroll = s.flags & preroll, i.gap = s.flags & discontinuity;
            if (s.flags & type_changed && s.format) i.format = Format::read(x.memory, s.format);
            if (!failed(Dword(x.invoke(sample, 17, cell, cell + 8)))) i.media_start = x.memory.read<Time>(cell), i.media_stop = x.memory.read<Time>(cell + 8);
            return i;
        }
    }
    x.invoke(sample, 3, cell);
    i.data = x.memory.read<Va>(cell);
    i.size = Dword(std::clamp(Long(x.invoke(sample, 11)), Long{}, std::max(Long(x.invoke(sample, 4)), Long{})));
    if (const auto hr = Dword(x.invoke(sample, 5, cell, cell + 8)); !failed(hr)) {
        i.start = x.memory.read<Time>(cell);
        if (hr != s_no_stop_time) i.stop = x.memory.read<Time>(cell + 8);
    }
    if (!failed(Dword(x.invoke(sample, 17, cell, cell + 8)))) i.media_start = x.memory.read<Time>(cell), i.media_stop = x.memory.read<Time>(cell + 8);
    i.sync = Dword(x.invoke(sample, 7)) == s_ok;
    i.preroll = Dword(x.invoke(sample, 9)) == s_ok;
    i.gap = Dword(x.invoke(sample, 15)) == s_ok;
    x.memory.write(cell, Va{});
    if (Dword(x.invoke(sample, 13, cell)) == s_ok) {
        if (const auto p = x.memory.read<Va>(cell)) {
            i.format = Format::read(x.memory, p);
            free_format(x, p, true);
        }
    }
    return i;
}

void describe_sample(Context& x, Va sample, const SampleInfo& i) {
    Scratch cell(x, 16);
    const auto pair = [&](unsigned slot, const std::optional<Time>& a, const std::optional<Time>& b) {
        if (a) x.memory.write(cell, *a);
        if (b) x.memory.write(cell + 8, *b);
        x.invoke(sample, slot, a ? Va(cell) : 0, a && b ? cell + 8 : 0);
    };
    // Only what differs from a sample fresh from its allocator.
    if (i.start) pair(6, i.start, i.stop);
    if (i.media_start) pair(18, i.media_start, i.media_stop);
    if (i.sync) x.invoke(sample, 8, 1);
    if (i.preroll) x.invoke(sample, 10, 1);
    if (i.gap) x.invoke(sample, 16, 1);
    if (!i.format) return;
    Scratch type(x, Format::bytes);
    i.format->write(x, type);
    x.invoke(sample, 14, type);
    free_format(x, type, false);
}

std::span<const Class> ds_sample_classes() {
    static constexpr Class classes[] = {{class_memory_allocator, [](Context& x) { return make_allocator(x); }}};
    return classes;
}

} // namespace transmute::win64::media::ds
