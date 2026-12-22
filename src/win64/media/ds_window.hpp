#pragma once

#include "win64/media/dib.hpp"
#include "win64/media/ds.hpp"

// The window of a video renderer, with IVideoWindow and IBasicVideo.
namespace transmute::win64::media::ds {

// How the bits of samples become pictures.
struct PictureReader {
    Dib bitmap;
    Guid sub{}; // of the converter, for what is not RGB
    static std::optional<PictureReader> open(const Format& format);
    // An empty picture when there are too few bytes.
    Picture read(std::span<const Byte> bits) const;
};

struct Rect { Long left{}, top{}, right{}, bottom{}; };

struct VideoWindow {
    virtual ~VideoWindow() = default;

    Va window{};
    Va owner{}, drain{};
    Long auto_show{-1};
    Dword border{};
    bool cursor_hidden{};
    std::optional<VideoFormat> video; // of the connection
    Area source;                      // the part shown
    std::optional<Area> target;       // where, instead of the whole client area

    // S_OK when the methods can be used.
    virtual Dword usable() const { return video ? s_ok : e_not_connected; }
    // The picture to show now. Null when there is none.
    virtual const Picture* picture() = 0;
    // The part of `to` for the picture itself.
    virtual Area fitted(const Area& to) const { return to; }
    virtual void user_closed(Context&) {}
    // The least or the greatest size of the window that is drawn well.
    virtual Dword ideal_size(Context&, bool, Long& width, Long& height) { return width = video_width(), height = video_height(), s_ok; }
    virtual Dword current_image(Context& x, Va size, Va out) = 0;

    void create_window(Context& x, const std::shared_ptr<Object>& self);
    void destroy_window(Context& x);
    void connected_as(Context& x, const Format& format); // sizes the window
    void show(Context& x);  // when streaming begins
    void draw(Context& x);
    void draw(Context& x, Va dc) { draw(x, dc, client(x), area(x)); }
    void draw(Context& x, Va dc, Area whole, Area to); // the picture in `to`, the border in the rest of `whole`
    Va message(Context& x); // of the window
    Area client(Context& x) const;
    Area area(Context& x) const { return target ? *target : client(x); }
    Long video_width() const { return video ? video->bitmap.width : 0; }
    Long video_height() const { return video ? Long(rows(video->bitmap)) : 0; }

    Va SetCaption(Context&), Caption(Context&), SetWindowStyle(Context&), WindowStyle(Context&), SetWindowStyleEx(Context&), WindowStyleEx(Context&),
        SetAutoShow(Context&), AutoShow(Context&), SetWindowState(Context&), WindowState(Context&), SetBackgroundPalette(Context&), BackgroundPalette(Context&),
        SetVisible(Context&), Visible(Context&), SetLeft(Context&), Left(Context&), SetWidth(Context&), Width(Context&), SetTop(Context&), Top(Context&),
        SetHeight(Context&), Height(Context&), SetOwner(Context&), Owner(Context&), SetMessageDrain(Context&), MessageDrain(Context&), BorderColor(Context&),
        SetBorderColor(Context&), FullScreenMode(Context&), SetFullScreenMode(Context&), SetWindowForeground(Context&), NotifyOwnerMessage(Context&),
        SetWindowPosition(Context&), GetWindowPosition(Context&), GetMinIdealImageSize(Context&), GetMaxIdealImageSize(Context&), GetRestorePosition(Context&), HideCursor(Context&),
        IsCursorHidden(Context&);

    Va AvgTimePerFrame(Context&), BitRate(Context&), BitErrorRate(Context&), VideoWidth(Context&), VideoHeight(Context&), SetSourceLeft(Context&), SourceLeft(Context&),
        SetSourceWidth(Context&), SourceWidth(Context&), SetSourceTop(Context&), SourceTop(Context&), SetSourceHeight(Context&), SourceHeight(Context&),
        SetDestinationLeft(Context&), DestinationLeft(Context&), SetDestinationWidth(Context&), DestinationWidth(Context&), SetDestinationTop(Context&),
        DestinationTop(Context&), SetDestinationHeight(Context&), DestinationHeight(Context&), SetSourcePosition(Context&), GetSourcePosition(Context&),
        SetDefaultSourcePosition(Context&), SetDestinationPosition(Context&), GetDestinationPosition(Context&), SetDefaultDestinationPosition(Context&),
        GetVideoSize(Context&), GetVideoPaletteEntries(Context&), GetCurrentImage(Context&), IsUsingDefaultSource(Context&), IsUsingDefaultDestination(Context&),
        GetPreferredAspectRatio(Context&);

private:
    Area position(Context& x) const; // of the window in its parent
    Va ideal(Context& x, bool greatest);
    Va move(Context& x, const Area& to, Dword flags = 0);
    Va set_source(Context& x, const Area& to);
    Va set_target(Context& x, const Area& to);
    template<class T> Va get(Context& x, const T& value);
    template<class F> Va get_with(Context& x, F&& value);
    bool visible(Context& x) const;
    Long style(Context& x, int index) const;
    Va restyle(Context& x, int index, Dword value);
};
extern const Interface video_window_type, basic_video_type, basic_video2_type;

} // namespace transmute::win64::media::ds
