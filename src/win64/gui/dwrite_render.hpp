#pragma once

// Turning glyph runs into pixels: rendering parameters, run analysis, GDI
// interoperation with its bitmap targets, colour layers, and the recorder
// Direct2D reads layouts through.

#include "win64/gui/dwrite_layout.hpp"

namespace transmute::win64::dwrite {

// Glyph origins of a run that starts at `origin`, y down. Without advances
// the font's own apply.
Glyphs run_glyphs(DesignPtr design, unsigned simulations, double em, bool sideways, bool rtl, std::vector<Short> glyphs,
                  std::span<const float> advances, std::span<const Offset> offsets, Point origin);
// A DWRITE_GLYPH_RUN in guest memory.
Glyphs read_run(Host& h, Call& c, Va run, Point origin);

// An IDWriteTextRenderer that keeps what it is asked to draw.
class Recorder final : public Object {
public:
    struct Item { std::vector<Glyphs> runs; std::vector<Bar> bars; Com effect; };
    bool snap;
    Matrix matrix;
    float pixels;
    std::vector<Item> items;        // consecutive drawing with one effect

    Recorder(Host& h, bool snap, const Matrix& m, float pixels);
    Va method(Call& c, unsigned facet, unsigned slot) override;
    void run(Call& c, Glyphs glyphs, Va effect);
    void bar(Call& c, const Bar& bar, Va effect);
private:
    Item& item(Call& c, Va effect);
};

class RenderingParams final : public Object {
public:
    float gamma{1.8f}, contrast{.5f}, gray{1}, level{};
    Word geometry{}, mode{}, grid{};
    explicit RenderingParams(Host& h);
    Va method(Call& c, unsigned facet, unsigned slot) override;
};
Word create_rendering_params(Host& h, Call& c, unsigned slot);
Word create_analysis(Host& h, Call& c, unsigned slot);
Word translate_color(Host& h, Call& c, unsigned slot);
Word compute_origins(Host& h, Call& c, bool transformed);
Ptr<Object> gdi_interop(Host& h, Factory& f);
Ptr<Object> download_queue(Host& h, Factory& f);
// A font object for any face: in the system collection if it is there, else
// in a collection of its own.
Ptr<Font> font_object(Host& h, Factory& f, const Instance& instance);

} // namespace transmute::win64::dwrite
