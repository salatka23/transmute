#pragma once

#include "win64/gui/control.hpp"

#include <ctime>
#include <sys/time.h>

namespace transmute::win64::controls {

// Dates of the month calendar and the date picker: SYSTEMTIME and the
// proleptic Gregorian calendar.
struct Date {
    std::uint16_t year{}, month{}, weekday{}, day{}, hour{}, minute{}, second{}, millisecond{};
    bool operator==(const Date&) const = default;

    static bool leap(int y) { return (y % 4 == 0 && y % 100) || y % 400 == 0; }
    static int days_in(int y, int m) {
        constexpr int days[]{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        return m < 1 || m > 12 ? 0 : m == 2 && leap(y) ? 29 : days[m - 1];
    }
    // Days since 1970-01-01.
    static int serial(int y, int m, int d) {
        y -= m <= 2;
        const int era = (y >= 0 ? y : y - 399) / 400;
        const int yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
        return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
    }
    static Date from(int n) {
        n += 719468;
        const int era = (n >= 0 ? n : n - 146096) / 146097, doe = n - era * 146097;
        const int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
        const int doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
        const int m = mp < 10 ? mp + 3 : mp - 9;
        Date result;
        result.year = std::uint16_t(yoe + era * 400 + (m <= 2));
        result.month = std::uint16_t(m);
        result.day = std::uint16_t(doy - (153 * mp + 2) / 5 + 1);
        result.weekday = std::uint16_t(((n - 719468) % 7 + 11) % 7);
        return result;
    }
    int serial() const { return serial(year, month, day); }
    bool same_day(const Date& other) const { return year == other.year && month == other.month && day == other.day; }
    bool dated() const { return year >= 1601 && year <= 30827 && day >= 1 && day <= days_in(year, month); }
    bool timed() const { return hour < 24 && minute < 60 && second < 60 && millisecond < 1000; }
    void name_day() { if (dated()) weekday = from(serial()).weekday; }
    std::array<std::int64_t, 2> order() const {
        return {serial(), ((hour * 60ll + minute) * 60 + second) * 1000 + millisecond};
    }
    static Date now() {
        timeval t{};
        gettimeofday(&t, nullptr);
        tm local{};
        localtime_r(&t.tv_sec, &local);
        return {std::uint16_t(local.tm_year + 1900), std::uint16_t(local.tm_mon + 1), std::uint16_t(local.tm_wday),
                std::uint16_t(local.tm_mday), std::uint16_t(local.tm_hour), std::uint16_t(local.tm_min),
                std::uint16_t(std::min(local.tm_sec, 59)), std::uint16_t(t.tv_usec / 1000)};
    }
    static std::u16string_view month_name(int m) {
        constexpr std::u16string_view names[]{u"January", u"February", u"March", u"April", u"May", u"June", u"July",
            u"August", u"September", u"October", u"November", u"December"};
        return m < 1 || m > 12 ? u"" : names[m - 1];
    }
    static std::u16string_view day_name(int d) {
        constexpr std::u16string_view names[]{u"Sunday", u"Monday", u"Tuesday", u"Wednesday", u"Thursday", u"Friday", u"Saturday"};
        return names[d % 7];
    }
};
static_assert(sizeof(Date) == 16);

inline std::u16string digits(int value, int width = 1) {
    auto s = std::to_string(value);
    if (int(s.size()) < width) s.insert(0, std::size_t(width) - s.size(), '0');
    return {s.begin(), s.end()};
}

// SysMonthCal32: MCM_*, MCN_* and MCS_* on Microsoft Learn.
class MonthCalendar : public Control {
    enum : Word { day_state = 1, multiple = 2, week_numbers = 4, no_today_circle = 8, no_today = 0x10 };
    enum : Word {
        at_title = 0x10000, at_month = 0x10001, at_year = 0x10002, at_next = 0x01010003, at_previous = 0x02010003,
        at_background = 0x20000, at_date = 0x20001, at_date_next = 0x01020001, at_date_previous = 0x02020001,
        at_day = 0x20002, at_week = 0x20003, at_today = 0x30000
    };
    struct Hit { Word size; int x, y; Word what; Date date; Rect area; int calendar, row, column; };
    static_assert(sizeof(Hit) == 60);
    struct Layout { int cell, line, columns, rows, left, top, width, height; }; // width and height of one month
    static constexpr int title_lines = 2, gap = 6;

    Date today_{Date::now()}, first_{Date::now()}, last_{first_};
    bool own_today_{};
    int year_{first_.year}, month_{first_.month};      // the first month shown
    std::array<Color, 6> colors_{0xffffff, 0, 0xd77800, 0xffffff, 0xffffff, 0x6d6d6d};
    int first_day_{6};                                  // 0 is Monday
    bool first_day_set_{};
    int delta_{}, most_{7}, border_{}, view_{};
    std::array<Date, 2> range_{};
    Word limits_{};
    bool unicode_{}, pressing_{};
    int anchor_{};
    Date before_{};
    std::vector<Word> states_;

    static bool allowed(const Date& d) {
        if (!d.dated() || d.year > 9999) return false;
        return Date::serial(1752, 9, 14) <= d.serial();
    }
    bool within(int serial) const {
        return !((limits_ & 1) && serial < range_[0].serial()) && !((limits_ & 2) && serial > range_[1].serial());
    }
    static void shift(int& y, int& m, int by) {
        const int total = std::clamp(y * 12 + m - 1 + by, 1752 * 12 + 8, 9999 * 12 + 11);
        y = total / 12;
        m = total % 12 + 1;
    }

    Layout layout(Host& h) const {
        const auto size = h.canvas().measure(u"0", h.font());
        Layout l{};
        l.cell = std::max(8, size.width * 3 + 4);
        l.line = std::max(6, size.height + 2);
        l.width = l.cell * (7 + (h.style() & week_numbers ? 1 : 0)) + 2 * border_;
        l.height = l.line * (title_lines + 7);
        const auto area = h.area();
        l.columns = std::max(1, (area.right + gap) / (l.width + gap));
        l.rows = std::max(1, (area.bottom - footer(h, l)) / l.height);
        while (l.columns * l.rows > 12) (l.rows > 1 ? l.rows : l.columns)--;
        l.left = std::max(0, (area.right - l.columns * (l.width + gap) + gap) / 2);
        l.top = std::max(0, (area.bottom - l.rows * l.height - footer(h, l)) / 2);
        return l;
    }
    static int footer(Host& h, const Layout& l) { return h.style() & no_today ? 0 : l.line; }
    static Rect origin(const Layout& l, int i) {
        const int x = l.left + i % l.columns * (l.width + gap), y = l.top + i / l.columns * l.height;
        return {x, y, x + l.width, y + l.height};
    }
    // The day in the first cell of a month: the month starts in the first
    // week only if that also shows a day of the previous month.
    int grid(int y, int m) const {
        const int first = Date::serial(y, m, 1), column = (Date::from(first).weekday + 6 - first_day_ + 7) % 7;
        return first - (column ? column : 7);
    }
    std::pair<int, int> month_at(int i) const {
        int y = year_, m = month_;
        shift(y, m, i);
        return {y, m};
    }

    Hit find(Host& h, int x, int y) const {
        const auto l = layout(h);
        Hit hit{};
        hit.x = x;
        hit.y = y;
        const auto area = h.area();
        hit.area = area;
        hit.calendar = -1;
        if (!area.contains(x, y)) return hit;
        const int bottom = l.top + l.rows * l.height;
        if (!(h.style() & no_today) && y >= bottom && y < bottom + l.line && x >= l.left && x < area.right - l.left) {
            hit.what = at_today;
            hit.date = today_;
            hit.area = {l.left, bottom, area.right - l.left, bottom + l.line};
            return hit;
        }
        const int count = l.columns * l.rows;
        for (int i = 0; i < count; ++i) {
            const auto box = origin(l, i);
            // A window of the minimum size loses its border to the last cell.
            const Rect whole{box.left, box.top, std::max(box.right, l.columns == 1 && !l.left ? area.right : 0), box.bottom};
            if (!whole.contains(x, y)) continue;
            hit.calendar = i;
            const auto [year, month] = month_at(i);
            const int line = (y - box.top) / l.line;
            const int start = box.left + border_ + (h.style() & week_numbers ? l.cell : 0);
            if (line < title_lines) {
                hit.what = at_title;
                hit.area = {box.left, box.top, box.right, box.top + title_lines * l.line};
                const int button = l.line + 2;
                if (i == 0 && x >= box.left + 4 && x < box.left + 4 + button) hit.what = at_previous;
                else if (i == l.columns - 1 && x < box.right - 4 && x >= box.right - 4 - button) hit.what = at_next;
                else {
                    const auto [text, split, width] = caption(h, year, month);
                    const int left = box.left + (l.width - width) / 2;
                    if (x >= left && x < left + split) hit.what = at_month;
                    else if (x >= left + split && x < left + width) hit.what = at_year;
                }
                hit.date.year = std::uint16_t(year);
                hit.date.month = std::uint16_t(month);
                return hit;
            }
            hit.row = line - title_lines - 1;
            hit.column = std::min(6, (x - start) / l.cell);
            const int top = box.top + line * l.line;
            if (x < start) {
                hit.what = hit.row < 0 ? Word(at_background) : Word(at_week);
                hit.area = {box.left, top, start, top + l.line};
                return hit;
            }
            hit.area = {start + hit.column * l.cell, top, start + (hit.column + 1) * l.cell, top + l.line};
            const int day = grid(year, month) + std::max(0, hit.row) * 7 + hit.column;
            hit.date = Date::from(day);
            if (hit.row < 0) { hit.what = at_day; return hit; }
            const int index = hit.date.year * 12 + hit.date.month - (year * 12 + month);
            hit.what = index < 0 ? i ? Word(at_background) : Word(at_date_previous) :
                       index > 0 ? i < count - 1 ? Word(at_background) : Word(at_date_next) : Word(at_date);
            return hit;
        }
        return hit;
    }
    struct Caption { std::u16string text; int split, width; };
    static Caption caption(Host& h, int year, int month) {
        auto text = std::u16string(Date::month_name(month)) + u", ";
        const int split = h.canvas().measure(text, h.font()).width;
        text += digits(year);
        return {text, split, h.canvas().measure(text, h.font()).width};
    }

    void changed(Host& h, int code) {
        struct { Date first, last; } range{first_, h.style() & multiple ? last_ : Date{}};
        range.first.weekday = range.last.weekday = 0;
        h.notify(code, &range, sizeof range);
    }
    void ask_states(Host& h) {
        if (!(h.style() & day_state)) return;
        const auto l = layout(h);
        const int count = l.columns * l.rows + 2;
        states_.assign(std::size_t(count), 0);
        struct { Date start; int count; Word pad; Va states; } request{Date::from(grid(year_, month_)), count, 0,
            h.keep(states_.data(), states_.size() * 4)};
        const auto result = request.states;
        h.notify(-747, &request, sizeof request); // MCN_GETDAYSTATE
        if (h.gone()) return;
        const auto from = request.states ? request.states : result;
        h.c.memory.read(from, states_.data(), states_.size() * 4);
    }
    void scroll(Host& h, int by) {
        const int year = year_, month = month_;
        shift(year_, month_, by);
        if (year == year_ && month == month_) return;
        ask_states(h);
        if (!h.gone()) h.invalidate();
    }
    void reveal(Host& h, const Date& d) {
        const auto l = layout(h);
        const int at = d.year * 12 + d.month - (year_ * 12 + month_), count = l.columns * l.rows;
        if (at < 0) scroll(h, at);
        else if (at >= count) scroll(h, at - count + 1);
    }
    bool select(Host& h, int from, int to) {
        if (from > to) std::swap(from, to);
        if (!within(from) || !within(to) || !allowed(Date::from(from)) || !allowed(Date::from(to))) return false;
        auto put = [](Date& old, int day) {
            const auto next = Date::from(day);
            old.year = next.year; old.month = next.month; old.day = next.day; old.weekday = next.weekday;
        };
        const auto a = first_, b = last_;
        put(first_, from);
        put(last_, to);
        h.invalidate();
        return !(a == first_ && b == last_);
    }
    void drag(Host& h, int day) {
        if (select(h, anchor_, std::clamp(day, anchor_ - most_ + 1, anchor_ + most_ - 1))) changed(h, -749);
    }
    void key(Host& h, Va code) {
        const int old = last_.serial();
        int day = old, by = 0;
        switch (code) {
        case 0x25: --day; break;
        case 0x27: ++day; break;
        case 0x26: day -= 7; break;
        case 0x28: day += 7; break;
        case 0x24: day -= last_.day - 1; break;
        case 0x23: day += Date::days_in(last_.year, last_.month) - last_.day; break;
        case 0x21: by = -1; break;
        case 0x22: by = 1; break;
        }
        if (by) {
            int y = last_.year, m = last_.month;
            shift(y, m, by);
            day = Date::serial(y, m, std::min<int>(last_.day, Date::days_in(y, m)));
        }
        const bool extend = (h.style() & multiple) && h.held(0x10);
        const int from = extend && first_.serial() != old ? first_.serial() : extend ? old : day;
        if (extend && std::abs(day - from) >= most_) return;
        if (!select(h, from, day)) return;
        reveal(h, Date::from(day));
        if (!h.gone()) changed(h, -749);
        if (!h.gone()) changed(h, -746);
    }

public:
    Rect required(Host& h) const {
        const auto l = layout(h);
        int width = l.width;
        if (!(h.style() & no_today))
            width = std::max(width, h.canvas().measure(u"Today: 00/00/0000", h.font()).width + l.cell);
        return {0, 0, width, l.height + footer(h, l)};
    }
    std::optional<Va> message(Host& h, Word id, Va w, Va l) override {
        auto& m = h.c.memory;
        switch (id) {
        case 1: first_.name_day(); last_ = first_; ask_states(h); return 0;
        case 5: h.invalidate(); return 0;
        case 7: case 8: case 0x0a: h.invalidate(); return 0;
        case 0x87: return 0x81;
        case 0x7c: // WM_STYLECHANGING: two styles are fixed at creation
            if (int(w) == -16 && l) {
                const auto old = m.read<Word>(l), next = m.read<Word>(l + 4);
                m.write(l + 4, (next & ~Word(multiple | day_state)) | (old & (multiple | day_state)));
            }
            return 0;
        case 0x100:
            if (w >= 0x21 && w <= 0x28) { key(h, w); return 0; }
            return {};
        case 0x20a: scroll(h, high_word(w) > 0 ? -1 : 1); return 0;
        case 0x201: {
            h.focus(h.hwnd);
            if (h.gone()) return 0;
            const auto hit = find(h, low_word(l), high_word(l));
            before_ = first_;
            switch (hit.what) {
            case at_previous: case at_next: {
                const auto grid = layout(h);
                scroll(h, (hit.what == at_next ? 1 : -1) * (delta_ ? std::abs(delta_) : grid.columns * grid.rows));
                return 0;
            }
            case at_today:
                select(h, today_.serial(), today_.serial());
                reveal(h, today_);
                if (!h.gone()) changed(h, -749);
                if (!h.gone()) changed(h, -746);
                return 0;
            case at_date: case at_date_next: case at_date_previous:
                pressing_ = true;
                h.capture(true);
                anchor_ = hit.date.serial();
                if (h.style() & multiple) { if (select(h, anchor_, anchor_)) changed(h, -749); }
                else select(h, anchor_, anchor_);
                return 0;
            }
            return 0;
        }
        case 0x200: {
            if (!pressing_) return 0;
            const auto hit = find(h, low_word(l), high_word(l));
            if (hit.what != at_date && hit.what != at_date_next && hit.what != at_date_previous) return 0;
            if (h.style() & multiple) drag(h, hit.date.serial());
            else { anchor_ = hit.date.serial(); select(h, anchor_, anchor_); }
            return 0;
        }
        case 0x202: {
            if (!std::exchange(pressing_, false)) return 0;
            h.capture(false);
            if (h.gone()) return 0;
            if (!(h.style() & multiple) && !before_.same_day(first_)) changed(h, -749);
            if (!h.gone()) changed(h, -746);
            if (!h.gone()) reveal(h, last_);
            return 0;
        }
        case 0x1001: // MCM_GETCURSEL
            if (!l || (h.style() & multiple)) return 0;
            m.write(l, first_);
            return 1;
        case 0x1002: {
            if (!l || (h.style() & multiple)) return 0;
            auto date = m.read<Date>(l);
            if (!allowed(date)) return 0;
            if (!date.same_day(first_) && !within(date.serial())) return 0;
            date.name_day();
            first_ = last_ = date;
            reveal(h, date);
            h.invalidate();
            h.update();
            return 1;
        }
        case 0x1003: return h.style() & multiple ? most_ : 1;
        case 0x1004:
            if (!(h.style() & multiple) || int(w) < 1) return 0;
            most_ = int(w);
            return 1;
        case 0x1005:
            if (!l || !(h.style() & multiple)) return 0;
            m.write(l, first_);
            m.write(l + 16, last_);
            return 1;
        case 0x1006: {
            if (!l || !(h.style() & multiple)) return 0;
            auto a = m.read<Date>(l), b = m.read<Date>(l + 16);
            if (!allowed(a) || !allowed(b)) return 0;
            if (a.order() > b.order()) std::swap(a, b);
            if (b.serial() - a.serial() >= most_ || !within(a.serial()) || !within(b.serial())) return 0;
            a.name_day();
            b.name_day();
            first_ = a;
            last_ = b;
            reveal(h, b);
            h.invalidate();
            h.update();
            return 1;
        }
        case 0x1007: { // MCM_GETMONTHRANGE
            const auto shape = layout(h);
            const int count = shape.columns * shape.rows;
            const auto [y, mo] = month_at(count - 1);
            if (l) {
                Date a, b;
                if (w) { // GMR_DAYSTATE: with the days of the months around them
                    a = Date::from(grid(year_, month_));
                    b = Date::from(grid(y, mo) + 41);
                } else {
                    a = Date::from(Date::serial(year_, month_, 1));
                    b = Date::from(Date::serial(y, mo, Date::days_in(y, mo)));
                    // The month in which the calendar was reformed.
                    if (a.year == 1752 && a.month == 9) a = Date::from(Date::serial(1752, 9, 14));
                    if (b.year == 1752 && b.month == 9) b.day = 19;
                }
                m.write(l, a);
                m.write(l + 16, b);
            }
            return count + (w ? 2 : 0);
        }
        case 0x1008: { // MCM_SETDAYSTATE
            const auto shape = layout(h);
            const auto count = std::size_t(shape.columns * shape.rows + 2);
            if (!(h.style() & day_state) || !l || w != count) return 0;
            states_.resize(count);
            m.read(l, states_.data(), count * 4);
            h.invalidate();
            return 1;
        }
        case 0x1009: if (!l) return 0; m.write(l, required(h)); return 1;
        case 0x100a: {
            if (w >= colors_.size()) return Va(Word(-1));
            h.invalidate();
            return std::exchange(colors_[w], Color(l));
        }
        case 0x100b: return w < colors_.size() ? colors_[w] : Va(Word(-1));
        case 0x100c:
            own_today_ = l != 0;
            today_ = l ? m.read<Date>(l) : Date::now();
            h.invalidate();
            h.update();
            return 0;
        case 0x100d:
            if (!l) return 0;
            if (!own_today_) today_ = Date::now();
            m.write(l, today_);
            return 1;
        case 0x100e: { // MCM_HITTEST
            if (!l) return Va(-1);
            Hit request{};
            const auto size = m.read<Word>(l);
            if (size != 32 && size != sizeof(Hit)) return Va(-1);
            m.read(l, &request, size);
            auto hit = find(h, request.x, request.y);
            request.what = hit.what;
            if (hit.what) request.date = hit.date;
            request.area = hit.area;
            if (hit.calendar >= 0) request.calendar = hit.calendar;
            if (hit.what & 0x20000 && !(hit.what & 0x10000)) { request.row = hit.row; request.column = hit.column; }
            m.write(l, &request, size);
            return hit.what;
        }
        case 0x100f: { // MCM_SETFIRSTDAYOFWEEK
            const auto old = std::uint16_t(first_day_) | Word(first_day_set_) << 16;
            const int day = int(l);
            first_day_set_ = day != -1;
            first_day_ = day == -1 || day >= 7 ? 6 : day;
            h.invalidate();
            return old;
        }
        case 0x1010: return std::uint16_t(first_day_) | Word(first_day_set_) << 16;
        case 0x1011:
            if (!l) return limits_;
            m.write(l, limits_ & 1 ? range_[0] : Date{});
            m.write(l + 16, limits_ & 2 ? range_[1] : Date{});
            return limits_;
        case 0x1012: { // MCM_SETRANGE
            if (!l) return 0;
            auto next = range_;
            for (Word i = 0; i < 2; ++i)
                if (w & (1u << i)) {
                    next[i] = m.read<Date>(l + 16 * i);
                    if (!next[i].dated()) return 0;
                    // An impossible time is replaced with that of today, in
                    // the caller's record too.
                    if (next[i].hour > 23 || next[i].minute > 59 || next[i].second > 59) {
                        next[i].hour = today_.hour;
                        next[i].minute = today_.minute;
                        next[i].second = today_.second;
                        m.write(l + 16 * i, next[i]);
                    }
                }
            limits_ = Word(w) & 3;
            range_ = next;
            if (limits_ == 3 && range_[0].order() > range_[1].order()) std::swap(range_[0], range_[1]);
            if ((limits_ & 1) && first_.serial() < range_[0].serial() && w != 1) first_ = last_ = range_[0];
            h.invalidate();
            return 1;
        }
        case 0x1013: {
            const auto shape = layout(h);
            return Word(delta_ ? delta_ : shape.columns * shape.rows);
        }
        case 0x1014: return Word(std::exchange(delta_, int(w)));
        case 0x1015: return required(h).right;
        case 0x1016: return view_;
        case 0x1017: { const auto shape = layout(h); return shape.columns * shape.rows; }
        case 0x101b: return 1; // CAL_GREGORIAN
        case 0x101c: return 0;
        case 0x101d: { // MCM_SIZERECTTOMIN
            if (!l) return 0;
            auto r = m.read<Rect>(l);
            const auto shape = layout(h);
            const auto least = required(h);
            const int columns = std::max(1, (r.right - r.left + gap) / (shape.width + gap));
            const int rows = std::max(1, (r.bottom - r.top - footer(h, shape)) / shape.height);
            r = {0, 0, std::max(least.right, columns * (shape.width + gap) - gap), rows * shape.height + footer(h, shape)};
            m.write(l, r);
            return 1;
        }
        case 0x101e: {
            const int old = std::exchange(border_, w ? std::clamp(int(l), 0, 1000) : 0);
            h.invalidate();
            return old;
        }
        case 0x101f: return border_;
        case 0x1020: if (l > 3) return 0; view_ = int(l); return 1;
        case 0x2005: return std::exchange(unicode_, w != 0);
        case 0x2006: return unicode_;
        case 0x30: h.invalidate(); return {};
        default: return {};
        }
    }

    void draw(Host& h) override {
        auto& canvas = h.canvas();
        const auto l = layout(h);
        const auto style = h.font();
        const std::array clip{h.area()};
        canvas.fill(h.area(), colors_[0]);
        auto text = [&](Rect box, std::u16string_view s, Color ink, Color paper, bool bold = false) {
            auto look = style;
            if (bold) look.weight = 700;
            const auto size = canvas.measure(s, look);
            canvas.text(clip, box.left + (box.right - box.left - size.width) / 2, box.top + (box.bottom - box.top - size.height) / 2,
                        s, ink, paper, false, look);
        };
        const int count = l.columns * l.rows, from = first_.serial(), to = last_.serial();
        for (int i = 0; i < count; ++i) {
            const auto box = origin(l, i);
            const auto [year, month] = month_at(i);
            const Rect title{box.left, box.top, box.right, box.top + title_lines * l.line};
            canvas.fill(title, colors_[2]);
            canvas.fill({box.left, title.bottom, box.right, box.bottom}, colors_[4]);
            text(title, caption(h, year, month).text, colors_[3], colors_[2], true);
            if (i == 0) text({box.left + 4, title.top, box.left + 6 + l.line, title.bottom}, u"<", colors_[3], colors_[2], true);
            if (i == l.columns - 1) text({box.right - 6 - l.line, title.top, box.right - 4, title.bottom}, u">", colors_[3], colors_[2], true);
            const int start = box.left + border_ + (h.style() & week_numbers ? l.cell : 0);
            const int begin = grid(year, month);
            for (int column = 0; column < 7; ++column) {
                const Rect cell{start + column * l.cell, title.bottom, start + (column + 1) * l.cell, title.bottom + l.line};
                text(cell, Date::day_name(first_day_ + 1 + column).substr(0, 2), colors_[2], colors_[4]);
            }
            canvas.fill({start, title.bottom + l.line - 1, box.right, title.bottom + l.line}, colors_[1]);
            for (int row = 0; row < 6; ++row) {
                const int top = title.bottom + (row + 1) * l.line;
                if (h.style() & week_numbers) {
                    const auto thursday = Date::from(begin + row * 7 + 3);
                    text({box.left, top, start, top + l.line},
                         digits((thursday.serial() - Date::serial(thursday.year, 1, 1)) / 7 + 1), colors_[2], colors_[4]);
                }
                for (int column = 0; column < 7; ++column) {
                    const int day = begin + row * 7 + column;
                    const auto date = Date::from(day);
                    const int index = date.year * 12 + date.month - (year * 12 + month);
                    if ((index < 0 && i) || (index > 0 && i < count - 1)) continue;
                    const Rect cell{start + column * l.cell, top, start + (column + 1) * l.cell, top + l.line};
                    const bool chosen = day >= from && day <= to;
                    if (chosen) canvas.fill(cell, colors_[2]);
                    const auto slot = std::size_t(i + 1 + index);
                    const bool bold = slot < states_.size() && (states_[slot] >> (date.day - 1) & 1);
                    text(cell, digits(date.day), chosen ? colors_[3] : index ? colors_[5] : colors_[1],
                         chosen ? colors_[2] : colors_[4], bold);
                    if (date.same_day(today_) && !(h.style() & no_today_circle)) frame(canvas, cell, 0x0000c0);
                }
            }
        }
        if (!(h.style() & no_today)) {
            const int top = l.top + l.rows * l.height;
            text({l.left, top, h.area().right - l.left, top + l.line},
                 u"Today: " + digits(today_.month) + u"/" + digits(today_.day) + u"/" + digits(today_.year), colors_[1], colors_[0], true);
        }
        canvas.present();
    }
};

// SysDateTimePick32: DTM_*, DTN_* and DTS_* on Microsoft Learn.
class DatePicker : public Control {
    enum : Word { up_down = 1, show_none = 2, long_date = 4, time_only = 8, right_align = 0x20 };
    struct Field { std::u16string text; char16_t kind{}; int width{}; Rect area{}; }; // kind 0: fixed text

    Date value_{Date::now()};
    bool none_{};
    std::u16string format_;
    std::vector<Field> fields_;
    int current_{-1}, typed_{};
    std::array<Date, 2> range_{};
    Word limits_{}, calendar_style_{};
    std::array<Color, 6> colors_{0xffffff, 0, 0xd77800, 0xffffff, 0xffffff, 0x6d6d6d};
    Va calendar_{}, calendar_font_{}, spin_{};
    bool unicode_{}, closing_{};

    static constexpr int button_width = 18;
    bool spins(Host& h) const { return h.style() & (up_down | time_only); }
    std::u16string pattern(Host& h) const {
        if (!format_.empty()) return format_;
        if (h.style() & time_only) return u"h:mm:ss tt";
        return h.style() & long_date && !(h.style() & time_only) ? u"dddd, MMMM d, yyyy" : u"M/d/yyyy";
    }

    static std::u16string piece(char16_t kind, int width, const Date& d) {
        const int hour12 = d.hour % 12 ? d.hour % 12 : 12;
        switch (kind) {
        case u'd': return width >= 4 ? std::u16string(Date::day_name(d.weekday)) :
                          width == 3 ? std::u16string(Date::day_name(d.weekday).substr(0, 3)) : digits(d.day, width);
        case u'M': return width >= 4 ? std::u16string(Date::month_name(d.month)) :
                          width == 3 ? std::u16string(Date::month_name(d.month).substr(0, 3)) : digits(d.month, width);
        case u'y': return width >= 3 ? digits(d.year, 4) : digits(d.year % 100, width);
        case u'h': return digits(hour12, std::min(width, 2));
        case u'H': return digits(d.hour, std::min(width, 2));
        case u'm': return digits(d.minute, std::min(width, 2));
        case u's': return digits(d.second, std::min(width, 2));
        case u't': return width == 1 ? (d.hour < 12 ? u"A" : u"P") : d.hour < 12 ? u"AM" : u"PM";
        default: return {};
        }
    }
    // Splits the format into fields; quoted text is fixed, and the program
    // supplies the text of a run of X.
    void compose(Host& h) {
        fields_.clear();
        const auto s = pattern(h);
        auto fixed = [&](char16_t c) {
            if (fields_.empty() || fields_.back().kind) fields_.push_back({});
            fields_.back().text += c;
        };
        for (std::size_t i = 0; i < s.size();) {
            const auto c = s[i];
            if (c == u'\'') {
                for (++i; i < s.size(); ++i) {
                    if (s[i] == u'\'') {
                        if (i + 1 < s.size() && s[i + 1] == u'\'') ++i;
                        else break;
                    }
                    fixed(s[i]);
                }
                ++i;
                continue;
            }
            if (std::u16string_view(u"dMyhHmstX").find(c) == std::u16string_view::npos) { fixed(c); ++i; continue; }
            auto end = i;
            while (end < s.size() && s[end] == c) ++end;
            Field field{{}, c, int(end - i), {}};
            if (c != u'X') field.text = piece(c, field.width, value_);
            fields_.push_back(std::move(field));
            i = end;
        }
        for (auto& field : fields_) if (field.kind == u'X' && !h.gone()) field.text = custom(h, field.width);
    }
    std::u16string custom(Host& h, int width) {
        struct Request { Va format; Date date; Va display; char16_t text[64]; };
        static_assert(sizeof(Request) == 160);
        Request request{};
        const std::u16string name(std::size_t(width), u'X');
        request.format = h.keep(name.c_str(), 2 * (name.size() + 1));
        request.date = value_;
        request.display = Va(-1); // stays unless the program supplies a string
        h.notify(-743, &request, sizeof request); // DTN_FORMATW
        if (h.gone()) return {};
        if (request.display && request.display != Va(-1)) return h.c.wide(request.display, 256);
        return {request.text, std::size_t(std::find(request.text, request.text + 64, u'\0') - request.text)};
    }
    std::u16string text(Host& h) {
        compose(h);
        std::u16string result;
        for (const auto& field : fields_) result += field.text;
        return result;
    }

    bool within(const Date& d) const {
        return !((limits_ & 1) && d.order() < range_[0].order()) && !((limits_ & 2) && d.order() > range_[1].order());
    }
    void report(Host& h) {
        struct { Word flags; Date date; } change{none_ ? 1u : 0u, value_};
        h.notify(-759, &change, sizeof change); // DTN_DATETIMECHANGE
    }
    void set(Host& h, const Date& next) {
        if (next == value_ || !within(next)) return;
        value_ = next;
        value_.name_day();
        h.invalidate();
        report(h);
    }
    static bool editable(char16_t kind, int width) { return kind && kind != u'X' && !(kind == u'd' && width >= 3); }
    void go(Host& h, int by) {
        compose(h);
        const int n = int(fields_.size());
        typed_ = 0;
        for (int i = current_ < 0 ? (by > 0 ? 0 : n - 1) : current_ + by; n && i >= 0 && i < n; i += by)
            if (editable(fields_[std::size_t(i)].kind, fields_[std::size_t(i)].width)) { current_ = i; break; }
        h.invalidate();
    }
    // Changes the current field by one and wraps inside its own range.
    void turn(Host& h, int by) {
        if (none_ || current_ < 0 || std::size_t(current_) >= fields_.size()) return;
        auto next = value_;
        auto cycle = [by](std::uint16_t& v, int low, int high) {
            v = std::uint16_t(low + ((v - low + by) % (high - low + 1) + (high - low + 1)) % (high - low + 1));
        };
        switch (fields_[std::size_t(current_)].kind) {
        case u'd': cycle(next.day, 1, Date::days_in(next.year, next.month)); break;
        case u'M': cycle(next.month, 1, 12); break;
        case u'y': next.year = std::uint16_t(std::clamp(next.year + by, 1752, 9999)); break;
        case u'h': case u'H': cycle(next.hour, 0, 23); break;
        case u'm': cycle(next.minute, 0, 59); break;
        case u's': cycle(next.second, 0, 59); break;
        case u't': next.hour = std::uint16_t((next.hour + 12) % 24); break;
        }
        next.day = std::uint16_t(std::min<int>(next.day, Date::days_in(next.year, next.month)));
        set(h, next);
    }
    void type(Host& h, char16_t c) {
        if (none_ || current_ < 0 || std::size_t(current_) >= fields_.size()) return;
        const auto kind = fields_[std::size_t(current_)].kind;
        auto next = value_;
        if (kind == u't') {
            if (c == u'a' || c == u'A') next.hour %= 12;
            else if (c == u'p' || c == u'P') next.hour = std::uint16_t(next.hour % 12 + 12);
            set(h, next);
            return;
        }
        if (c < u'0' || c > u'9') return;
        const int limit = kind == u'y' ? 10000 : 100, number = (typed_ * 10 + (c - u'0')) % limit;
        typed_ = number;
        switch (kind) {
        case u'd': next.day = std::uint16_t(number); break;
        case u'M': next.month = std::uint16_t(number); break;
        case u'y': next.year = std::uint16_t(number); break;
        case u'h': next.hour = std::uint16_t(number == 12 ? value_.hour / 12 * 12 : number > 12 ? number : number + value_.hour / 12 * 12); break;
        case u'H': next.hour = std::uint16_t(number); break;
        case u'm': next.minute = std::uint16_t(number); break;
        case u's': next.second = std::uint16_t(number); break;
        }
        next.day = std::uint16_t(kind == u'd' ? next.day : std::min<int>(next.day, std::max(1, Date::days_in(next.year, next.month))));
        if (next.dated() && next.timed()) set(h, next);
    }

    Rect button(Host& h) const {
        const auto area = h.area();
        return {std::max(0, area.right - button_width), 0, area.right, area.bottom};
    }
    void drop(Host& h) {
        if (calendar_ || spins(h)) return;
        const auto self = h.on_screen(h.hwnd);
        calendar_ = h.create(u"SysMonthCal32", 0x80800000 | calendar_style_, 0x80, {}, 0);
        if (!calendar_) return;
        for (Word i = 0; i < colors_.size(); ++i) h.send(calendar_, 0x100a, i, colors_[i]);
        if (calendar_font_) h.send(calendar_, 0x30, calendar_font_);
        auto& m = h.c.memory;
        const auto page = h.keep(nullptr, 64);
        if (limits_) { m.write(page, range_); h.send(calendar_, 0x1012, limits_, page); }
        m.write(page, value_);
        h.send(calendar_, 0x1002, 0, page);
        h.send(calendar_, 0x1009, 0, page);
        const auto size = m.read<Rect>(page);
        const int width = size.right + 2, left = h.style() & right_align ? self.right - width : self.left;
        h.place(calendar_, {left, self.bottom, left + width, self.bottom + size.bottom + 2});
        h.show(calendar_, true);
        if (!h.gone()) h.notify(-754); // DTN_DROPDOWN
    }
    void close(Host& h) {
        if (!calendar_ || std::exchange(closing_, true)) return;
        h.destroy(calendar_);
        calendar_ = 0;
        closing_ = false;
        if (!h.gone()) h.notify(-753); // DTN_CLOSEUP
    }

public:
    std::optional<Va> message(Host& h, Word id, Va w, Va l) override {
        auto& m = h.c.memory;
        switch (id) {
        case 1:
            value_.millisecond = 0;
            if (spins(h)) {
                spin_ = h.create(u"msctls_updown32", 0x50000000, 0, {}, 0);
                lay(h);
            }
            return 0;
        case 2: close(h); return 0;
        case 5: lay(h); h.invalidate(); return 0;
        case 7: if (current_ < 0) go(h, 1); h.invalidate(); h.notify(-7); return 0; // NM_SETFOCUS
        case 8: typed_ = 0; h.invalidate(); h.notify(-8); return 0;
        case 0x0a: case 0x30: h.invalidate(); return {};
        case 0x0c: return Va(-1);
        case 0x0d: case 0x0e: {
            const auto s = text(h);
            if (id == 0x0e) return s.size();
            if (!w || !l) return 0;
            const auto n = std::min<std::size_t>(s.size(), std::size_t(w) - 1);
            m.write(l, s.data(), 2 * n);
            m.write(l + 2 * n, char16_t{});
            return n;
        }
        case 0x7c: // WM_STYLECHANGING: DTS_SHOWNONE is fixed at creation
            if (int(w) == -16 && l) {
                const auto old = m.read<Word>(l), next = m.read<Word>(l + 4);
                m.write(l + 4, (next & ~Word(show_none)) | (old & show_none));
            }
            return 0;
        case 0x87: return 0x81;
        case 0x100:
            switch (w) {
            case 0x25: go(h, -1); return 0;
            case 0x27: go(h, 1); return 0;
            case 0x26: turn(h, 1); return 0;
            case 0x28: turn(h, -1); return 0;
            case 0x73: if (calendar_) close(h); else drop(h); return 0; // F4
            case 0x1b: close(h); return 0;
            }
            return {};
        case 0x104: if (w == 0x28) { drop(h); return 0; } return {}; // Alt+Down
        case 0x102:
            if (w == u' ' && (h.style() & show_none)) { none_ = !none_; h.invalidate(); report(h); }
            else type(h, char16_t(w));
            return 0;
        case 0x201: {
            h.focus(h.hwnd);
            if (h.gone()) return 0;
            if (calendar_) { close(h); return 0; }
            if (!spins(h) && contains(button(h), l)) { if (!none_) drop(h); return 0; }
            if ((h.style() & show_none) && low_word(l) < 18) { none_ = !none_; h.invalidate(); report(h); return 0; }
            for (std::size_t i = 0; i < fields_.size(); ++i)
                if (editable(fields_[i].kind, fields_[i].width) && contains(fields_[i].area, l)) { current_ = int(i); typed_ = 0; }
            h.invalidate();
            return 0;
        }
        case 0x20a: turn(h, high_word(w) > 0 ? 1 : -1); return 0;
        case 0x4e: { // from the calendar or the up-down control
            const auto from = m.read<Va>(l);
            const int code = m.read<int>(l + 16);
            if (from == calendar_ && calendar_ && code == -746) { // MCN_SELECT
                auto next = m.read<Date>(l + 24);
                next.hour = value_.hour; next.minute = value_.minute; next.second = value_.second;
                next.millisecond = value_.millisecond;
                next.name_day();
                set(h, next);
                if (!h.gone()) close(h);
            } else if (from == spin_ && spin_ && code == -722) { // UDN_DELTAPOS
                turn(h, m.read<int>(l + 28) > 0 ? -1 : 1);
                return 1;
            }
            return 0;
        }
        case 0x1001: // DTM_GETSYSTEMTIME
            if (!l) return Va(-1);
            m.write(l, value_);
            return none_ ? 1 : 0;
        case 0x1002: {
            if (w == 1) {
                if (!(h.style() & show_none)) return 0;
                none_ = true;
                h.invalidate();
                return 1;
            }
            if (w || !l) return 0;
            auto next = m.read<Date>(l);
            if (!next.timed() || next.month < 1 || next.month > 12 || next.day < 1 ||
                next.day > Date::days_in(next.year ? next.year : 2000, next.month)) return 0;
            if (next.dated() && within(next)) {
                next.name_day();
                value_ = next;
                none_ = false;
                h.invalidate();
            }
            return 1;
        }
        case 0x1003:
            if (l) { m.write(l, limits_ & 1 ? range_[0] : Date{}); m.write(l + 16, limits_ & 2 ? range_[1] : Date{}); }
            return limits_;
        case 0x1004: {
            auto next = range_;
            for (Word i = 0; i < 2; ++i)
                if (w & (1u << i)) {
                    if (!l) return 0;
                    next[i] = m.read<Date>(l + 16 * i);
                    if (!next[i].dated() || !next[i].timed()) return 0;
                }
            if ((w & 3) == 3 && next[0].order() > next[1].order()) std::swap(next[0], next[1]);
            range_ = next;
            limits_ = Word(w) & 3;
            if (within(value_)) return 1;
            value_ = (limits_ & 1) && value_.order() < range_[0].order() ? range_[0] : range_[1];
            value_.name_day();
            h.invalidate();
            return 1;
        }
        case 0x1005: case 0x1050: { // DTM_SETFORMATA, DTM_SETFORMATW
            format_.clear();
            if (l && id == 0x1050) format_ = h.c.wide(l, 1024);
            else if (l) { const auto s = h.c.narrow(l, 1024); format_.assign(s.begin(), s.end()); }
            compose(h);
            h.invalidate();
            return 1;
        }
        case 0x1006: return w < colors_.size() ? std::exchange(colors_[w], Color(l)) : Va(Word(-1));
        case 0x1007: return w < colors_.size() ? colors_[w] : Va(Word(-1));
        case 0x1008: return calendar_;
        case 0x1009: calendar_font_ = w; return 0;
        case 0x100a: return calendar_font_;
        case 0x100b: return std::exchange(calendar_style_, Word(l) & 0xffff);
        case 0x100c: return calendar_style_;
        case 0x100d: close(h); return 0;
        case 0x100e: { // DTM_GETDATETIMEPICKERINFO
            if (!l || m.read<Word>(l) != 72) return 0;
            const Rect check = h.style() & show_none ? Rect{2, 2, 16, h.area().bottom - 2} : Rect{};
            m.write(l + 4, check);
            m.write<Word>(l + 20, none_ ? 0 : 0x10);
            m.write(l + 24, spins(h) ? Rect{} : button(h));
            m.write<Word>(l + 40, calendar_ ? 8 : 0);
            m.write<Va>(l + 48, 0);
            m.write<Va>(l + 56, spin_);
            m.write<Va>(l + 64, calendar_);
            return 1;
        }
        case 0x100f: {
            if (!l) return 0;
            const auto size = h.canvas().measure(text(h), h.font());
            m.write(l, std::array{size.width + 8 + button_width + (h.style() & show_none ? 18 : 0), size.height + 6});
            return 1;
        }
        case 0x2005: return std::exchange(unicode_, w != 0);
        case 0x2006: return unicode_;
        default: return {};
        }
    }

    void draw(Host& h) override {
        compose(h);
        if (h.gone()) return;
        auto& canvas = h.canvas();
        const auto style = h.font();
        const auto area = h.area();
        const bool live = h.enabled() && !none_;
        const Color paper = h.enabled() ? 0xffffff : 0xf0f0f0;
        canvas.fill(area, paper);
        int x = 4;
        if (h.style() & show_none) {
            const int top = (area.bottom - 13) / 2;
            frame(canvas, {2, top, 15, top + 13}, 0x606060);
            if (!none_) canvas.fill({5, top + 3, 12, top + 10}, 0x202020);
            x = 20;
        }
        const std::array clip{Rect{0, 0, std::max(0, area.right - button_width), area.bottom}};
        for (std::size_t i = 0; i < fields_.size(); ++i) {
            auto& field = fields_[i];
            const auto size = canvas.measure(field.text, style);
            const int y = (area.bottom - size.height) / 2;
            field.area = {x, y, x + size.width, y + size.height};
            const bool chosen = live && h.focused() && int(i) == current_ && field.kind;
            if (chosen) canvas.fill(field.area, 0xd77800);
            canvas.text(clip, x, y, field.text, chosen ? 0xffffff : live ? 0 : 0x808080, chosen ? 0xd77800 : paper, false, style);
            x += size.width;
        }
        if (!spins(h)) {
            const auto r = button(h);
            canvas.fill(r, 0xe7e7e7);
            for (int i = 0; i < 4; ++i)
                canvas.fill({r.left + 5 + i, area.bottom / 2 - 2 + i, r.left + 12 - i, area.bottom / 2 - 1 + i}, 0x303030);
        }
        canvas.present();
    }

private:
    void lay(Host& h) {
        if (!spin_) return;
        const auto self = h.on_screen(h.hwnd);
        h.place(spin_, {self.right - button_width, self.top, self.right, self.bottom});
    }
};

} // namespace transmute::win64::controls
