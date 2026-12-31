#include "win64/gui/offscreen.hpp"
#include "win64/gui/fonts.hpp"
#include "win64/gui/glyphs.hpp"
#include "win64/gui/presentation.hpp"

#import <AppKit/AppKit.h>
#import <CoreText/CoreText.h>
#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <pthread.h>
#include <stdexcept>
#include <string>

#include "win64/gui/core_graphics.hpp"
#include "win64/gui/core_text.hpp"
#include "win64/gui/image_io.hpp"
#include "win64/runtime/foundation.hpp"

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
    NSApplication* app = [TM_CLASS(AppKit, NSApplication) sharedApplication];
    // On a busy machine macOS can refuse the request for a while. The first
    // attempt normally succeeds; no window is ever created without the policy.
    const auto start = CFAbsoluteTimeGetCurrent();
    unsigned refused = 0;
    while (app.activationPolicy != NSApplicationActivationPolicyAccessory &&
           ![app setActivationPolicy:NSApplicationActivationPolicyAccessory]) {
        ++refused;
        const auto waited = CFAbsoluteTimeGetCurrent() - start;
        if (waited > 5)
            throw std::runtime_error("AppKit accessory activation policy unavailable: refused " +
                std::to_string(refused) + " times in " + std::to_string(int(waited * 1000)) + " ms, policy " +
                std::to_string(long(app.activationPolicy)));
        [TM_CLASS(Foundation, NSThread) sleepForTimeInterval:0.02];
    }
    // Even a guest ShowWindow call only changes Win32 state. The panel
    // stays unordered, non-activating and outside the desktop bounds.
    NSPanel* panel = [[TM_CLASS(AppKit, NSPanel) alloc] initWithContentRect:NSMakeRect(-32768, -32768, width, height)
                  styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                  backing:NSBackingStoreBuffered defer:YES];
    panel.releasedWhenClosed = NO;
    panel.excludedFromWindowsMenu = YES;
    panel.restorable = NO;
    panel.ignoresMouseEvents = YES;
    return panel;
}

} // namespace

const void* copy_font(Style style) {
    const auto face = fonts::realize(style);
    CFRetain(face->font);
    return face->font;
}

Metrics metrics(Style style) {
    const auto face = fonts::realize(style);
    return {face->ascent, face->descent, face->external, face->em, face->average, face->widest};
}

bool main_thread() { return pthread_main_np() != 0; }

void signal() {
    @autoreleasepool {
        auto event = [TM_CLASS(AppKit, NSEvent) otherEventWithType:NSEventTypeApplicationDefined location:NSMakePoint(0, 0)
                     modifierFlags:0 timestamp:0 windowNumber:0 context:nil subtype:wake_tag data1:0 data2:0];
        [TM_SYMBOL(AppKit, NSApp) postEvent:event atStart:NO];
    }
}

unsigned receive(bool wait, unsigned timeout_ms) {
    @autoreleasepool {
        unsigned count = 0;
        // Only wakeups for the private queue. Never dispatch desktop input,
        // activate the app, or run the application-wide event loop.
        NSDate* deadline = timeout_ms == ~0u ? [TM_CLASS(Foundation, NSDate) distantFuture] :
            [TM_CLASS(Foundation, NSDate) dateWithTimeIntervalSinceNow:timeout_ms / 1000.0];
        for (;;) {
            auto event = [TM_SYMBOL(AppKit, NSApp) nextEventMatchingMask:NSEventMaskApplicationDefined
                           untilDate:wait ? deadline : [TM_CLASS(Foundation, NSDate) distantPast]
                           inMode:NSDefaultRunLoopMode dequeue:YES];
            if (!event) return count;
            if (event.subtype == wake_tag) ++count;
            wait = false;
        }
    }
}

// AppKit objects belong to the host main thread. A guest window owned by
// another guest thread is backed by CoreGraphics alone: it never has a
// panel or view, so its owner can draw, resize and destroy it in place.
// A view-backed surface touched from another thread (a cross-thread
// SetParent or the last reference dropped elsewhere) leaves AppKit alone
// and, when it dies, hands its objects to the main queue asynchronously.
// Nothing here ever waits for the main thread, which may itself be a guest
// thread blocked in SendMessage.
struct Surface::Impl {
    NSPanel* panel{};
    NSImageView* view{};
    CGContextRef context{};
    bool child{};
    std::uint64_t revision{};

    ~Impl() {
        if (context) CGContextRelease(context);
        if (!view && !panel) return;
        if (!main_thread()) {
            NSImageView* detached = view;
            NSPanel* owner = panel;
            view = nil;
            panel = nil;
            dispatch_async(dispatch_get_main_queue(), ^{
                @autoreleasepool {
                    [detached removeFromSuperview];
                    (void)owner;
                }
            });
            return;
        }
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
        if (bitmap_only || !main_thread() || (parent && !parent->impl_->view)) {
            reframe(0, 0, width, height);
            return;
        }
        if (parent) {
            impl_->view = [TM_CLASS(AppKit, NSImageView) new];
            impl_->child = true;
            auto view = parent->impl_->view;
            impl_->panel = parent->impl_->panel;
            impl_->view.autoresizingMask = view.isFlipped ? NSViewMaxYMargin : NSViewMinYMargin;
            [view addSubview:impl_->view];
        } else {
            auto panel = hidden_panel(width, height);
            impl_->panel = panel;
            impl_->view = [TM_CLASS(AppKit, NSImageView) new];
            panel.contentView = impl_->view;
        }
        check_hidden(impl_->panel);
        reframe(x, y, width, height);
    }
}

bool Surface::appkit() const { return impl_->view != nil; }

void Surface::reparent(Surface* parent, int x, int y) {
    @autoreleasepool {
        if (!impl_->view || !main_thread() || (parent && !parent->impl_->view)) {
            // CoreGraphics only: the pixels keep their size; there is no
            // view hierarchy to move. A view-backed surface keeps its
            // (always hidden) AppKit placement until the main thread next
            // reparents it.
            const auto size = area();
            if (!impl_->view) impl_->child = parent != nullptr;
            reframe(x, y, size.right, size.bottom);
            return;
        }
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
        if (!impl_->view || !main_thread()) {
            // Only the backing bitmap changes off the main thread.
        } else if (impl_->child) {
            auto parent = impl_->view.superview;
            const auto top = parent.isFlipped ? y : parent.bounds.size.height - double(y) - height;
            impl_->view.frame = NSMakeRect(x, top, width, height);
        } else if (impl_->panel) {
            [impl_->panel setContentSize:NSMakeSize(width, height)];
        }
        if (impl_->panel && main_thread()) check_hidden(impl_->panel);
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

std::uint64_t Surface::revision() const { return impl_->revision; }

void Surface::read_rgba(Rect r, std::span<std::byte> out, std::size_t stride) const {
    const auto limit = area();
    if (r.empty() || r.left < 0 || r.top < 0 || r.right > limit.right || r.bottom > limit.bottom)
        throw std::logic_error("invalid presentation region");
    const auto row = std::size_t(r.right-r.left)*4;
    if (stride < row || out.size() < row || std::size_t(r.bottom-r.top-1) > (out.size()-row)/stride)
        throw std::logic_error("short presentation destination");
    const auto* data = static_cast<const std::byte*>(CGBitmapContextGetData(impl_->context));
    const auto pitch = CGBitmapContextGetBytesPerRow(impl_->context);
    for (auto y=r.top; y<r.bottom; ++y)
        std::memcpy(out.data() + (y-r.top)*stride, data + y*pitch + 4*r.left, row);
}

void Surface::write(Rect r, std::span<const Color> pixels) {
    check_bulk(r, area(), pixels.size());
    ++impl_->revision;
    auto* data = static_cast<std::uint8_t*>(CGBitmapContextGetData(impl_->context));
    const auto stride = CGBitmapContextGetBytesPerRow(impl_->context);
    // Darwin is little-endian. Force opaque alpha in one packed store
    // per pixel. memcpy also handles byte-backed presentation frames.
    const auto* in = std::as_bytes(pixels).data();
    const auto row = std::size_t(r.right-r.left)*sizeof(Color);
    const auto bytes = row == stride ? pixels.size_bytes() : row;
    for (std::size_t offset = 0, y = r.top; offset < pixels.size_bytes(); offset += bytes, ++y) {
        auto* out = data + y*stride + r.left*4;
        for (std::size_t i = 0; i < bytes; i += sizeof(Color)) {
            Color c;
            std::memcpy(&c, in + offset + i, sizeof c);
            c |= 0xff000000u;
            std::memcpy(out + i, &c, sizeof c);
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
    ++impl_->revision;
    set_color(impl_->context, color);
    CGContextFillRect(impl_->context, cg_rect(area));
}

Size Surface::measure(std::u16string_view text, Style style, std::span<int> widths) const {
    const auto shaped = fonts::layout(text, style);
    int pen = 0;
    for (std::size_t i = 0; i < widths.size() && i < text.size(); ++i) widths[i] = pen += shaped.advances[i];
    return {shaped.width, shaped.height};
}

void Surface::draw(std::span<const Rect> clip, double x, double y, const fonts::Layout& layout, Color ink,
                   const Color* background, const Style& style, const Turn& turn) {
    if (clip.empty() || (layout.glyphs.empty() && !layout.width)) return;
    ++impl_->revision;
    const auto& face = *layout.face;
    @autoreleasepool {
        auto context = impl_->context;
        CGContextSaveGState(context);
        CGContextBeginPath(context);
        for (auto r : clip) CGContextAddRect(context, cg_rect(r));
        CGContextClip(context);
        CGContextTranslateCTM(context, x, y);
        if (turn != Turn{}) CGContextConcatCTM(context, CGAffineTransformMake(turn.a, turn.b, turn.c, turn.d, 0, 0));
        if (background) {
            set_color(context, *background);
            CGContextFillRect(context, CGRectMake(0, -face.ascent, layout.width, face.ascent + face.descent));
        }
        set_color(context, ink);
        CGContextSetShouldAntialias(context, !style.aliased);
        CGContextSetTextMatrix(context, CGAffineTransformMakeScale(1, -1));
        std::vector<CGGlyph> ids;
        std::vector<CGPoint> at;
        const int strokes = face.embolden ? 1 + std::max(1, face.em / 40) : 1;
        for (std::size_t i = 0; i < layout.glyphs.size();) {
            const auto font = layout.glyphs[i].font;
            ids.clear();
            at.clear();
            for (; i < layout.glyphs.size() && layout.glyphs[i].font == font; ++i) {
                ids.push_back(layout.glyphs[i].id);
                at.push_back(CGPointMake(layout.glyphs[i].x, -layout.glyphs[i].y));
            }
            for (int n = 0; n < strokes; ++n) {
                if (n) for (auto& p : at) p.x += 1;
                CTFontDrawGlyphs(static_cast<CTFontRef>(font), ids.data(), at.data(), ids.size(), context);
            }
        }
        const auto font = static_cast<CTFontRef>(face.font);
        const auto rule = [&](double middle, double thickness) {
            thickness = std::max(1., std::round(thickness));
            CGContextFillRect(context, CGRectMake(0, std::round(-middle - thickness / 2), layout.width, thickness));
        };
        if (style.underline) rule(std::min(-1., double(CTFontGetUnderlinePosition(font))), CTFontGetUnderlineThickness(font));
        if (style.strike) rule(CTFontGetXHeight(font) / 2, CTFontGetUnderlineThickness(font));
        CGContextRestoreGState(context);
    }
}

void Surface::text(std::span<const Rect> clip, int x, int y, std::u16string_view text,
                   Color ink, Color background, bool opaque, Style style) {
    if (clip.empty() || text.empty()) return;
    const auto shaped = fonts::layout(text, style);
    draw(clip, x, y + shaped.face->ascent, shaped, ink, opaque ? &background : nullptr, style);
}

void Surface::present() {
    ++impl_->revision;
    if (!impl_->view || !main_thread()) return;
    @autoreleasepool {
        auto snapshot = CGBitmapContextCreateImage(impl_->context);
        if (!snapshot) throw std::runtime_error("CoreGraphics snapshot failed");
        impl_->view.image = [[TM_CLASS(AppKit, NSImage) alloc] initWithCGImage:snapshot size:impl_->view.bounds.size];
        CGImageRelease(snapshot);
        check_hidden(impl_->panel);
    }
}

} // namespace transmute::win64::offscreen

// This view belongs only to the explicitly requested mirror. All original
// guest panels remain hidden, with the same invariant checks used by tests.
using GuestInput = transmute::win64::presentation::Input;
using InputKind = transmute::win64::presentation::Kind;

@interface TMGuestCanvas : NSObject <NSWindowDelegate> {
@public
    __weak NSImageView* view;
    std::uint64_t guest;
    unsigned pixel_width, pixel_height;
    std::vector<GuestInput> pending;
    NSEventModifierFlags held;
    bool pointer_hidden;
}
@end

@implementation TMGuestCanvas
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)mouseDownCanMoveWindow { return NO; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { (void)event; return YES; }
- (BOOL)needsPanelToBecomeKey { return YES; }
- (BOOL)windowShouldClose:(NSWindow*)sender {
    (void)sender;
    pending.push_back({guest, InputKind::Close});
    return NO; // Only the guest window procedure decides whether to close.
}
// Only over this view, and only while the guest hides its own.
- (void)resetCursorRects {
    if (!pointer_hidden) return;
    static NSCursor* const none = [[TM_CLASS(AppKit, NSCursor) alloc] initWithImage:[[TM_CLASS(AppKit, NSImage) alloc] initWithSize:NSMakeSize(1, 1)] hotSpot:NSMakePoint(0, 0)];
    [view addCursorRect:view.bounds cursor:none];
}
- (void)pointer:(NSEvent*)event action:(InputKind)kind {
    const auto size = view.bounds.size;
    if (size.width <= 0 || size.height <= 0) return;
    auto point = [view convertPoint:event.locationInWindow fromView:nil];
    if (!view.isFlipped) point.y = size.height - point.y;
    auto coordinate = [](CGFloat v) { return int(std::clamp(std::floor(v), -32768., 32767.)); };
    unsigned flags = (event.modifierFlags & NSEventModifierFlagShift ? 4u : 0u) |
                     (event.modifierFlags & NSEventModifierFlagControl ? 8u : 0u);
    const auto button = kind == InputKind::Down || kind == InputKind::Up ? unsigned(event.buttonNumber) : 0u;
    GuestInput input{guest, kind, coordinate(point.x*pixel_width/size.width),
                     coordinate(point.y*pixel_height/size.height), button, flags};
    if (kind == InputKind::Move) {
        input.dx = coordinate(std::round(event.deltaX*pixel_width/size.width));
        input.dy = coordinate(std::round(event.deltaY*pixel_height/size.height));
    }
    if (kind == InputKind::Wheel) {
        const double scale = event.hasPreciseScrollingDeltas ? 3. : 120.;
        auto scroll = [&](InputKind axis, double amount) {
            input.kind = axis;
            input.delta = int(std::clamp(std::round(scale*amount), -32768., 32767.));
            if (input.delta) pending.push_back(input);
        };
        scroll(InputKind::Wheel, event.scrollingDeltaY);
        scroll(InputKind::HorizontalWheel, -event.scrollingDeltaX);
    } else pending.push_back(input);
}
- (void)mouseDown:(NSEvent*)event {
    [view.window makeFirstResponder:view];
    [self pointer:event action:InputKind::Down];
}
- (void)rightMouseDown:(NSEvent*)event { [self pointer:event action:InputKind::Down]; }
- (void)otherMouseDown:(NSEvent*)event { [self pointer:event action:InputKind::Down]; }
- (void)mouseUp:(NSEvent*)event { [self pointer:event action:InputKind::Up]; }
- (void)rightMouseUp:(NSEvent*)event { [self pointer:event action:InputKind::Up]; }
- (void)otherMouseUp:(NSEvent*)event { [self pointer:event action:InputKind::Up]; }
- (void)mouseMoved:(NSEvent*)event { [self pointer:event action:InputKind::Move]; }
- (void)mouseDragged:(NSEvent*)event { [self pointer:event action:InputKind::Move]; }
- (void)rightMouseDragged:(NSEvent*)event { [self pointer:event action:InputKind::Move]; }
- (void)otherMouseDragged:(NSEvent*)event { [self pointer:event action:InputKind::Move]; }
- (void)scrollWheel:(NSEvent*)event { [self pointer:event action:InputKind::Wheel]; }

- (void)modifiers:(NSEventModifierFlags)flags {
    auto changed = held ^ flags;
    auto send = [&](NSEventModifierFlags mask, unsigned key) {
        if (changed & mask)
            pending.push_back({guest, flags & mask ? InputKind::KeyDown : InputKind::KeyUp, 0, 0, key});
    };
    send(NSEventModifierFlagShift, 0x10);
    send(NSEventModifierFlagControl, 0x11);
    send(NSEventModifierFlagOption, 0x12);
    send(NSEventModifierFlagCapsLock, 0x14);
    held = flags;
}
- (void)windowDidResignKey:(NSNotification*)note { (void)note; [self modifiers:0]; }
- (void)flagsChanged:(NSEvent*)event { [self modifiers:event.modifierFlags]; }
- (void)keyboard:(NSEvent*)event down:(BOOL)down {
    if (event.modifierFlags & NSEventModifierFlagCommand) return;
    [self modifiers:event.modifierFlags];
    NSString* base = event.charactersIgnoringModifiers;
    NSString* actual = event.characters;
    const auto ch = base.length ? [base characterAtIndex:0] : 0;
    unsigned key{};
    if (ch >= 'a' && ch <= 'z') key = ch - 'a' + 'A';
    else if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) key = ch;
    else if (ch >= NSF1FunctionKey && ch <= NSF24FunctionKey) key = 0x70 + ch - NSF1FunctionKey;
    else {
        constexpr std::u16string_view plain = u";=,-./`[\\]'";
        constexpr std::u16string_view shift = u":+<_>?~{|}\"";
        constexpr unsigned codes[]{0xba,0xbb,0xbc,0xbd,0xbe,0xbf,0xc0,0xdb,0xdc,0xdd,0xde};
        auto index = plain.find(char16_t(ch));
        if (index == plain.npos) index = shift.find(char16_t(ch));
        if (index != plain.npos) key = codes[index];
        else switch (ch) {
        case NSBackspaceCharacter: case NSDeleteCharacter: key = 8; break;
        case NSTabCharacter: case NSBackTabCharacter: key = 9; break;
        case NSCarriageReturnCharacter: case NSEnterCharacter: key = 13; break;
        case 27: case 32: key = ch; break;
        case NSPageUpFunctionKey: key = 0x21; break;
        case NSPageDownFunctionKey: key = 0x22; break;
        case NSEndFunctionKey: key = 0x23; break;
        case NSHomeFunctionKey: key = 0x24; break;
        case NSLeftArrowFunctionKey: key = 0x25; break;
        case NSUpArrowFunctionKey: key = 0x26; break;
        case NSRightArrowFunctionKey: key = 0x27; break;
        case NSDownArrowFunctionKey: key = 0x28; break;
        case NSInsertFunctionKey: key = 0x2d; break;
        case NSDeleteFunctionKey: key = 0x2e; break;
        default: break;
        }
    }
    const auto first = actual.length ? [actual characterAtIndex:0] : 0;
    if (!key || (first >= 128 && first < 0xf700)) {
        if (down && !(first >= 0xf700 && first <= 0xf8ff))
            for (NSUInteger i=0; i<actual.length; ++i)
                pending.push_back({guest, InputKind::Character, 0, 0, [actual characterAtIndex:i]});
        return;
    }
    pending.push_back({guest, down ? InputKind::KeyDown : InputKind::KeyUp, 0, 0, key, 0, 0,
                       bool(down && event.isARepeat)});
}
- (void)keyDown:(NSEvent*)event { [self keyboard:event down:YES]; }
- (void)keyUp:(NSEvent*)event { [self keyboard:event down:NO]; }
@end

namespace transmute::win64::presentation {
namespace {
std::uint64_t orders{};

// A compiled NSImageView subclass would require its superclass and
// metaclass before main. Install just the responder overrides on first
// presentation. AppKit supplies each method encoding; Clang supplies the
// typed block trampolines. The view owns the delegate, which holds it weakly.
const char canvas_key{};
TMGuestCanvas* delegate(NSImageView* view) {
    return objc_getAssociatedObject(view, &canvas_key);
}

Class canvas_class() {
    static Class const type = []() -> Class {
        Class base = TM_CLASS(AppKit, NSImageView);
        Class result = objc_allocateClassPair(base, "TMGuestImageView", 0);
        if (!result) throw std::runtime_error("cannot create AppKit mirror class");
        auto override_method = [&](SEL selector, id body) {
            Method method = class_getInstanceMethod(base, selector);
            if (!method || !class_addMethod(result, selector, imp_implementationWithBlock(body),
                                            method_getTypeEncoding(method)))
                throw std::runtime_error("cannot install AppKit mirror method");
        };
        override_method(@selector(acceptsFirstResponder), ^BOOL(NSImageView* v) { return [delegate(v) acceptsFirstResponder]; });
        override_method(@selector(mouseDownCanMoveWindow), ^BOOL(NSImageView* v) { return [delegate(v) mouseDownCanMoveWindow]; });
        override_method(@selector(needsPanelToBecomeKey), ^BOOL(NSImageView* v) { return [delegate(v) needsPanelToBecomeKey]; });
        override_method(@selector(acceptsFirstMouse:), ^BOOL(NSImageView* v, NSEvent* e) { return [delegate(v) acceptsFirstMouse:e]; });
        override_method(@selector(resetCursorRects), ^(NSImageView* v) { [delegate(v) resetCursorRects]; });
#define TM_EVENT(method) override_method(@selector(method:), ^(NSImageView* v, NSEvent* e) { [delegate(v) method:e]; })
        TM_EVENT(mouseDown);
        TM_EVENT(rightMouseDown);
        TM_EVENT(otherMouseDown);
        TM_EVENT(mouseUp);
        TM_EVENT(rightMouseUp);
        TM_EVENT(otherMouseUp);
        TM_EVENT(mouseMoved);
        TM_EVENT(mouseDragged);
        TM_EVENT(rightMouseDragged);
        TM_EVENT(otherMouseDragged);
        TM_EVENT(scrollWheel);
        TM_EVENT(flagsChanged);
        TM_EVENT(keyDown);
        TM_EVENT(keyUp);
#undef TM_EVENT
        objc_registerClassPair(result);
        return result;
    }();
    return type;
}

class NativePanel final : public Endpoint {
    NSPanel* panel_{};
    TMGuestCanvas* canvas_{};
    NSImageView* view_{};

    // Diagnostics: TRANSMUTE_CAPTURE_DIR keeps the last picture of each window
    // as PPM. macOS needs no screen recording permission for that.
    static void capture(const Frame& frame) {
        static const char* dir = std::getenv("TRANSMUTE_CAPTURE_DIR");
        if (!dir || !*dir) return;
        const auto path = std::string(dir) + "/window-" + std::to_string(frame.window) + ".ppm";
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << "P6\n" << frame.width << ' ' << frame.height << "\n255\n";
        std::string pixels;
        pixels.reserve(frame.rgba.size() / 4 * 3);
        for (std::size_t i = 0; i < frame.rgba.size(); i += 4)
            pixels.append(reinterpret_cast<const char*>(frame.rgba.data()) + i, 3);
        out << pixels;
    }
    void create_panel() {
        // Do not call NSApplication.run or activate the hosting process.
        // A click in this specific panel may request keyboard focus.
        panel_ = [[TM_CLASS(AppKit, NSPanel) alloc] initWithContentRect:NSMakeRect(0,0,1,1)
                  styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                            NSWindowStyleMaskNonactivatingPanel
                  backing:NSBackingStoreBuffered defer:YES];
        if (!panel_) throw std::runtime_error("AppKit mirror unavailable");
        panel_.releasedWhenClosed = NO;
        panel_.excludedFromWindowsMenu = YES;
        panel_.restorable = NO;
        panel_.hidesOnDeactivate = NO;
        panel_.floatingPanel = NO;
        panel_.becomesKeyOnlyIfNeeded = YES;
        panel_.acceptsMouseMovedEvents = YES;
        panel_.animationBehavior = NSWindowAnimationBehaviorNone;
        canvas_ = [TMGuestCanvas new];
        view_ = [canvas_class() new];
        canvas_->view = view_;
        objc_setAssociatedObject(view_, &canvas_key, canvas_, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        view_.imageScaling = NSImageScaleAxesIndependently;
        view_.imageFrameStyle = NSImageFrameNone;
        panel_.contentView = view_;
        panel_.delegate = canvas_;
    }

public:
    ~NativePanel() override {
        @autoreleasepool {
            panel_.delegate = nil;
            [panel_ orderOut:nil];
            [panel_ close];
        }
    }
    void publish(Frame frame) override {
        @autoreleasepool {
            if (!frame.window) {
                [panel_ orderOut:nil];
                if (canvas_) {
                    canvas_->pending.clear();
                    canvas_->guest = 0;
                    view_.image = nil;
                }
                return;
            }
            if (!frame.width || !frame.height || frame.rgba.size()!=std::size_t(frame.width)*frame.height*4)
                throw std::runtime_error("invalid AppKit mirror frame");
            if (!panel_) create_panel();
            if (canvas_->guest != frame.window || canvas_->pixel_width != frame.width ||
                canvas_->pixel_height != frame.height) {
                canvas_->pending.clear();
                canvas_->guest = frame.window;
                canvas_->pixel_width = frame.width;
                canvas_->pixel_height = frame.height;
                const auto available = [TM_CLASS(AppKit, NSScreen) mainScreen].visibleFrame.size;
                const auto scale = std::min({1., .9*available.width/frame.width, .85*available.height/frame.height});
                [panel_ setContentSize:NSMakeSize(std::max(1., frame.width*scale),
                                                 std::max(1., frame.height*scale))];
                if (!panel_.isVisible) [panel_ center];
            }
            if (std::exchange(canvas_->pointer_hidden, !frame.pointer) == frame.pointer)
                [panel_ invalidateCursorRectsForView:view_];
            NSString* title = [[TM_CLASS(Foundation, NSString) alloc]
                initWithCharacters:reinterpret_cast<const unichar*>(frame.title.data()) length:frame.title.size()];
            panel_.title = title.length ? [TM_STRING("Transmute \u2014 ") stringByAppendingString:title] : TM_STRING("Transmute");
            capture(frame);
            // The producer can reuse its frame after this transaction.
            NSData* data = [TM_CLASS(Foundation, NSData) dataWithBytes:frame.rgba.data() length:frame.rgba.size()];
            auto provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
            auto space = CGColorSpaceCreateDeviceRGB();
            auto flags = CGBitmapInfo(kCGImageAlphaPremultipliedLast) | CGBitmapInfo(kCGBitmapByteOrder32Big);
            auto snapshot = CGImageCreate(frame.width, frame.height, 8, 32, 4*frame.width, space, flags,
                                          provider, nullptr, false, kCGRenderingIntentDefault);
            CGColorSpaceRelease(space);
            CGDataProviderRelease(provider);
            if (!snapshot) throw std::runtime_error("AppKit mirror snapshot failed");
            view_.image = [[TM_CLASS(AppKit, NSImage) alloc] initWithCGImage:snapshot size:view_.bounds.size];
            CGImageRelease(snapshot);
            if (!panel_.isVisible) {
                ++orders;
                [panel_ orderFront:nil];
            }
            [panel_ displayIfNeeded];
        }
    }

    unsigned receive(bool wait, unsigned timeout, std::vector<Input>& inputs) override {
        if (!panel_ || !panel_.isVisible) return offscreen::receive(wait, timeout);
        @autoreleasepool {
            NSDate* deadline = timeout == ~0u ? [TM_CLASS(Foundation, NSDate) distantFuture] :
                [TM_CLASS(Foundation, NSDate) dateWithTimeIntervalSinceNow:timeout/1000.];
            unsigned count{};
            // Receive events only from this process. Never use global event
            // monitors or send Cocoa events to any other window.
            for (unsigned i=0; i<64 && canvas_->pending.empty(); ++i) {
                auto event = [TM_SYMBOL(AppKit, NSApp) nextEventMatchingMask:NSEventMaskAny
                              untilDate:wait ? deadline : [TM_CLASS(Foundation, NSDate) distantPast]
                              inMode:NSDefaultRunLoopMode dequeue:YES];
                if (!event) break;
                if (event.type == NSEventTypeApplicationDefined) ++count;
                else if (event.window == panel_) {
                    [panel_ sendEvent:event];
                    ++count;
                }
                wait = false;
            }
            inputs.swap(canvas_->pending);
            return count;
        }
    }
};
} // namespace

std::shared_ptr<Endpoint> native_panel() { return std::make_shared<NativePanel>(); }
std::uint64_t panel_orders() { return orders; }

} // namespace transmute::win64::presentation
