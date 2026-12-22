#include "win64/media/ds_video_renderer.hpp"

// The video renderer of the first version, and what the others share with it.
namespace transmute::win64::media::ds {

#define NONE(name) {#name, bound<VideoInput, &VideoInput::NoOverlay>}
constexpr Method overlay_methods[] = {NONE(GetPalette), NONE(SetPalette), NONE(GetDefaultColorKey), NONE(GetColorKey), NONE(SetColorKey),
                                      MEDIA_METHOD(VideoInput, GetWindowHandle), NONE(GetClipList), NONE(GetVideoPosition), NONE(Advise), NONE(Unadvise)};
#undef NONE
constexpr Interface overlay_type{"IOverlay", old_guid(0x56a868a1), nullptr, overlay_methods};
constexpr Method pin_connection_methods[] = {{"DynamicQueryAccept", bound<Pin, &Pin::QueryAccept>}, MEDIA_METHOD(VideoInput, NotifyEndOfStream), MEDIA_METHOD(VideoInput, IsEndPin),
                                             {"DynamicDisconnect", bound<Pin, &Pin::Disconnect>}};
constexpr Interface pin_connection_type{"IPinConnection", guid(0x4a9a62d3, 0x27d4, 0x403d, {0x91, 0xe9, 0x89, 0xf5, 0x40, 0xe5, 0x55, 0x34}), nullptr, pin_connection_methods};
constexpr Method quality_properties_methods[] = {MEDIA_METHOD(VideoRenderer, FramesDroppedInRenderer), MEDIA_METHOD(VideoRenderer, FramesDrawn),
                                                 MEDIA_METHOD(VideoRenderer, AvgFrameRate), {"get_Jitter", bound<VideoRenderer, &VideoRenderer::Unmeasured>},
                                                 {"get_AvgSyncOffset", bound<VideoRenderer, &VideoRenderer::Unmeasured>},
                                                 {"get_DevSyncOffset", bound<VideoRenderer, &VideoRenderer::Unmeasured>}};
constexpr Interface quality_properties_type{"IQualProp", guid(0x1bd0ecb0, 0xf8e2, 0x11ce, {0xaa, 0xc6, 0x00, 0x20, 0xaf, 0x0b, 0x99, 0xa3}), nullptr, quality_properties_methods};
#define NONE(name) {#name, bound<VideoRenderer, &VideoRenderer::NoDraw>}
constexpr Method draw_video_methods[] = {
    MEDIA_METHOD(VideoRenderer, GetSwitches), MEDIA_METHOD(VideoRenderer, SetSwitches), NONE(GetCaps), NONE(GetEmulatedCaps), NONE(GetSurfaceDesc), NONE(GetFourCCCodes),
    NONE(SetDirectDraw), NONE(GetDirectDraw), MEDIA_METHOD(VideoRenderer, GetSurfaceType), NONE(SetDefault), NONE(UseScanLine), NONE(CanUseScanLine), NONE(UseOverlayStretch),
    NONE(CanUseOverlayStretch), NONE(UseWhenFullScreen), NONE(WillUseFullScreen)};
#undef NONE
constexpr Interface draw_video_type{"IDirectDrawVideo", guid(0x36d39eb0, 0xdd75, 0x11ce, {0xbf, 0x0e, 0x00, 0xaa, 0x00, 0x55, 0x59, 0x5a}), nullptr, draw_video_methods};
constexpr Method property_set_methods[] = {{"Get", bound<VideoRenderer, &VideoRenderer::NoProperty>}, {"Set", bound<VideoRenderer, &VideoRenderer::NoProperty>},
                                           {"QuerySupported", bound<VideoRenderer, &VideoRenderer::NoProperty>}};
constexpr Interface property_set_type{"RendererPropertySet", guid(0x31efac30, 0x515c, 0x11d0, {0xa9, 0xaa, 0x00, 0xaa, 0x00, 0x61, 0xbe, 0x93}), nullptr, property_set_methods};

std::span<const Class> ds_video_renderer_classes() {
    static constexpr Class classes[] = {{class_video_renderer, [](Context& x) { return make_renderer<VideoRenderer>(x); }}};
    return classes;
}

} // namespace transmute::win64::media::ds
