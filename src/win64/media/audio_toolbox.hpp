#pragma once

#include "win64/runtime/darwin_framework.hpp"

namespace transmute::win64 {

#define TM_BIND(name) TM_FUNCTION(AudioToolbox, name);
TM_BIND(AudioComponentFindNext) TM_BIND(AudioComponentInstanceDispose) TM_BIND(AudioComponentInstanceNew)
TM_BIND(AudioConverterDispose) TM_BIND(AudioConverterFillComplexBuffer) TM_BIND(AudioConverterGetProperty)
TM_BIND(AudioConverterNew) TM_BIND(AudioConverterReset) TM_BIND(AudioConverterSetProperty)
TM_BIND(AudioFormatGetProperty) TM_BIND(AudioUnitInitialize) TM_BIND(AudioUnitRender)
TM_BIND(AudioUnitSetProperty) TM_BIND(AudioUnitUninitialize) TM_BIND(MusicDeviceMIDIEvent)
TM_BIND(MusicDeviceSysEx)
#undef TM_BIND

} // namespace transmute::win64
