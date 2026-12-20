#include "cxx_packet.hpp"

struct Notice : Header,Packet {
    Notice(Event event,unsigned code) noexcept : Packet(event,code) {}
    NOINLINE ~Notice() noexcept { report(4); }
};

extern "C" EXPORT void issue(Event event,unsigned code) {
    Guard guard{event,2};
    throw Notice(event,code);
}

extern "C" int DllMain(handle,u32,void*) { return 1; }
