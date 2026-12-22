#pragma once

#include "win64/media/mf_mixing.hpp"

// A picture in a window of the program: what IMFVideoDisplayControl steers.
namespace transmute::win64::media::mf {

constexpr Guid service_render = guid(0x1092a86c, 0xab1a, 0x459a, {0xa3, 0x36, 0x83, 0x1f, 0xbc, 0x4d, 0x11, 0xff});
constexpr Guid service_mixer = guid(0x073cd2fc, 0x6cf4, 0x40b7, {0x88, 0x59, 0xe8, 0x95, 0x52, 0xc8, 0x41, 0xf8});
constexpr Guid iid_video_renderer = guid(0xdfdfd197, 0xa9ca, 0x43d8, {0xb3, 0x41, 0x6a, 0xf3, 0x50, 0x37, 0x92, 0xcd});

extern const Interface display_type;

struct Display : Mixing {
    Va window{};
    Share source;
    std::optional<Rect> target;
    Dword aspect_mode{1}, border{}, preferences{}; // MFVideoARMode_PreservePicture
    bool full{};
    Picture shown;
    Time shown_at{};
    Dword pictures{};

    // The size on a display with square pixels.
    virtual std::pair<Dword, Dword> native(Context& x) const = 0;
    virtual bool closed() const { return false; }

    void repaint(Context& x) override { draw(x); }
    void show(Context& x, Picture picture, Time at);
    virtual void draw(Context& x);
    // Draws a part of a picture into the window, with the border where `inner` leaves `to` free.
    void paint(Context& x, const Rect& to, const Rect& inner, const Picture& image, const Share& part);
    Rect area(Context& x) const; // of the window that the video covers
    static Rect fitted(const Rect& to, Dword width, Dword height); // the largest part with these proportions
    // The interfaces that belong to a service of the renderer or the mixer.
    static std::span<const Interface* const> faces(const Guid& service);
    static bool hidden(const Interface& i); // one of those, not for QueryInterface
    static const Interface* face(const Guid& service, const Guid& interface);

    Va GetNativeVideoSize(Context&), GetIdealVideoSize(Context&), SetVideoPosition(Context&), GetVideoPosition(Context&), SetAspectRatioMode(Context&),
        GetAspectRatioMode(Context&), SetVideoWindow(Context&), GetVideoWindow(Context&), RepaintVideo(Context&), GetCurrentImage(Context&), SetBorderColor(Context&),
        GetBorderColor(Context&), SetRenderingPrefs(Context&), GetRenderingPrefs(Context&), SetFullscreen(Context&), GetFullscreen(Context&);
};

} // namespace transmute::win64::media::mf
