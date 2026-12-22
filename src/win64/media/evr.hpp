#pragma once

#include "win64/media/mf_display.hpp"
#include "win64/media/raster.hpp"

#include <functional>
#include <vector>

// The parts of the enhanced video renderer that programs can replace or use
// on their own: the mixer, which is a transform that composes pictures on
// Direct3D 9 surfaces, the presenter, which shows what a mixer makes when its
// time comes, and the host that joins the two.
namespace transmute::win64::media::mf {

constexpr Guid iid_video_presenter = guid(0x29aff080, 0x182a, 0x4a5d, {0xaf, 0x3b, 0x44, 0x8f, 0x3a, 0x63, 0x46, 0xcb});
constexpr Guid iid_video_device_id = guid(0xa38d9567, 0x5a9c, 0x4f3c, {0xb2, 0x93, 0x8e, 0xb4, 0x15, 0xb2, 0x79, 0xba});
constexpr Guid iid_service_lookup = guid(0xfa993889, 0x4383, 0x415a, {0xa9, 0x30, 0xdd, 0x47, 0x2a, 0x8c, 0xf6, 0xf7});
constexpr Guid iid_service_client = guid(0xfa99388a, 0x4383, 0x415a, {0xa9, 0x30, 0xdd, 0x47, 0x2a, 0x8c, 0xf6, 0xf7});
constexpr Guid iid_desired_sample = guid(0x56c294d0, 0x753e, 0x4260, {0x8d, 0x61, 0xa3, 0xd8, 0x82, 0x0b, 0x1d, 0x54});
constexpr Guid iid_position_mapper = guid(0x1f6a9f17, 0xe70b, 0x4e24, {0x8a, 0xe4, 0x0b, 0x2c, 0x3b, 0xa7, 0xa4, 0xae});
constexpr Guid iid_events = guid(0x56a868a2, 0x0ad4, 0x11ce, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}); // IMediaEventSink
constexpr Guid iid_manager9 = guid(0xa0cade0f, 0x06d5, 0x4cf4, {0xa1, 0xc7, 0xf3, 0xcd, 0xd7, 0x25, 0xaa, 0x75});
constexpr Guid iid_device9 = guid(0xd0223b96, 0xbf7a, 0x43fd, {0x92, 0xbd, 0xa4, 0x3b, 0x0d, 0x82, 0xb9, 0xeb});
constexpr Guid iid_surface9 = guid(0x0cfbaf3a, 0x9ff6, 0x429a, {0x99, 0xb3, 0xa2, 0x79, 0x6a, 0xf8, 0xb8, 0x9b});
constexpr Guid service_buffer = guid(0xa562248c, 0x9ac6, 0x4ffc, {0x9f, 0xba, 0x3a, 0xf8, 0xf8, 0xad, 0x1a, 0x4d});
constexpr Guid service_acceleration = guid(0xefef5175, 0x5c7d, 0x4ce2, {0xbb, 0xbd, 0x34, 0xff, 0x8b, 0xca, 0x65, 0x54});
constexpr Guid zoom_rect = guid(0x7aaa1638, 0x1b7f, 0x4c93, {0xbd, 0x89, 0x5b, 0x9c, 0x9f, 0xb6, 0xfc, 0xf0});

// Events of the mixer and the presenter to their host.
enum : Dword { ec_complete = 1, ec_step_complete = 0x24, ec_sample_needed = 0x20 };
// MFVP_MESSAGE_TYPE
enum : Dword { mfvp_flush, mfvp_new_type, mfvp_input, mfvp_begin, mfvp_end, mfvp_end_of_stream, mfvp_step, mfvp_cancel_step };

// ---- Direct3D surfaces -------------------------------------------------

struct Surface {
    Plane plane; // rows top first
    std::vector<Byte> bytes;
};
// The surface under the first buffer of a sample, or null.
Ptr surface_of(Context& x, Va sample);
// The format and size of a surface, without its pixels.
std::optional<Plane> surface_layout(Context& x, Va surface);
// Surfaces that cannot be locked go through one in system memory.
Dword load_surface(Context& x, Va surface, Surface& out);
Dword store_surface(Context& x, Va surface, const Surface& in);
// What MFCreateVideoSampleFromSurface makes. The surface may be null.
Ptr make_surface_sample(Context& x, Va surface);

// ---- Pictures of a type ------------------------------------------------

// The part of the frames of a media type that is shown, in pixels, and the
// ratio of its sides on a screen in lowest terms.
struct Shown {
    Box part;
    Dword across{}, down{};
};
Shown shown_of(const Items& type);

// Asks IMFTopologyServiceLookup for one object. Null when there is none.
Ptr look_up(Context& x, Va lookup, const Guid& service, const Guid& interface);

// ---- The mixer ---------------------------------------------------------

std::shared_ptr<Object> make_mixer(Context& x);
// A picture from a mixer made here, without a surface in between: from what
// it has for a repeated one, or else from its next sample.
Dword mix_picture(Context& x, Va mixer, bool again, Long width, Long height, Picture& out, std::optional<Time>& time);
bool is_own_mixer(Context& x, Va mixer);

// ---- The presenter -----------------------------------------------------

Dword make_presenter(Context& x, std::shared_ptr<Object>& out);

// ---- The host ----------------------------------------------------------

struct HostSide;
// Joins a mixer and a presenter for a renderer. The renderer calls the parts
// through it and gets their events. What the parts keep of it is an object of
// its own, so that they do not keep the renderer.
struct EvrHost {
    virtual ~EvrHost() = default;
    Ptr mixer, presenter;
    bool joined() const { return bool(presenter); }

    virtual void host_event(Context& x, Dword code, Va first, Va second) = 0;
    virtual std::optional<Time> host_time(Context& x) = 0; // nothing without a clock
    virtual ClockState host_state() const = 0;

    // Null stands for a part made here. `self` is the renderer.
    Dword join(Context& x, const std::shared_ptr<Object>& self, Va mixer, Va presenter);
    void leave(Context& x);
    Dword set_type(Context& x, Dword stream, const Items* type);
    // Hands over a sample. Waits while the mixer has one and `on` says so.
    Dword feed(Context& x, Dword stream, Va sample, const std::function<bool()>& on);
    // To the presenter, and what belongs to it to the mixer.
    Dword message(Context& x, Dword what, Va data = 0);
    void clock_start(Context& x, Time offset);
    void clock_stop(Context& x);
    void clock_pause(Context& x);
    void clock_restart(Context& x);
    void clock_rate(Context& x, float rate);
    // A service of the presenter or of the mixer.
    Dword service(Context& x, const Guid& service, const Guid& interface, Va out);

    Va LookupService(Context& x); // of the renderer: only while the parts are set up
private:
    std::shared_ptr<HostSide> side_;
    void clock_changed(Context& x, unsigned slot, std::initializer_list<Va> args);
};
extern const Interface service_lookup_type;

} // namespace transmute::win64::media::mf
