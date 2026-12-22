#include "win64/media/ds.hpp"

#include <algorithm>

// What the DLLs of DirectShow export.
namespace transmute::win64::media::ds {
namespace {

Va DllGetClassObject(Context& x) {
    static const auto all = [] {
        std::vector<Class> list;
        for (const auto part : {ds_sample_classes(), ds_clock_classes(), ds_seeking_classes(), ds_source_classes(), ds_split_classes(), ds_device_classes(), ds_graph_classes(),
                                ds_decoder_classes(), ds_dmo_classes(), ds_grabber_classes(), ds_capture_classes(), ds_mux_classes(),
                                ds_compressor_classes(), ds_sound_renderer_classes(), ds_video_renderer_classes(), ds_vmr_classes(), ds_evr_classes()})
            list.insert(list.end(), part.begin(), part.end());
        return list;
    }();
    return class_object(x, all);
}
Va DllCanUnloadNow(Context&) { return s_false; }

struct Text { Dword code; std::u16string_view text; };
constexpr Text texts[] = {
    {e_bad_media_type, u"The media type is not valid."},
    {vfw_error(0x201), u"The media subtype is not valid."},
    {e_need_owner, u"This object can only be created as part of another one."},
    {e_out_of_sync, u"The list changed while it was enumerated."},
    {e_already_connected, u"At least one of the pins is already connected."},
    {vfw_error(0x205), u"The filter is active, so this cannot be done."},
    {e_no_types, u"One of the pins supports no media types."},
    {e_no_acceptable_types, u"The pins have no media type in common."},
    {e_direction, u"Two pins of the same direction cannot be connected."},
    {e_not_connected, u"The pins are not connected."},
    {e_no_allocator, u"There is no sample buffer allocator."},
    {e_runtime, u"A run-time error occurred."},
    {vfw_error(0x20c), u"There is no buffer space."},
    {e_overflow, u"The buffer is not large enough."},
    {e_bad_align, u"The alignment is not valid."},
    {e_committed, u"The allocator was not changed, as it is committed."},
    {e_outstanding, u"Buffers are still in use."},
    {e_not_committed, u"No sample can be allocated, as the allocator is not active."},
    {e_size_not_set, u"No memory can be allocated, as no size was set."},
    {e_no_clock, u"There is no clock."},
    {e_no_interface_pin, u"A pin lacks an interface that is needed."},
    {e_not_found, u"The object was not found."},
    {e_cannot_connect, u"No combination of filters makes this connection."},
    {e_cannot_render, u"No combination of filters renders this stream."},
    {e_not_stopped, u"This can only be done while the filter is stopped."},
    {vfw_error(0x225), u"This can only be done while the filter is paused."},
    {e_not_running, u"This can only be done while the filter is running."},
    {e_wrong_state, u"The filter is in the wrong state."},
    {e_type_not_accepted, u"The media type was not accepted."},
    {vfw_error(0x22b), u"The sample was rejected."},
    {vfw_error(0x22c), u"The sample was rejected, as the stream has ended."},
    {e_duplicate_name, u"There is already a filter with this name."},
    {e_timeout, u"This took too long."},
    {e_invalid_format, u"The file is damaged or in an unknown format."},
    {e_circular, u"The filters would be connected in a circle."},
    {e_unknown_file, u"The type of the file is not known."},
    {e_no_source_filter, u"The source filter of this file could not be loaded."},
    {e_no_sample_time, u"The sample has no time."},
    {e_no_media_time, u"The sample has no media time."},
    {e_no_audio_hardware, u"There is no device to play sound with."},
    {e_no_time_format, u"No time format was set."},
    {e_unsupported_stream, u"The format of this stream is not supported."},
    {e_no_transport, u"The pins cannot agree on how to pass data."},
    {s_duplicate_name, u"The filter was added under another name."},
    {s_intermediate, u"The change of state is not complete."},
    {s_partial_render, u"Some of the streams could not be rendered."},
    {s_no_stop_time, u"The sample has no stop time."},
    {s_video_not_rendered, u"The video could not be rendered."},
    {s_audio_not_rendered, u"The sound could not be rendered."},
    {s_estimated, u"The value is an estimate."},
    {s_cant_cue, u"The filter has no data while it is paused."},
};

// The length of the text, or zero.
template<bool wide> Va AMGetErrorText(Context& x) {
    const auto code = x.u32(0), room = x.u32(2);
    if (!x.arg(1)) return 0;
    if (const auto t = std::ranges::find(texts, code, &Text::code); t != std::end(texts)) {
        if (t->text.size() >= room) return 0;
        put_text(x.memory, x.arg(1), room, t->text, wide);
        return t->text.size();
    }
    return Dword(x.kernel(wide ? "FormatMessageW" : "FormatMessageA", 0x1200, 0, code, 0, x.arg(1), room, 0)); // from the system, as it is
}

constexpr Export exports[] = {
    {"quartz.dll", "AMGetErrorTextA", AMGetErrorText<false>},
    {"quartz.dll", "AMGetErrorTextW", AMGetErrorText<true>},
    {"quartz.dll", "DllCanUnloadNow", DllCanUnloadNow},
    {"quartz.dll", "DllGetClassObject", DllGetClassObject},
    {"qedit.dll", "DllCanUnloadNow", DllCanUnloadNow},
    {"qedit.dll", "DllGetClassObject", DllGetClassObject},
    {"qcap.dll", "DllCanUnloadNow", DllCanUnloadNow},
    {"qcap.dll", "DllGetClassObject", DllGetClassObject},
    {"devenum.dll", "DllCanUnloadNow", DllCanUnloadNow},
    {"devenum.dll", "DllGetClassObject", DllGetClassObject},
};

} // namespace

std::span<const Export> ds_exports() { return exports; }

} // namespace transmute::win64::media::ds
