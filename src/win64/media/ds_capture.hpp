#pragma once

#include "win64/media/ds.hpp"

// Parts of qcap.dll, the filters that programs build files with.
namespace transmute::win64::media::ds {

// Lets a program choose from when until when a pin passes samples on.
extern const Interface stream_control_type;
struct StreamControl {
    virtual ~StreamControl() = default;
    // Whether a sample of that time goes on. Tells the graph when that changes.
    bool passes(Context& x, Filter& filter, Va pin, std::optional<Time> time);
    Va StartAt(Context&), StopAt(Context&), GetInfo(Context&);
private:
    static constexpr Time at_once = -endless;
    std::optional<Time> start_, stop_; // that are still to come
    Dword start_cookie_{}, stop_cookie_{};
    bool extra_{}, flowing_{true};
};

} // namespace transmute::win64::media::ds
