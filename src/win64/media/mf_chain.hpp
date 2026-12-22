#pragma once

#include "win64/media/mf.hpp"

// Transforms one after the other, as the source reader, the sink writer and
// topologies use them. All are called through their guest interfaces.
namespace transmute::win64::media::mf {

constexpr Dword e_no_codec = mf_error(0x5212); // MF_E_TOPO_CODEC_NOT_FOUND

// Direct3D for the transforms that want it: an IDirect3DDeviceManager9 or an
// IMFDXGIDeviceManager.
struct Device {
    Ptr manager;
    bool d3d9{};
    std::optional<Dword> bind_flags; // of the Direct3D 11 textures
};

// Keeps others out while transforms and sources are called, which happens
// without the lock.
class Gate {
    Va open_{}; // an event that is set while no one is inside
public:
    void make(Context& x) { open_ = x.make_event(false, true); }
    void close(Context& x) { x.close(std::exchange(open_, 0)); }
    template<class F> auto alone(Context& x, F&& body) {
        x.wait(open_, ~0u);
        const auto result = body();
        x.set_event(open_);
        return result;
    }
};

struct Stage {
    Ptr transform;
    Guid category{};
    bool hidden{};  // the program cannot ask for it
    Items in, out;  // the types that were set
    Items wanted;   // what its output type is made from, for converters
    bool adapts{};  // it is a converter whose output follows its input
    Ptr pictures;   // what allocates its output on the device
};

class Chain {
public:
    std::vector<Stage> stages;
    bool changed{}; // the last output type is another than before
    const Device* device{}; // where the pictures that come out are

    // Sends a sample through all stages; what comes out is added to `out`.
    Dword push(Context& x, Va sample, std::deque<Ptr>& out) { return push(x, 0, sample, out); }
    Dword drain(Context& x, std::deque<Ptr>& out);
    void message(Context& x, Dword what, Va data = 0);
    void flush(Context& x) { message(x, 0); }
    // The type of what comes out, or null without stages.
    const Items* type() const { return stages.empty() ? nullptr : &stages.back().out; }
private:
    Dword push(Context& x, std::size_t k, Va sample, std::deque<Ptr>& out);
    Dword pull(Context& x, std::size_t k, std::deque<Ptr>& out);
    Dword change(Context& x, std::size_t k);
    Ptr device_picture(Context& x, Stage& stage);
};

// Messages (MFT_MESSAGE_TYPE).
enum : Dword { message_flush, message_drain, message_manager, message_begin = 0x10000000, message_end, message_end_of_stream, message_start_of_stream };

Ptr make_type(Context& x, const Items& items);
Ptr activate_transform(Context& x, Activate& activate);
// Sets a type and reads back what the transform made of it.
Dword set_input(Context& x, Stage& stage, const Items& type);
Dword set_output(Context& x, Stage& stage, const Items& type);
// Asks a transform for one sample, in a buffer made here unless it brings
// its own or `sample` has one already.
Dword take_output(Context& x, Stage& stage, Ptr& sample);
// After a change of its output format, takes the new one of the same kind.
Dword renew_output(Context& x, Stage& stage);
// Gives a transform another input type; the output of converters follows.
Dword follow_input(Context& x, Stage& stage, const Items& type);
// The types a transform offers for its output, or input.
std::vector<Items> offered_outputs(Context& x, Va transform), offered_inputs(Context& x, Va transform);
bool is_coded(const Items& type); // neither uncompressed sound nor uncompressed pictures
// Whether `type` has all that `wanted` asks for.
bool satisfies(const Items& type, const Items& wanted);

// A converter from an uncompressed type to one that has what `wanted` asks for.
// It is of the usual class unless another is given.
std::optional<Stage> make_converter(Context& x, const Items& from, const Items& wanted, bool described, const Guid* other = nullptr);
// Tells a transform about the device, if it can use one. Whether it took it.
bool share_device(Context& x, Va transform, const Device* device);

} // namespace transmute::win64::media::mf
