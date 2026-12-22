#include "win64/media/mf.hpp"

#include <algorithm>

// Media buffers in memory, and samples made of them.
namespace transmute::win64::media::mf {

// ---- Buffers -----------------------------------------------------------

Va MemoryBuffer::Lock(Context& x) {
    if (!x.put(1, data)) return e_pointer;
    x.put(2, limit);
    x.put(3, used);
    return s_ok;
}
Va MemoryBuffer::Unlock(Context&) { return s_ok; }
Va MemoryBuffer::GetCurrentLength(Context& x) { return x.put(1, used) ? s_ok : e_pointer; }
Va MemoryBuffer::SetCurrentLength(Context& x) {
    if (x.u32(1) > limit) return e_invalid_arg;
    used = x.u32(1);
    return s_ok;
}
Va MemoryBuffer::GetMaxLength(Context& x) { return x.put(1, limit) ? s_ok : e_pointer; }

namespace {
constexpr Method buffer_methods[] = {MEDIA_METHOD(MemoryBuffer, Lock), MEDIA_METHOD(MemoryBuffer, Unlock), MEDIA_METHOD(MemoryBuffer, GetCurrentLength),
                                     MEDIA_METHOD(MemoryBuffer, SetCurrentLength), MEDIA_METHOD(MemoryBuffer, GetMaxLength)};
} // namespace
extern const Interface media_buffer_type{"IMFMediaBuffer", iid_media_buffer, nullptr, buffer_methods};

std::shared_ptr<MemoryBuffer> make_buffer(Context& x, Dword size, Dword alignment) {
    const auto buffer = x.core.make<MemoryBuffer>();
    const Va mask = std::max<Dword>(alignment, 15);
    buffer->memory.emplace(x, std::max<Va>(size, 1) + mask);
    buffer->data = (*buffer->memory + mask) & ~mask;
    buffer->limit = size;
    return buffer;
}

namespace {

constexpr Guid iid_dmo_buffer = guid(0x59eff8b9, 0x938c, 0x4a26, {0x82, 0xf2, 0x95, 0xcb, 0x84, 0xcd, 0xc8, 0x37});

// Slots of IMFMediaBuffer.
enum : unsigned { slot_lock = 3, slot_unlock, slot_length, slot_set_length, slot_limit };

// The IMediaBuffer of DirectX media objects over a buffer. It stays locked.
struct DmoBuffer : Object {
    Ptr sample, buffer;
    Va data{};
    Dword limit{}, used{};

    std::vector<const Interface*> interfaces() const override;
    Va query_other(Context& x, const Guid& id, Va out) override {
        if (sample && (id == iid_sample || id == iid_attributes)) return x.invoke(sample.get(), 0, x.arg(1), out);
        if (id != iid_2d_buffer && id != iid_2d_buffer2) return e_no_interface;
        return x.invoke(buffer.get(), 0, x.arg(1), out);
    }
    void closing(Context& x) override {
        if (data) x.invoke(buffer.get(), slot_unlock);
        buffer.reset();
        sample.reset();
    }
    Va SetLength(Context& x) {
        used = x.u32(1);
        return x.invoke(buffer.get(), slot_set_length, used);
    }
    Va GetMaxLength(Context& x) { return x.arg(1) ? x.invoke(buffer.get(), slot_limit, x.arg(1)) : Va{e_pointer}; }
    Va GetBufferAndLength(Context& x) {
        if (!x.arg(1) && !x.arg(2)) return e_pointer;
        Scratch cell(x, 8);
        if (!data) {
            if (const auto hr = Dword(x.invoke(buffer.get(), slot_lock, cell, 0, 0)); failed(hr)) return hr;
            data = x.memory.read<Va>(cell);
        }
        x.invoke(buffer.get(), slot_length, cell);
        x.put(1, data);
        x.put(2, x.memory.read<Dword>(cell));
        return s_ok;
    }
};
constexpr Method dmo_methods[] = {MEDIA_METHOD(DmoBuffer, SetLength), MEDIA_METHOD(DmoBuffer, GetMaxLength), MEDIA_METHOD(DmoBuffer, GetBufferAndLength)};
constexpr Interface dmo_type{"IMediaBuffer", iid_dmo_buffer, nullptr, dmo_methods};
std::vector<const Interface*> DmoBuffer::interfaces() const { return {&dmo_type}; }

} // namespace

Dword read_buffer(Context& x, Va buffer, std::vector<Byte>& out) {
    Scratch cells(x, 24);
    if (const auto hr = Dword(x.invoke(buffer, slot_lock, cells, cells + 8, cells + 16)); failed(hr)) return hr;
    const auto size = x.memory.read<Dword>(cells + 16);
    const auto at = out.size();
    out.resize(at + size);
    if (size) x.memory.read(x.memory.read<Va>(cells), out.data() + at, size);
    x.invoke(buffer, slot_unlock);
    return s_ok;
}
Dword write_buffer(Context& x, Va buffer, std::span<const Byte> data) {
    Scratch cells(x, 24);
    x.invoke(buffer, slot_limit, cells);
    if (x.memory.read<Dword>(cells) < data.size()) return e_buffer_small;
    if (const auto hr = Dword(x.invoke(buffer, slot_lock, cells, cells + 8, cells + 16)); failed(hr)) return hr;
    x.memory.write(x.memory.read<Va>(cells), data.data(), data.size());
    x.invoke(buffer, slot_unlock);
    return Dword(x.invoke(buffer, slot_set_length, data.size()));
}
Dword read_sample(Context& x, Va sample, std::vector<Byte>& out) {
    if (const auto ours = x.core.as<Sample>(sample)) {
        for (std::size_t i = 0; i < ours->buffers.size(); ++i)
            if (const auto hr = read_buffer(x, ours->buffers[i].get(), out)) return hr;
        return s_ok;
    }
    Scratch cell(x, 8);
    if (const auto hr = Dword(x.invoke(sample, 41, cell)); failed(hr)) return hr; // ConvertToContiguousBuffer
    const auto buffer = Ptr::take(x.memory.read<Va>(cell));
    return read_buffer(x, buffer.get(), out);
}

// ---- Samples -----------------------------------------------------------

namespace {
Dword buffer_length(Context& x, Va buffer) {
    Scratch cell(x, 8);
    x.invoke(buffer, slot_length, cell);
    return x.memory.read<Dword>(cell);
}
Dword total_length(Context& x, const Sample& s) {
    Dword sum = 0;
    for (std::size_t i = 0; i < s.buffers.size(); ++i) sum += buffer_length(x, s.buffers[i].get());
    return sum;
}
} // namespace

Va Sample::GetSampleFlags(Context& x) { return x.put(1, flags) ? s_ok : e_pointer; }
Va Sample::SetSampleFlags(Context& x) { return flags = x.u32(1), s_ok; }
Va Sample::GetSampleTime(Context& x) {
    if (!time) return e_no_timestamp;
    return x.put(1, *time) ? s_ok : e_pointer;
}
Va Sample::SetSampleTime(Context& x) { return time = Time(x.arg(1)), s_ok; }
Va Sample::GetSampleDuration(Context& x) {
    if (!duration) return e_no_duration;
    return x.put(1, *duration) ? s_ok : e_pointer;
}
Va Sample::SetSampleDuration(Context& x) { return duration = Time(x.arg(1)), s_ok; }
Va Sample::GetBufferCount(Context& x) { return x.put(1, Dword(buffers.size())) ? s_ok : e_invalid_arg; }
Va Sample::GetBufferByIndex(Context& x) {
    if (x.u32(1) >= buffers.size() || !x.arg(2)) return e_invalid_arg;
    x.put(2, Ptr::add(x, buffers[x.u32(1)].get()).detach());
    return s_ok;
}
Va Sample::ConvertToContiguousBuffer(Context& x) {
    if (buffers.empty()) return e_unexpected;
    if (buffers.size() > 1) {
        std::vector<Byte> bytes;
        if (const auto hr = read_sample(x, x.arg(0), bytes)) return hr;
        const auto joined = make_buffer(x, Dword(bytes.size()));
        x.memory.write(joined->data, bytes.data(), bytes.size());
        joined->used = joined->limit;
        buffers.clear();
        buffers.push_back(Ptr::take(joined->pointer(media_buffer_type)));
    }
    if (x.arg(1)) x.put(1, Ptr::add(x, buffers.front().get()).detach());
    return s_ok;
}
Va Sample::AddBuffer(Context& x) {
    if (!x.arg(1)) return e_invalid_arg;
    buffers.push_back(Ptr::add(x, x.arg(1)));
    return s_ok;
}
Va Sample::RemoveBufferByIndex(Context& x) {
    if (x.u32(1) >= buffers.size()) return e_invalid_arg;
    buffers.erase(buffers.begin() + std::ptrdiff_t(x.u32(1)));
    return s_ok;
}
Va Sample::RemoveAllBuffers(Context&) { return buffers.clear(), s_ok; }
Va Sample::GetTotalLength(Context& x) { return x.put(1, total_length(x, *this)) ? s_ok : e_pointer; }
Va Sample::CopyToBuffer(Context& x) {
    const auto target = x.arg(1);
    if (!target) return e_pointer;
    std::vector<Byte> bytes;
    if (const auto hr = read_sample(x, x.arg(0), bytes)) return hr;
    // Pictures keep their own layout. A shorter source fills their start.
    if (const auto picture = x.query(target, iid_2d_buffer2)) {
        Scratch cells(x, 24);
        x.invoke(picture.get(), 7, cells); // GetContiguousLength
        if (bytes.size() > x.memory.read<Dword>(cells)) return e_buffer_small;
        if (const auto hr = Dword(x.invoke(target, slot_lock, cells, cells + 8, cells + 16)); failed(hr)) return hr;
        x.memory.write(x.memory.read<Va>(cells), bytes.data(), bytes.size());
        x.invoke(target, slot_unlock);
        return x.invoke(target, slot_set_length, bytes.size());
    }
    x.invoke(target, slot_set_length, 0);
    return write_buffer(x, target, bytes);
}

namespace {
constexpr Method sample_methods[] = {
    MEDIA_METHOD(Sample, GetSampleFlags), MEDIA_METHOD(Sample, SetSampleFlags), MEDIA_METHOD(Sample, GetSampleTime), MEDIA_METHOD(Sample, SetSampleTime),
    MEDIA_METHOD(Sample, GetSampleDuration), MEDIA_METHOD(Sample, SetSampleDuration), MEDIA_METHOD(Sample, GetBufferCount),
    MEDIA_METHOD(Sample, GetBufferByIndex), MEDIA_METHOD(Sample, ConvertToContiguousBuffer), MEDIA_METHOD(Sample, AddBuffer),
    MEDIA_METHOD(Sample, RemoveBufferByIndex), MEDIA_METHOD(Sample, RemoveAllBuffers), MEDIA_METHOD(Sample, GetTotalLength), MEDIA_METHOD(Sample, CopyToBuffer)};
constexpr Method tracked_methods[] = {MEDIA_METHOD(TrackedSample, SetAllocator)};
} // namespace
extern const Interface tracked_type{"IMFTrackedSample", iid_tracked_sample, nullptr, tracked_methods};
extern const Interface sample_type{"IMFSample", iid_sample, &attributes_type, sample_methods};

std::vector<const Interface*> TrackedSample::interfaces() const { return {&sample_type, &tracked_type}; }
Va TrackedSample::SetAllocator(Context& x) {
    if (callback) return e_not_accepting;
    if (!x.arg(1)) return e_invalid_arg;
    callback = Ptr::add(x, x.arg(1));
    state = Ptr::add(x, x.arg(2));
    return s_ok;
}
bool TrackedSample::reclaimed(Context& x) {
    if (retired) std::exchange(retired, {})(x, *this);
    if (!callback) return false;
    const auto target = std::move(callback), kept = std::move(state);
    const auto result = make_result(x, pointer(sample_type), target.get(), kept.get());
    put_item(x, standard_queue, mf::pointer(*result));
    x.core.release(x, *result); // the queue has its own reference, and through it one on the sample
    x.core.release(x, *this);
    return true;
}

std::shared_ptr<Sample> make_sample(Context& x, std::span<const Byte> data, std::optional<Time> time, std::optional<Time> duration) {
    const auto sample = x.core.make<Sample>();
    const auto buffer = make_buffer(x, Dword(data.size()));
    x.memory.write(buffer->data, data.data(), data.size());
    buffer->used = buffer->limit;
    sample->buffers.push_back(Ptr::take(buffer->pointer(media_buffer_type)));
    sample->time = time;
    sample->duration = duration;
    return sample;
}

// ---- Exports -----------------------------------------------------------

namespace {

Va create_buffer(Context& x) {
    if (!x.arg(1)) return e_pointer;
    return x.give(x.arg(1), make_buffer(x, x.u32(0)), media_buffer_type);
}
Va create_aligned_buffer(Context& x) {
    if (!x.arg(2)) return e_pointer;
    return x.give(x.arg(2), make_buffer(x, x.u32(0), x.u32(1)), media_buffer_type);
}
Va create_buffer_for_type(Context& x) {
    if (!x.arg(0) || !x.arg(4)) return e_invalid_arg;
    Ptr buffer;
    if (const auto hr = make_buffer_for(x, read_items(x, x.arg(0)), Time(x.arg(1)), x.u32(2), x.u32(3), buffer)) return hr;
    x.put(4, buffer.detach());
    return s_ok;
}

// A part of another buffer that shares its memory.
struct Window : Object {
    Ptr parent;
    Dword offset{}, limit{}, used{};
    std::vector<const Interface*> interfaces() const override;
    Va Lock(Context& x) {
        if (!x.arg(1)) return e_pointer;
        Scratch cells(x, 24);
        if (const auto hr = Dword(x.invoke(parent.get(), slot_lock, cells, cells + 8, cells + 16)); failed(hr)) return hr;
        x.put(1, x.memory.read<Va>(cells) + offset);
        x.put(2, limit);
        x.put(3, used);
        return s_ok;
    }
    Va Unlock(Context& x) { return x.invoke(parent.get(), slot_unlock); }
    Va GetCurrentLength(Context& x) { return x.put(1, used) ? s_ok : e_pointer; }
    Va SetCurrentLength(Context& x) {
        if (x.u32(1) > limit) return e_invalid_arg;
        used = x.u32(1);
        return s_ok;
    }
    Va GetMaxLength(Context& x) { return x.put(1, limit) ? s_ok : e_pointer; }
};
constexpr Method window_methods[] = {MEDIA_METHOD(Window, Lock), MEDIA_METHOD(Window, Unlock), MEDIA_METHOD(Window, GetCurrentLength),
                                     MEDIA_METHOD(Window, SetCurrentLength), MEDIA_METHOD(Window, GetMaxLength)};
constexpr Interface window_type{"IMFMediaBuffer.Window", iid_media_buffer, nullptr, window_methods};
std::vector<const Interface*> Window::interfaces() const { return {&window_type}; }
Va create_wrapper(Context& x) {
    if (!x.arg(0) || !x.arg(3)) return e_pointer;
    Scratch cell(x, 8);
    x.invoke(x.arg(0), slot_limit, cell);
    const auto limit = x.memory.read<Dword>(cell);
    if (x.u32(1) > limit || x.u32(2) > limit - x.u32(1)) return e_invalid_arg;
    const auto w = x.core.make<Window>();
    w->parent = Ptr::add(x, x.arg(0));
    w->offset = x.u32(1);
    w->limit = limit - x.u32(1);
    w->used = x.u32(2);
    return x.give(x.arg(3), w, window_type);
}
Va create_dmo_buffer(Context& x) {
    if (!x.arg(3)) return e_invalid_arg;
    if (!x.arg(1)) return e_invalid_arg;
    const auto b = x.core.make<DmoBuffer>();
    b->sample = Ptr::add(x, x.arg(0));
    b->buffer = Ptr::add(x, x.arg(1));
    return x.give(x.arg(3), b, dmo_type);
}
Va create_sample(Context& x) {
    if (!x.arg(0)) return e_pointer;
    return x.give(x.arg(0), x.core.make<Sample>(), sample_type);
}
Va create_tracked_sample(Context& x) {
    if (!x.arg(0)) return e_pointer;
    return x.give(x.arg(0), x.core.make<TrackedSample>(), tracked_type);
}

constexpr Name plat = "mfplat.dll";
constexpr Export exports[] = {
    {plat, "MFCreateMemoryBuffer", create_buffer},
    {plat, "MFCreateAlignedMemoryBuffer", create_aligned_buffer},
    {plat, "MFCreateMediaBufferFromMediaType", create_buffer_for_type},
    {plat, "MFCreateMediaBufferWrapper", create_wrapper},
    {plat, "MFCreateLegacyMediaBufferOnMFMediaBuffer", create_dmo_buffer},
    {plat, "MFCreateSample", create_sample},
    {plat, "MFCreateTrackedSample", create_tracked_sample},
};

} // namespace
} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_buffer_exports() { return mf::exports; }
} // namespace transmute::win64::media
