#include "win64/media/mf.hpp"

#include <algorithm>

// Media buffers that hold a picture with a pitch: in memory, on a Direct3D 9
// surface or in a Direct3D 11 texture; and the allocator of video samples.
namespace transmute::win64::media::mf {
namespace {

constexpr Dword was_locked = hresult(717), was_unlocked = hresult(715), already_exists = hresult(5010);
constexpr Guid buffer_service = guid(0xa562248c, 0x9ac6, 0x4ffc, {0x9f, 0xba, 0x3a, 0xf8, 0xf8, 0xad, 0x1a, 0x4d});
constexpr Guid iid_surface9 = guid(0x0cfbaf3a, 0x9ff6, 0x429a, {0x99, 0xb3, 0xa2, 0x79, 0x6a, 0xf8, 0xb8, 0x9b});
constexpr Guid iid_texture11 = guid(0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c});

struct Picture : Object {
    enum : Dword { read = 1, write = 2, both = 3 };
    Guid subtype{};
    PictureLayout layout{};
    Dword width{}, height{}, used{};
    bool bottom_up{};

    struct Mapping { Va start{}; Dword pitch{}; };
    // Makes the pixels accessible. They stay so until unmap().
    virtual Dword map(Context&, Dword flags, Mapping& out) = 0;
    virtual Dword remap(Context&, Dword) { return s_ok; } // with more rights
    virtual void unmap(Context&) = 0;

    // Bytes of a row of the first plane that carry pixels, and in all.
    Dword stride() const { return *picture_stride(subtype, width); }
    Dword contiguous() const {
        const auto s = stride();
        switch (layout.kind) {
        case PictureLayout::semi: return s * height * 3 / 2;
        case PictureLayout::half: return s * height + s / 2 * height;
        case PictureLayout::twice: return 2 * s * height;
        default: return s * height;
        }
    }
    Dword mapped_size(Dword pitch) const {
        const auto first = pitch * height;
        return layout.kind == PictureLayout::semi || layout.kind == PictureLayout::half ? first * 3 / 2 : layout.kind == PictureLayout::twice ? 2 * first : first;
    }

    // Moves the picture between its place and rows without gaps.
    void copy(Context& x, const Mapping& at, Va linear, bool out) const {
        std::vector<Byte> row;
        Va place = at.start;
        const auto rows = [&](Dword count, Dword bytes, Dword pitch) {
            row.resize(bytes);
            for (Dword i = 0; i < count && bytes; ++i, place += pitch, linear += bytes) {
                x.memory.read(out ? place : linear, row.data(), bytes);
                x.memory.write(out ? linear : place, row.data(), bytes);
            }
        };
        const auto s = stride();
        rows(height, s, at.pitch);
        place = at.start + Va(at.pitch) * height;
        switch (layout.kind) {
        case PictureLayout::semi: rows(height / 2, s, at.pitch); break;
        case PictureLayout::half: rows(height, s / 2, at.pitch / 2); break;
        case PictureLayout::twice: rows(height, s, at.pitch); break;
        default: break;
        }
    }

    // One user at a time sees rows without gaps, or the pixels in place.
    Dword begin(Context& x, Dword flags) {
        if (linear_) return e_mf_unexpected;
        if (places_) {
            if (flags_ == write && flags != write) return was_locked;
            if (const auto hr = remap(x, flags)) return hr;
        } else {
            if (const auto hr = map(x, flags, mapping_)) return hr;
            flags_ = flags;
        }
        ++places_;
        return s_ok;
    }
    Va first_row() const { return bottom_up ? mapping_.start + Va(mapping_.pitch) * (height - 1) : mapping_.start; }
    Long signed_pitch() const { return bottom_up ? -Long(mapping_.pitch) : Long(mapping_.pitch); }

    Va Lock(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (places_) return e_invalid_request;
        if (!linear_) {
            if (const auto hr = map(x, both, mapping_)) return hr;
            rows_.emplace(x, contiguous() + 64);
            copy(x, mapping_, *rows_, true);
            unmap(x); // others may use the picture meanwhile
        }
        ++linear_;
        x.put(1, Va(*rows_));
        x.put(2, contiguous());
        x.put(3, contiguous());
        return s_ok;
    }
    Va Unlock(Context& x) {
        if (!linear_) return was_unlocked;
        if (--linear_) return s_ok;
        const auto hr = map(x, both, mapping_);
        if (!failed(hr)) {
            copy(x, mapping_, *rows_, false);
            unmap(x);
        }
        rows_.reset();
        return hr;
    }
    Va GetCurrentLength(Context& x) { return x.put(1, used) ? s_ok : e_pointer; }
    Va SetCurrentLength(Context& x) { return used = x.u32(1), s_ok; }
    virtual Dword most() const { return contiguous(); }
    Va GetMaxLength(Context& x) { return x.put(1, most()) ? s_ok : e_pointer; }

    Va Lock2D(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        if (const auto hr = begin(x, both)) return hr;
        x.put(1, first_row());
        x.put(2, signed_pitch());
        return s_ok;
    }
    Va Unlock2D(Context& x) {
        if (!places_) return was_unlocked;
        if (!--places_) unmap(x);
        return s_ok;
    }
    Va GetScanline0AndPitch(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        if (!places_) return was_unlocked;
        x.put(1, first_row());
        x.put(2, signed_pitch());
        return s_ok;
    }
    Va IsContiguousFormat(Context& x) { return x.put(1, Dword(0)) ? s_ok : e_pointer; }
    Va GetContiguousLength(Context& x) { return x.put(1, contiguous()) ? s_ok : e_pointer; }
    Va transfer(Context& x, bool out) {
        if (!x.arg(1)) return e_pointer;
        if (x.u32(2) < contiguous()) return e_invalid_arg;
        if (const auto hr = begin(x, out ? read : both)) return hr;
        copy(x, mapping_, x.arg(1), out);
        return Unlock2D(x);
    }
    Va ContiguousCopyTo(Context& x) { return transfer(x, true); }
    Va ContiguousCopyFrom(Context& x) { return transfer(x, false); }
    Va Lock2DSize(Context& x) {
        if (!x.arg(2) || !x.arg(3) || !x.arg(4) || !x.arg(5)) return e_pointer;
        if (const auto hr = begin(x, x.u32(1) & both ? x.u32(1) & both : both)) return hr;
        x.put(2, first_row());
        x.put(3, signed_pitch());
        x.put(4, mapping_.start);
        x.put(5, mapped_size(mapping_.pitch));
        return s_ok;
    }
    Va Copy2DTo(Context& x) {
        if (!x.arg(1)) return e_pointer;
        Scratch bytes(x, contiguous() + 64);
        if (const auto hr = begin(x, read)) return hr;
        copy(x, mapping_, bytes, true);
        Unlock2D(x);
        return x.invoke(x.arg(1), 9, bytes, contiguous()); // ContiguousCopyFrom
    }
    virtual Va GetService(Context&) { return e_not_impl; }

private:
    Mapping mapping_;
    std::optional<Scratch> rows_;
    Dword linear_{}, places_{}, flags_{};
};

constexpr Method picture_methods[] = {MEDIA_METHOD(Picture, Lock), MEDIA_METHOD(Picture, Unlock), MEDIA_METHOD(Picture, GetCurrentLength),
                                      MEDIA_METHOD(Picture, SetCurrentLength), MEDIA_METHOD(Picture, GetMaxLength)};
constexpr Interface picture_type{"IMFMediaBuffer.Picture", iid_media_buffer, nullptr, picture_methods};
constexpr Method plane_methods[] = {MEDIA_METHOD(Picture, Lock2D), MEDIA_METHOD(Picture, Unlock2D), MEDIA_METHOD(Picture, GetScanline0AndPitch),
                                    MEDIA_METHOD(Picture, IsContiguousFormat), MEDIA_METHOD(Picture, GetContiguousLength),
                                    MEDIA_METHOD(Picture, ContiguousCopyTo), MEDIA_METHOD(Picture, ContiguousCopyFrom)};
constexpr Interface plane_type{"IMF2DBuffer", iid_2d_buffer, nullptr, plane_methods};
constexpr Method plane2_methods[] = {MEDIA_METHOD(Picture, Lock2DSize), MEDIA_METHOD(Picture, Copy2DTo)};
constexpr Interface plane2_type{"IMF2DBuffer2", iid_2d_buffer2, &plane_type, plane2_methods};
constexpr Method service_methods[] = {MEDIA_METHOD(Picture, GetService)};
constexpr Interface service_type{"IMFGetService.Picture", iid_get_service, nullptr, service_methods};

// ---- In memory ---------------------------------------------------------

struct MemoryPicture : Picture {
    std::optional<Scratch> memory;
    Dword pitch{};
    std::vector<const Interface*> interfaces() const override { return {&picture_type, &plane2_type, &service_type}; }
    Dword map(Context&, Dword, Mapping& out) override {
        out = {(*memory + 63) & ~Va(63), pitch};
        return s_ok;
    }
    void unmap(Context&) override {}
    Dword most() const override { return mapped_size(pitch); }
};

// ---- On a Direct3D 9 surface -------------------------------------------

struct SurfacePicture : Picture {
    Ptr surface;
    std::vector<const Interface*> interfaces() const override { return {&picture_type, &plane2_type, &service_type}; }
    void closing(Context&) override { surface.reset(); }
    Dword map(Context& x, Dword, Mapping& out) override {
        Scratch rect(x, 16); // D3DLOCKED_RECT
        if (const auto hr = Dword(x.invoke(surface.get(), 13, rect, 0, 0)); failed(hr)) return hr;
        out = {x.memory.read<Va>(rect + 8), x.memory.read<Dword>(rect)};
        return s_ok;
    }
    void unmap(Context& x) override { x.invoke(surface.get(), 14); }
    Va GetService(Context& x) override {
        if (x.id(1) != buffer_service) return e_service;
        return x.invoke(surface.get(), 0, x.arg(2), x.arg(3));
    }
};
Va create_surface_buffer(Context& x) {
    if (!x.arg(1) || !x.arg(3) || x.id(0) != iid_surface9) return e_invalid_arg;
    auto surface = x.query(x.arg(1), iid_surface9);
    if (!surface) return e_invalid_arg;
    Scratch desc(x, 32); // Format, Type, Usage, Pool, two for multisampling, Width, Height
    if (const auto hr = Dword(x.invoke(surface.get(), 12, desc)); failed(hr)) return hr;
    const auto subtype = media_guid(x.memory.read<Dword>(desc));
    const auto layout = picture_layout(subtype);
    if (!layout) return e_media_type;
    const auto b = x.core.make<SurfacePicture>();
    b->subtype = subtype;
    b->layout = *layout;
    b->width = x.memory.read<Dword>(desc + 24);
    b->height = x.memory.read<Dword>(desc + 28);
    b->bottom_up = x.u32(2);
    b->surface = std::move(surface);
    return x.give(x.arg(3), b, picture_type);
}

// ---- In a Direct3D 11 texture ------------------------------------------

struct TexturePicture : Picture {
    enum : unsigned { get_device = 3, get_desc = 10, create_texture = 5, get_context = 40, context_map = 14, context_unmap = 15, copy_region = 46 };
    Ptr texture, context, staging;
    Dword index{};
    bool store{};
    std::vector<std::pair<Guid, Ptr>> extras;

    std::vector<const Interface*> interfaces() const override;
    void closing(Context&) override {
        extras.clear();
        staging.reset();
        context.reset();
        texture.reset();
    }
    Dword map(Context& x, Dword flags, Mapping& out) override {
        Scratch cells(x, 64);
        if (!staging) {
            x.invoke(texture.get(), get_device, cells);
            const auto device = Ptr::take(x.memory.read<Va>(cells));
            x.invoke(device.get(), get_context, cells);
            context = Ptr::take(x.memory.read<Va>(cells));
            x.invoke(texture.get(), get_desc, cells);
            auto desc = x.memory.read<std::array<Dword, 11>>(cells);
            // Width, Height, MipLevels, ArraySize, Format, Count, Quality, Usage, BindFlags, CPUAccessFlags, MiscFlags
            desc = {width, height, 1, 1, desc[4], 1, 0, 3, 0, 0x30000, 0};
            x.memory.write(cells, desc);
            if (const auto hr = Dword(x.invoke(device.get(), create_texture, cells, 0, cells + 48)); failed(hr)) return hr;
            staging = Ptr::take(x.memory.read<Va>(cells + 48));
        }
        // Without reading, what the texture held is not to be seen.
        if (flags & read) x.invoke(context.get(), copy_region, staging.get(), 0, 0, 0, 0, texture.get(), index, 0);
        if (const auto hr = Dword(x.invoke(context.get(), context_map, staging.get(), 0, 3, 0, cells)); failed(hr)) return hr;
        out = {x.memory.read<Va>(cells), x.memory.read<Dword>(cells + 8)};
        if (!(flags & read)) {
            const std::vector<Byte> zeros(mapped_size(out.pitch));
            x.memory.write(out.start, zeros.data(), zeros.size());
        }
        store = flags & write;
        return s_ok;
    }
    Dword remap(Context&, Dword flags) override {
        store |= (flags & write) != 0;
        return s_ok;
    }
    void unmap(Context& x) override {
        x.invoke(context.get(), context_unmap, staging.get(), 0);
        if (store) x.invoke(context.get(), copy_region, texture.get(), index, 0, 0, 0, staging.get(), 0, 0);
    }

    Va GetResource(Context& x) { return x.invoke(texture.get(), 0, x.arg(1), x.arg(2)); }
    Va GetSubresourceIndex(Context& x) { return x.put(1, index) ? s_ok : e_pointer; }
    Va GetUnknown(Context& x) {
        const auto key = x.id(1);
        const auto it = std::ranges::find_if(extras, [&](const auto& e) { return e.first == key; });
        if (it == extras.end()) return e_not_found;
        return x.invoke(it->second.get(), 0, x.arg(2), x.arg(3));
    }
    Va SetUnknown(Context& x) {
        const auto key = x.id(1);
        const auto it = std::ranges::find_if(extras, [&](const auto& e) { return e.first == key; });
        if (!x.arg(2)) {
            if (it != extras.end()) extras.erase(it);
            return s_ok;
        }
        if (it != extras.end()) return already_exists;
        extras.emplace_back(key, Ptr::add(x, x.arg(2)));
        return s_ok;
    }
};
constexpr Method dxgi_methods[] = {MEDIA_METHOD(TexturePicture, GetResource), MEDIA_METHOD(TexturePicture, GetSubresourceIndex),
                                   MEDIA_METHOD(TexturePicture, GetUnknown), MEDIA_METHOD(TexturePicture, SetUnknown)};
constexpr Interface dxgi_type{"IMFDXGIBuffer", iid_dxgi_buffer, nullptr, dxgi_methods};
std::vector<const Interface*> TexturePicture::interfaces() const { return {&picture_type, &plane2_type, &dxgi_type}; }

Va create_texture_buffer(Context& x) {
    if (!x.arg(1) || !x.arg(4) || x.id(0) != iid_texture11) return e_invalid_arg;
    auto texture = x.query(x.arg(1), iid_texture11);
    if (!texture) return e_invalid_arg;
    Scratch desc(x, 44);
    x.invoke(texture.get(), TexturePicture::get_desc, desc);
    const auto d = x.memory.read<std::array<Dword, 11>>(desc);
    const auto subtype = media_guid(d3d9_from_dxgi(d[4]));
    const auto layout = picture_layout(subtype);
    if (!layout) return e_media_type;
    const auto b = x.core.make<TexturePicture>();
    b->subtype = subtype;
    b->layout = *layout;
    b->width = d[0]; // of the top level, whatever the index
    b->height = d[1];
    b->index = x.u32(2);
    b->texture = std::move(texture);
    return x.give(x.arg(4), b, picture_type);
}

// ---- The allocator -----------------------------------------------------

constexpr Guid sa_buffers = guid(0x873c5171, 0x1e3d, 0x4e25, {0x98, 0x8d, 0xb4, 0x33, 0xce, 0x04, 0x19, 0x83});
constexpr Guid sa_usage = guid(0xe85fe442, 0x2ca3, 0x486e, {0xa9, 0xc7, 0x10, 0x9d, 0xda, 0x60, 0x98, 0x80});
constexpr Guid iid_device_manager9 = guid(0xa0cade0f, 0x06d5, 0x4cf4, {0xa1, 0xc7, 0xf3, 0xcd, 0xd7, 0x25, 0xaa, 0x75});
constexpr Guid iid_device11 = guid(0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40});
constexpr Guid iid_processor_service = guid(0xfc51a552, 0xd5e7, 0x11d9, {0xaf, 0x55, 0x00, 0x05, 0x4e, 0x43, 0xff, 0x02});

struct Allocator : Object {
    Ptr manager, notify, attributes, type;
    std::vector<std::shared_ptr<TrackedSample>> unused;
    Items description;
    Dword limit{}, made{}, buffers{1};
    bool ready{};
    int round{}; // samples of an earlier setup do not come back
    const bool classic; // the one of evr.dll

    explicit Allocator(bool c = false) : classic(c) {}
    std::shared_ptr<TrackedSample> blank(Context& x) const {
        if (classic) return x.core.make<DesiredSample>();
        return x.core.make<TrackedSample>();
    }

    std::vector<const Interface*> interfaces() const override;
    void closing(Context& x) override {
        clear(x);
        manager.reset();
        notify.reset();
        type.reset();
        attributes.reset();
    }
    void clear(Context& x) {
        ++round;
        for (const auto& s : std::exchange(unused, {})) {
            s->retired = {};
            x.core.release(x, *s);
        }
        made = 0;
        ready = false;
    }

    Dword surface_buffer(Context& x, const Guid& subtype, Dword width, Dword height, Ptr& out) {
        Scratch cells(x, 64);
        if (const auto devices = x.query(manager.get(), iid_device_manager9)) {
            // OpenDeviceHandle, GetVideoService and CreateSurface
            if (const auto hr = Dword(x.invoke(devices.get(), 4, cells)); failed(hr)) return hr;
            const auto handle = x.memory.read<Va>(cells);
            x.memory.write(cells + 16, iid_processor_service);
            const auto hr = Dword(x.invoke(devices.get(), 9, handle, cells + 16, cells + 8));
            x.invoke(devices.get(), 5, handle);
            if (failed(hr)) return hr;
            const auto service = Ptr::take(x.memory.read<Va>(cells + 8));
            if (const auto hr2 = Dword(x.invoke(service.get(), 3, width, height, 0, first_dword(subtype), 0, 0, 2, cells, 0)); failed(hr2)) return hr2;
            const auto surface = Ptr::take(x.memory.read<Va>(cells));
            x.memory.write(cells + 16, iid_surface9);
            const auto hr2 = Dword(x.system("mfplat.dll", "MFCreateDXSurfaceBuffer", cells + 16, surface.get(), 0, cells));
            if (!failed(hr2)) out = Ptr::take(x.memory.read<Va>(cells));
            return hr2;
        }
        if (const auto devices = x.query(manager.get(), iid_dxgi_manager)) {
            if (const auto hr = Dword(x.invoke(devices.get(), 6, cells)); failed(hr)) return hr; // OpenDeviceHandle
            const auto handle = x.memory.read<Va>(cells);
            x.memory.write(cells + 16, iid_device11);
            const auto hr = Dword(x.invoke(devices.get(), 4, handle, cells + 16, cells + 8)); // GetVideoService
            x.invoke(devices.get(), 3, handle);                                             // CloseDeviceHandle
            if (failed(hr)) return hr;
            const auto device = Ptr::take(x.memory.read<Va>(cells + 8));
            const auto options = read_items(x, attributes.get());
            const auto usage = options.u32(sa_usage, 0);
            const std::array<Dword, 11> desc{width, height, 1, 1, dxgi_from_d3d9(first_dword(subtype)), 1, 0, usage,
                                             options.u32(sa_bind_flags, usage == 3 ? 0 : 0x20), usage == 3 ? 0x30000u : usage == 2 ? 0x10000u : 0u, 0};
            x.memory.write(cells, desc);
            if (const auto hr2 = Dword(x.invoke(device.get(), TexturePicture::create_texture, cells, 0, cells + 48)); failed(hr2)) return hr2;
            const auto texture = Ptr::take(x.memory.read<Va>(cells + 48));
            x.memory.write(cells + 16, iid_texture11);
            const auto hr2 = Dword(x.system("mfplat.dll", "MFCreateDXGISurfaceBuffer", cells + 16, texture.get(), 0, 0, cells));
            if (!failed(hr2)) out = Ptr::take(x.memory.read<Va>(cells));
            return hr2;
        }
        return make_picture_buffer(x, subtype, width, height, false, out);
    }
    Dword add(Context& x) {
        const auto [width, height] = halves(*description.u64(mt_frame_size));
        const auto subtype = *description.id(mt_subtype);
        const auto sample = blank(x);
        for (Dword i = 0; i < buffers; ++i) {
            Ptr buffer;
            const auto hr = manager ? surface_buffer(x, subtype, width, height, buffer) : make_picture_buffer(x, subtype, width, height, false, buffer);
            if (failed(hr)) {
                x.core.release(x, *sample);
                return hr;
            }
            sample->buffers.push_back(std::move(buffer));
        }
        ++made;
        unused.push_back(sample);
        return s_ok;
    }
    Dword setup(Context& x, Dword initial, Dword most, Va options, Va media_type) {
        if (!media_type) return e_invalid_arg;
        auto items = read_items(x, media_type);
        const auto major = items.id(mt_major_type), subtype = items.id(mt_subtype);
        if (!major || !subtype || !items.u64(mt_frame_size)) return classic ? e_media_type : e_no_attribute;
        if (*major != major_video || !picture_layout(*subtype)) return e_media_type;
        const auto count = std::max(initial, 1u);
        const bool same = !classic && ready && attributes.get() == options && compare_types(description, items) == 15;
        buffers = options ? std::max(read_items(x, options).u32(sa_buffers, 1), 1u) : 1;
        if (!same) {
            clear(x);
            type = Ptr::add(x, media_type);
            attributes = Ptr::add(x, options);
            description = std::move(items);
        }
        ready = true;
        limit = std::max(most, count);
        while (made < count)
            if (const auto hr = add(x); failed(hr)) return hr;
        return s_ok;
    }

    Va SetDirectXManager(Context& x) {
        manager = Ptr::add(x, x.arg(1));
        return s_ok;
    }
    Va UninitializeSampleAllocator(Context& x) {
        clear(x);
        return s_ok;
    }
    Va InitializeSampleAllocator(Context& x) {
        if (!x.u32(1) && !classic) return e_invalid_arg;
        return setup(x, x.u32(1), x.u32(1), 0, x.arg(2));
    }
    Va InitializeSampleAllocatorEx(Context& x) {
        if (x.u32(1) > x.u32(2)) return e_invalid_arg;
        return setup(x, x.u32(1), x.u32(2), x.arg(3), x.arg(4));
    }
    Va AllocateSample(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (!ready) return e_not_initialized;
        if (unused.empty()) {
            if (made >= limit) return e_allocator_empty;
            if (const auto hr = add(x); failed(hr)) return hr;
        }
        const auto sample = unused.back();
        unused.pop_back();
        sample->retired = [self = weak_from_this(), r = round](Context& y, TrackedSample& s) {
            const auto owner = std::static_pointer_cast<Allocator>(self.lock());
            if (!owner || owner->round != r || !owner->ready) return;
            const auto fresh = owner->blank(y);
            fresh->buffers = std::move(s.buffers);
            owner->unused.push_back(fresh);
            if (owner->notify) y.invoke(owner->notify.get(), 3); // NotifyRelease
        };
        x.put(1, sample->pointer(sample_type));
        return s_ok;
    }
    Va SetCallback(Context& x) {
        notify = Ptr::add(x, x.arg(1));
        return s_ok;
    }
    Va GetFreeSampleCount(Context& x) { return x.put(1, Dword(unused.size())) || classic ? s_ok : e_pointer; }
};
constexpr Method allocator_methods[] = {MEDIA_METHOD(Allocator, SetDirectXManager), MEDIA_METHOD(Allocator, UninitializeSampleAllocator),
                                        MEDIA_METHOD(Allocator, InitializeSampleAllocator), MEDIA_METHOD(Allocator, AllocateSample)};
constexpr Interface allocator_type{"IMFVideoSampleAllocator", iid_sample_allocator, nullptr, allocator_methods};
constexpr Method allocator_ex_methods[] = {MEDIA_METHOD(Allocator, InitializeSampleAllocatorEx)};
constexpr Interface allocator_ex_type{"IMFVideoSampleAllocatorEx", iid_sample_allocator_ex, &allocator_type, allocator_ex_methods};
constexpr Method allocator_callback_methods[] = {MEDIA_METHOD(Allocator, SetCallback), MEDIA_METHOD(Allocator, GetFreeSampleCount)};
constexpr Interface allocator_callback_type{"IMFVideoSampleAllocatorCallback", iid_sample_allocator_callback, nullptr, allocator_callback_methods};
std::vector<const Interface*> Allocator::interfaces() const { return {classic ? &allocator_type : &allocator_ex_type, &allocator_callback_type}; }

Va create_allocator(Context& x) {
    if (!x.arg(1)) return e_pointer;
    return x.give(x.arg(1), x.core.make<Allocator>(), x.id(0));
}

Va create_classic_allocator(Context& x) {
    if (!x.arg(1)) return e_pointer;
    return x.give(x.arg(1), x.core.make<Allocator>(true), x.id(0));
}

// ---- Exports -----------------------------------------------------------

Va create_picture_buffer(Context& x) {
    if (!x.arg(4)) return e_pointer;
    Ptr buffer;
    if (const auto hr = make_picture_buffer(x, media_guid(x.u32(2)), x.u32(0), x.u32(1), x.u32(3), buffer)) return hr;
    x.put(4, buffer.detach());
    return s_ok;
}
Va copy_image(Context& x) {
    auto to = x.arg(0), from = x.arg(2);
    std::vector<Byte> row(x.u32(4));
    for (Dword i = 0; i < x.u32(5) && !row.empty(); ++i) {
        x.memory.read(from, row.data(), row.size());
        x.memory.write(to, row.data(), row.size());
        to += Va(std::int64_t(x.i32(1)));
        from += Va(std::int64_t(x.i32(3)));
    }
    return s_ok;
}

constexpr Name plat = "mfplat.dll";
constexpr Export exports[] = {
    {plat, "MFCreate2DMediaBuffer", create_picture_buffer}, {plat, "MFCreateDXSurfaceBuffer", create_surface_buffer},
    {plat, "MFCreateDXGISurfaceBuffer", create_texture_buffer}, {plat, "MFCreateVideoSampleAllocatorEx", create_allocator},
    {plat, "MFCopyImage", copy_image}, {"evr.dll", "MFCopyImage", copy_image}, {"evr.dll", "MFCreateVideoSampleAllocator", create_classic_allocator},
};

} // namespace

Dword make_picture_buffer(Context& x, const Guid& subtype, Dword width, Dword height, bool bottom_up, Ptr& out) {
    const auto layout = picture_layout(subtype);
    if (!layout || (bottom_up && layout->kind != PictureLayout::rgb)) return e_media_type;
    if (Va(width) * height > 0x10000000) return e_invalid_arg;
    const auto b = x.core.make<MemoryPicture>();
    b->subtype = subtype;
    b->layout = *layout;
    b->width = width;
    b->height = height;
    b->bottom_up = bottom_up;
    const Dword align = layout->kind == PictureLayout::half || layout->kind == PictureLayout::twice ? 127 : 63;
    b->pitch = (b->stride() + align) & ~align;
    b->memory.emplace(x, b->most() + 128);
    out = Ptr::take(b->pointer(picture_type));
    return s_ok;
}

Dword make_buffer_for(Context& x, const Items& type, Time duration, Dword least, Dword alignment, Ptr& out) {
    const auto major = type.id(mt_major_type);
    if (!major) return e_no_attribute;
    Va size = least;
    if (*major == major_video) {
        const auto subtype = type.id(mt_subtype);
        const auto frame = type.u64(mt_frame_size);
        if (subtype && frame && picture_layout(*subtype)) {
            const auto [width, height] = halves(*frame);
            return make_picture_buffer(x, *subtype, width, height, picture_layout(*subtype)->kind == PictureLayout::rgb && Long(type.u32(mt_stride, 0)) < 0, out);
        }
        if (!least) return subtype && frame ? e_invalid_arg : e_no_attribute;
    } else if (*major == major_audio) {
        // Room for the duration, one more block, and what the start may waste.
        const Va block = type.u32(mt_block_align, 0), rate = type.u32(mt_average_bytes, 0);
        if (block) {
            const auto blocks = duration > 0 ? (Va(duration) * rate + 10'000'000 * block - 1) / (10'000'000 * block) : 0;
            const Va unit = std::max<Dword>(alignment, 16);
            size = std::max<Va>((blocks * block / unit + 1) * unit + block, least);
        }
    } else if (!least) return e_invalid_arg;
    if (size > 0x7fffffff) return e_invalid_arg;
    const auto buffer = make_buffer(x, Dword(size), alignment ? alignment - 1 : 0);
    out = Ptr::take(buffer->pointer(media_buffer_type));
    return s_ok;
}

} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_picture_exports() { return mf::exports; }
} // namespace transmute::win64::media
