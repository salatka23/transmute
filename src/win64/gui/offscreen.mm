#include "win64/gui/offscreen.hpp"

#import <AppKit/AppKit.h>
#import <CoreText/CoreText.h>
#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <pthread.h>
#include <stdexcept>

namespace transmute::win64::offscreen {
namespace {

constexpr short wake_tag = 0x5755;

void set_color(CGContextRef context, Color value) {
    CGContextSetRGBFillColor(context, (value & 255) / 255.0, ((value >> 8) & 255) / 255.0,
                            ((value >> 16) & 255) / 255.0, 1);
}

CGRect cg_rect(Rect r) {
    return CGRectMake(r.left, r.top, double(r.right) - r.left, double(r.bottom) - r.top);
}

void check_hidden(NSPanel* panel) {
    if (!panel || panel.isVisible || panel.isKeyWindow || panel.isMainWindow)
        throw std::runtime_error("offscreen AppKit window invariant violated");
}

NSPanel* hidden_panel(int width, int height) {
    auto app = [NSApplication sharedApplication];
    if (app.activationPolicy != NSApplicationActivationPolicyAccessory &&
        ![app setActivationPolicy:NSApplicationActivationPolicyAccessory])
        throw std::runtime_error("AppKit accessory activation policy unavailable");
    // Even a guest ShowWindow call only changes Win32 state. The panel
    // stays unordered, non-activating and outside the desktop bounds.
    auto panel = [[NSPanel alloc] initWithContentRect:NSMakeRect(-32768, -32768, width, height)
                  styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                  backing:NSBackingStoreBuffered defer:YES];
    panel.releasedWhenClosed = NO;
    panel.excludedFromWindowsMenu = YES;
    panel.restorable = NO;
    panel.ignoresMouseEvents = YES;
    return panel;
}

// CoreText owns font selection, glyph shaping and measurement. Never load a
// font path provided by the guest or copy a system font into its prefix.
struct Face {
    CTFontRef font;

    explicit Face(Style style) {
        auto kind = style.mono ? kCTFontUIFontUserFixedPitch : kCTFontUIFontSystem;
        auto requested = std::clamp(style.height, -1024, 1024);
        CGFloat points = requested ? std::abs(requested) : 13;
        font = CTFontCreateUIFontForLanguage(kind, points, nullptr);
        if (!font) throw std::runtime_error("CoreText system font unavailable");
        if (requested > 0) {
            // Positive LOGFONT height requests a cell, negative requests em.
            auto cell = CTFontGetAscent(font) + CTFontGetDescent(font);
            if (cell > 0) {
                auto scaled = std::max<CGFloat>(1, std::floor(points * points / cell));
                replace(CTFontCreateCopyWithAttributes(font, scaled, nullptr, nullptr));
            }
        }
        CTFontSymbolicTraits traits = 0;
        if (style.weight >= 600) traits |= kCTFontTraitBold;
        if (style.italic) traits |= kCTFontTraitItalic;
        if (traits) replace(CTFontCreateCopyWithSymbolicTraits(font, 0, nullptr, traits, traits));
    }

    void replace(CTFontRef other) {
        if (!other) return;
        CFRelease(font);
        font = other;
    }

    ~Face() { CFRelease(font); }
};

struct Line {
    CTLineRef line;
    CGFloat ascent{}, descent{}, leading{};
    Size size;

    Line(std::u16string_view text, Style style) {
        Face face(style);
        auto source = [[NSString alloc] initWithCharacters:reinterpret_cast<const unichar*>(text.data())
                                                   length:text.size()];
        auto attributed = [[NSAttributedString alloc] initWithString:source attributes:@{
            (__bridge NSString*)kCTFontAttributeName: (__bridge id)face.font,
            (__bridge NSString*)kCTUnderlineStyleAttributeName: @(style.underline ? 1 : 0),
            (__bridge NSString*)kCTForegroundColorFromContextAttributeName: @YES
        }];
        line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)attributed);
        if (!line) throw std::runtime_error("CoreText line creation failed");
        const auto width = CTLineGetTypographicBounds(line, &ascent, &descent, &leading);
        size = {int(std::ceil(width)),
                int(std::ceil(CTFontGetAscent(face.font))) + int(std::ceil(CTFontGetDescent(face.font)))};
    }
    ~Line() { CFRelease(line); }
};

} // namespace

Metrics metrics(Style style) {
    @autoreleasepool {
        Face face(style);
        const auto font = face.font;
        const auto average = std::max(1, Line(u"x", style).size.width);
        return {int(std::ceil(CTFontGetAscent(font))), int(std::ceil(CTFontGetDescent(font))),
                int(std::ceil(CTFontGetLeading(font))), int(std::round(CTFontGetSize(font))),
                average, std::max(average, int(std::ceil(CTFontGetBoundingBox(font).size.width)))};
    }
}

void font_families(std::u16string_view requested, unsigned charset,
                   const std::function<bool(const Family&)>& visitor) {
    @autoreleasepool {
        // CoreText supplies metadata for installed faces. No font URL,
        // table payload, font file or native reference crosses into the PE.
        NSArray<NSString*>* installed = CFBridgingRelease(CTFontManagerCopyAvailableFontFamilyNames());
        auto filter = [[NSString alloc] initWithCharacters:reinterpret_cast<const unichar*>(requested.data())
                                                   length:requested.size()];
        for (NSString* family in [installed sortedArrayUsingSelector:@selector(compare:)]) {
            if (!family.length || family.length >= 32) continue;
            if (filter.length && [family caseInsensitiveCompare:filter] != NSOrderedSame) continue;
            @autoreleasepool {
                auto attributes = @{(__bridge NSString*)kCTFontFamilyNameAttribute: family};
                auto descriptor = CTFontDescriptorCreateWithAttributes((__bridge CFDictionaryRef)attributes);
                auto keys = [NSSet setWithObject:(__bridge NSString*)kCTFontFamilyNameAttribute];
                NSArray* matching = CFBridgingRelease(CTFontDescriptorCreateMatchingFontDescriptors(
                    descriptor, (__bridge CFSetRef)keys));
                CFRelease(descriptor);
                for (id value in matching) {
                    auto font = CTFontCreateWithFontDescriptor((__bridge CTFontDescriptorRef)value, 13, nullptr);
                    if (!font) continue;
                    auto traits = CTFontGetSymbolicTraits(font);
                    Family info{};
                    auto copy = [](NSString* name) {
                        std::u16string result(name.length, 0);
                        if (name.length) [name getCharacters:reinterpret_cast<unichar*>(result.data())];
                        return result;
                    };
                    info.name = copy(family);
                    info.full = copy(CFBridgingRelease(CTFontCopyFullName(font)));
                    info.style = copy(CFBridgingRelease(CTFontCopyName(font, kCTFontStyleNameKey)));
                    if (info.full.empty()) info.full = info.name;
                    if (info.style.empty()) info.style = u"Regular";
                    info.bold = traits & kCTFontBoldTrait;
                    info.italic = traits & kCTFontItalicTrait;
                    info.mono = traits & kCTFontMonoSpaceTrait;
                    auto& m = info.metrics;
                    m.ascent = int(std::ceil(CTFontGetAscent(font)));
                    m.descent = int(std::ceil(CTFontGetDescent(font)));
                    m.leading = int(std::ceil(CTFontGetLeading(font)));
                    m.em = 13;
                    m.average = 7;
                    UniChar letter = 'n';
                    CGGlyph glyph;
                    if (CTFontGetGlyphsForCharacters(font, &letter, &glyph, 1))
                        m.average = std::max(1, int(std::round(CTFontGetAdvancesForGlyphs(
                            font, kCTFontOrientationHorizontal, &glyph, nullptr, 1))));
                    m.maximum = std::max(m.average, int(std::ceil(CTFontGetBoundingBox(font).size.width)));
                    info.units = CTFontGetUnitsPerEm(font);
                    struct Script { unsigned charset, codepage, range; UniChar sample; const char16_t* name; };
                    constexpr Script scripts[]{
                        {0, 0, 0, 'A', u"Western"}, {161, 3, 7, 0x03a9, u"Greek"},
                        {204, 2, 9, 0x0416, u"Cyrillic"}, {177, 5, 11, 0x05d0, u"Hebrew"},
                        {178, 6, 13, 0x0627, u"Arabic"}, {222, 16, 24, 0x0e01, u"Thai"},
                        {128, 17, 49, 0x3042, u"Japanese"}, {129, 19, 56, 0xac00, u"Korean"},
                        {134, 18, 59, 0x4e2d, u"Chinese"}, {136, 20, 59, 0x570b, u"Chinese"}
                    };
                    bool match = charset == 1;
                    info.charset = 2;
                    info.script = u"Symbol";
                    for (auto script : scripts) {
                        if (!CTFontGetGlyphsForCharacters(font, &script.sample, &glyph, 1)) continue;
                        info.codepages |= 1u << script.codepage;
                        info.unicode[script.range / 32] |= 1u << (script.range % 32);
                        if (charset == script.charset || (charset == 1 && info.charset == 2)) {
                            match = true;
                            info.charset = script.charset;
                            info.script = script.name;
                        }
                    }
                    if (charset == 2 && !info.codepages) match = true;
                    CFRelease(font);
                    if (!match || !info.units || m.ascent + m.descent <= 0) continue;
                    if (!visitor(info)) return;
                    if (filter.length == 0) break;
                }
            }
        }
    }
}

bool main_thread() { return pthread_main_np() != 0; }

void signal() {
    @autoreleasepool {
        auto event = [NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint
                     modifierFlags:0 timestamp:0 windowNumber:0 context:nil subtype:wake_tag data1:0 data2:0];
        [NSApp postEvent:event atStart:NO];
    }
}

unsigned receive(bool wait, unsigned timeout_ms) {
    @autoreleasepool {
        unsigned count = 0;
        // Only wakeups for the private queue. Never dispatch desktop input,
        // activate the app, or run the application-wide event loop.
        NSDate* deadline = timeout_ms == ~0u ? [NSDate distantFuture] :
            [NSDate dateWithTimeIntervalSinceNow:timeout_ms / 1000.0];
        for (;;) {
            auto event = [NSApp nextEventMatchingMask:NSEventMaskApplicationDefined
                           untilDate:wait ? deadline : [NSDate distantPast]
                           inMode:NSDefaultRunLoopMode dequeue:YES];
            if (!event) return count;
            if (event.subtype == wake_tag) ++count;
            wait = false;
        }
    }
}

struct Surface::Impl {
    NSPanel* panel{};
    NSImageView* view{};
    CGContextRef context{};
    bool child{};

    ~Impl() {
        if (context) CGContextRelease(context);
        @autoreleasepool {
            [view removeFromSuperview];
            view = nil;
            panel = nil;
        }
    }
};

Surface::Surface(int width, int height, Surface* parent, int x, int y, bool bitmap_only)
        : impl_(std::make_unique<Impl>()) {
    @autoreleasepool {
        if (!main_thread()) throw std::runtime_error("AppKit needs the main thread");
        if (bitmap_only) {
            reframe(0, 0, width, height);
            return;
        }
        if (parent) {
            impl_->view = [NSImageView new];
            impl_->child = true;
            auto view = parent->impl_->view;
            impl_->panel = parent->impl_->panel;
            impl_->view.autoresizingMask = view.isFlipped ? NSViewMaxYMargin : NSViewMinYMargin;
            [view addSubview:impl_->view];
        } else {
            auto panel = hidden_panel(width, height);
            impl_->panel = panel;
            impl_->view = [NSImageView new];
            panel.contentView = impl_->view;
        }
        check_hidden(impl_->panel);
        reframe(x, y, width, height);
    }
}

void Surface::reparent(Surface* parent, int x, int y) {
    @autoreleasepool {
        check_hidden(impl_->panel);
        const auto size = area();
        if (impl_->child) [impl_->view removeFromSuperview];
        else impl_->panel.contentView = nil;
        impl_->child = parent != nullptr;
        if (parent) {
            impl_->panel = parent->impl_->panel;
            auto view = parent->impl_->view;
            impl_->view.autoresizingMask = view.isFlipped ? NSViewMaxYMargin : NSViewMinYMargin;
            [view addSubview:impl_->view];
        } else {
            impl_->panel = hidden_panel(size.right, size.bottom);
            impl_->panel.contentView = impl_->view;
        }
        check_hidden(impl_->panel);
        reframe(x, y, size.right, size.bottom);
    }
}

void Surface::reframe(int x, int y, int width, int height) {
    @autoreleasepool {
        if (impl_->child) {
            auto parent = impl_->view.superview;
            const auto top = parent.isFlipped ? y : parent.bounds.size.height - double(y) - height;
            impl_->view.frame = NSMakeRect(x, top, width, height);
        } else if (impl_->panel) {
            [impl_->panel setContentSize:NSMakeSize(width, height)];
        }
        if (impl_->panel) check_hidden(impl_->panel);
        auto old = impl_->context;
        if (old && CGBitmapContextGetWidth(old) == std::size_t(width) &&
            CGBitmapContextGetHeight(old) == std::size_t(height)) return;
        auto space = CGColorSpaceCreateDeviceRGB();
        auto info = CGBitmapInfo(kCGImageAlphaPremultipliedLast) | CGBitmapInfo(kCGBitmapByteOrder32Big);
        auto context = CGBitmapContextCreate(nullptr, width, height, 8, 4 * width, space, info);
        CGColorSpaceRelease(space);
        if (!context) throw std::runtime_error("CoreGraphics bitmap allocation failed");
        impl_->context = context;
        // Win32 has a top-left origin. The backing store is byte-ordered RGBA.
        CGContextTranslateCTM(context, 0, height);
        CGContextScaleCTM(context, 1, -1);
        CGContextSetShouldAntialias(context, false);
        fill({0, 0, width, height}, 0xffffff);
        if (old) {
            const auto rows = std::min(CGBitmapContextGetHeight(old), std::size_t(height));
            const auto prior = CGBitmapContextGetBytesPerRow(old);
            const auto current = CGBitmapContextGetBytesPerRow(context);
            auto* src = static_cast<unsigned char*>(CGBitmapContextGetData(old));
            auto* dst = static_cast<unsigned char*>(CGBitmapContextGetData(context));
            for (std::size_t row = 0; row < rows; ++row)
                std::memcpy(dst + row * current, src + row * prior, std::min(prior, current));
            CGContextRelease(old);
        }
    }
}

Surface::~Surface() = default;

Rect Surface::area() const {
    return {0, 0, int(CGBitmapContextGetWidth(impl_->context)), int(CGBitmapContextGetHeight(impl_->context))};
}

static void check_bulk(Rect r, Rect limit, std::size_t count) {
    if (r.empty() || r.left < 0 || r.top < 0 || r.right > limit.right || r.bottom > limit.bottom ||
        count != std::size_t(r.right - r.left) * (r.bottom - r.top))
        throw std::logic_error("invalid bitmap transfer region");
}

void Surface::read(Rect r, std::span<Color> pixels) const {
    check_bulk(r, area(), pixels.size());
    const auto* data = static_cast<const std::uint8_t*>(CGBitmapContextGetData(impl_->context));
    const auto stride = CGBitmapContextGetBytesPerRow(impl_->context);
    auto* out = pixels.data();
    for (auto y = r.top; y < r.bottom; ++y) {
        const auto* p = data + y * stride + r.left * 4;
        for (auto x = r.left; x < r.right; ++x, p += 4)
            *out++ = p[0] | (p[1] << 8) | (p[2] << 16);
    }
}

void Surface::write(Rect r, std::span<const Color> pixels) {
    check_bulk(r, area(), pixels.size());
    auto* data = static_cast<std::uint8_t*>(CGBitmapContextGetData(impl_->context));
    const auto stride = CGBitmapContextGetBytesPerRow(impl_->context);
    auto* in = pixels.data();
    for (auto y = r.top; y < r.bottom; ++y) {
        auto* p = data + y * stride + r.left * 4;
        for (auto x = r.left; x < r.right; ++x, p += 4) {
            auto color = *in++;
            p[0] = color;
            p[1] = color >> 8;
            p[2] = color >> 16;
            p[3] = 255;
        }
    }
}

bool Surface::load_bitmap(std::span<const std::uint8_t> bytes,
                          std::span<std::uint8_t> premultiplied_rgba) {
    @autoreleasepool {
        // The PE parser has already validated depth, dimensions and payload.
        // Decode bytes only. No path, URL, clipboard or desktop image source.
        auto data = CFDataCreateWithBytesNoCopy(nullptr, bytes.data(), bytes.size(), kCFAllocatorNull);
        if (!data) return false;
        auto source = CGImageSourceCreateWithData(data, nullptr);
        CFRelease(data);
        if (!source) return false;
        auto image = CGImageSourceCreateImageAtIndex(source, 0, nullptr);
        CFRelease(source);
        if (!image) return false;
        const auto r = area();
        auto context = impl_->context;
        const auto size = CGBitmapContextGetBytesPerRow(context) * r.bottom;
        const bool valid = (premultiplied_rgba.empty() || premultiplied_rgba.size() == size) &&
                           CGImageGetWidth(image) == std::size_t(r.right) &&
                           CGImageGetHeight(image) == std::size_t(r.bottom);
        if (valid) {
            CGContextSaveGState(context);
            if (!premultiplied_rgba.empty()) CGContextSetBlendMode(context, kCGBlendModeCopy);
            CGContextTranslateCTM(context, 0, r.bottom);
            CGContextScaleCTM(context, 1, -1);
            CGContextSetInterpolationQuality(context, kCGInterpolationNone);
            CGContextDrawImage(context, cg_rect(r), image);
            CGContextRestoreGState(context);
            if (!premultiplied_rgba.empty())
                std::memcpy(premultiplied_rgba.data(), CGBitmapContextGetData(context), size);
        }
        CGImageRelease(image);
        return valid;
    }
}

Color Surface::pixel(int x, int y) const {
    auto context = impl_->context;
    if (x < 0 || y < 0 || std::size_t(x) >= CGBitmapContextGetWidth(context) ||
        std::size_t(y) >= CGBitmapContextGetHeight(context)) return 0xffffffff;
    const auto* p = static_cast<const unsigned char*>(CGBitmapContextGetData(context))
                  + y * CGBitmapContextGetBytesPerRow(context) + x * 4;
    return p[0] | (p[1] << 8) | (p[2] << 16);
}

void Surface::fill(Rect area, Color color) {
    if (area.empty()) return;
    set_color(impl_->context, color);
    CGContextFillRect(impl_->context, cg_rect(area));
}

Size Surface::measure(std::u16string_view text, Style style, std::span<int> widths) const {
    @autoreleasepool {
        Line shaped(text, style);
        for (std::size_t i = 0; i < widths.size() && i < text.size(); ++i)
            widths[i] = int(std::ceil(CTLineGetOffsetForStringIndex(shaped.line, i + 1, nullptr)));
        return shaped.size;
    }
}

void Surface::text(std::span<const Rect> clip, int x, int y, std::u16string_view text,
                   Color ink, Color background, bool opaque, Style style) {
    if (clip.empty() || text.empty()) return;
    @autoreleasepool {
        auto context = impl_->context;
        Line shaped(text, style);
        CGContextSaveGState(context);
        CGContextBeginPath(context);
        for (auto r : clip) CGContextAddRect(context, cg_rect(r));
        CGContextClip(context);
        if (opaque) {
            set_color(context, background);
            CGContextFillRect(context, CGRectMake(x, y, shaped.size.width, shaped.size.height));
        }
        set_color(context, ink);
        CGContextSetShouldAntialias(context, true);
        CGContextSetTextMatrix(context, CGAffineTransformMakeScale(1, -1));
        CGContextSetTextPosition(context, x, y + shaped.ascent);
        CTLineDraw(shaped.line, context);
        if (style.strike) CGContextFillRect(context, CGRectMake(x, y + shaped.ascent * .6, shaped.size.width, 1));
        CGContextRestoreGState(context);
    }
}

void Surface::present() {
    if (!impl_->view) return;
    @autoreleasepool {
        auto snapshot = CGBitmapContextCreateImage(impl_->context);
        if (!snapshot) throw std::runtime_error("CoreGraphics snapshot failed");
        impl_->view.image = [[NSImage alloc] initWithCGImage:snapshot size:impl_->view.bounds.size];
        CGImageRelease(snapshot);
        check_hidden(impl_->panel);
    }
}

} // namespace transmute::win64::offscreen
