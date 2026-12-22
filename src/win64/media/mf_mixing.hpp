#pragma once

#include "win64/media/dib.hpp"
#include "win64/media/mf.hpp"

// The services of a video mixer: colour adjustments, a bitmap laid over the
// video, and where the stream goes in the composed picture.
namespace transmute::win64::media::mf {

struct Rect { Long left{}, top{}, right{}, bottom{}; };
struct Share { // MFVideoNormalizedRect
    float left{0}, top{0}, right{1}, bottom{1};
    bool valid() const { return left >= 0 && top >= 0 && right <= 1 && bottom <= 1 && left <= right && top <= bottom; }
};

extern const Interface processor_type, mixer_bitmap_type, mixer_control_type, position_mapper_type;

struct Mixing {
    virtual ~Mixing() = default;
    // Whether the first stream has a media type.
    virtual bool typed() const = 0;
    virtual bool mode_chosen() const { return true; } // whether it has a processor already
    virtual void repaint(Context& x) = 0;

    Share place; // of the video in the composed picture
    Dword background{};

    // Draws `picture` as the adjustments say, scaled to a size, with the bitmap over it.
    Picture compose(const Picture& picture, const Share& part, Long width, Long height) const;
    bool changes_picture() const { return overlay_.has_value() || adjusted(); }

    Va GetAvailableVideoProcessorModes(Context&), GetVideoProcessorCaps(Context&), GetVideoProcessorMode(Context&), SetVideoProcessorMode(Context&),
        GetProcAmpRange(Context&), GetProcAmpValues(Context&), SetProcAmpValues(Context&), GetFilteringRange(Context&), GetFilteringValue(Context&),
        SetFilteringValue(Context&), GetBackgroundColor(Context&), SetBackgroundColor(Context&);
    Va SetAlphaBitmap(Context&), ClearAlphaBitmap(Context&), UpdateAlphaBitmapParameters(Context&), GetAlphaBitmapParameters(Context&);
    Va SetStreamZOrder(Context&), GetStreamZOrder(Context&), SetStreamOutputRect(Context&), GetStreamOutputRect(Context&), SetMixingPrefs(Context&),
        GetMixingPrefs(Context&);
    Va MapOutputCoordinateToInputStream(Context&);

private:
    struct Overlay {
        Picture image;
        bool pixel_alpha{};
        Rect from;
        Share to;
        Dword flags{}, key{}, filter{1};
        float alpha{1};
    };
    struct Parameters { Dword flags{}, key{}; Rect from; Share to; float alpha{1}; Dword filter{1}; }; // MFVideoAlphaBitmapParams
    std::optional<Overlay> overlay_;
    // Brightness, contrast, hue and saturation as DXVA2_Fixed32.
    std::array<Long, 4> values_{0, 0x10000, 0, 0x10000};
    Dword preferences_{};

    bool adjusted() const { return values_ != std::array<Long, 4>{0, 0x10000, 0, 0x10000}; }
    static bool apply(Overlay& o, const Parameters& p);
    static bool read_dc(Context& x, Va dc, Picture& out);
    static bool read_surface(Context& x, Va surface, Picture& out, bool& alpha);
};

} // namespace transmute::win64::media::mf
