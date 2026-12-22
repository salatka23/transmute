#include "win64/gui/animation.hpp"
#include "win64/gui/calendar.hpp"
#include "win64/gui/combo_box.hpp"
#include "win64/gui/hot_key.hpp"
#include "win64/gui/ip_address.hpp"
#include "win64/gui/link.hpp"
#include "win64/gui/pager.hpp"
#include "win64/gui/trackbar.hpp"

namespace transmute::win64::controls {

std::unique_ptr<Control> make_control(Word atom, Word style) {
    switch (atom) {
    case combo_atom: return std::make_unique<ComboBox>(style);
    case trackbar_atom: return std::make_unique<Trackbar>();
    case link_atom: return std::make_unique<Link>();
    case hotkey_atom: return std::make_unique<HotKey>();
    case animate_atom: return std::make_unique<Animation>();
    case address_atom: return std::make_unique<IpAddress>();
    case pager_atom: return std::make_unique<Pager>();
    case month_atom: return std::make_unique<MonthCalendar>();
    case date_atom: return std::make_unique<DatePicker>();
    default: return {};
    }
}

} // namespace transmute::win64::controls
