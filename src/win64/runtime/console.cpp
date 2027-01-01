#include "win64/runtime/console.hpp"

#include "win64/abi/call.hpp"
#include "win64/cancellation.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/text.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace transmute::win64 {
namespace {
using Dword = std::uint32_t;
using Word = std::uint16_t;
using Name = std::string_view;
using Lock = std::unique_lock<std::mutex>;
// A new screen, and what fits the (imaginary) display in 8x16 characters.
constexpr int columns = 80, rows = 25, widest = 240, tallest = 63;
constexpr unsigned max_records = 65536, max_text = 1u << 20;
constexpr unsigned processed = 1, line_mode = 2, echo = 4, wrap = 2;
constexpr unsigned generic_read = 0x90000001u, generic_write = 0x50000002u;
constexpr Name global_api[]{
    "AllocConsole","FreeConsole","GetConsoleCP","SetConsoleCP","GetConsoleOutputCP","SetConsoleOutputCP",
    "GetConsoleTitleA","GetConsoleTitleW","SetConsoleTitleA","SetConsoleTitleW",
    "GetConsoleOriginalTitleA","GetConsoleOriginalTitleW","GetNumberOfConsoleMouseButtons",
    "GetNumberOfConsoleFonts","GetConsoleDisplayMode","GetConsoleSelectionInfo","CreateConsoleScreenBuffer"
};
constexpr Name handle_api[]{
    "GetConsoleMode","SetConsoleMode","GetConsoleScreenBufferInfo","GetLargestConsoleWindowSize",
    "SetConsoleCursorPosition","SetConsoleTextAttribute","GetConsoleCursorInfo","SetConsoleCursorInfo",
    "ReadConsoleOutputCharacterW","FillConsoleOutputCharacterW","WriteConsoleOutputCharacterW",
    "ReadConsoleOutputAttribute","FillConsoleOutputAttribute","WriteConsoleOutputAttribute",
    "GetNumberOfConsoleInputEvents","PeekConsoleInputW","ReadConsoleInputW","WriteConsoleInputW",
    "FlushConsoleInputBuffer","ReadConsoleA","ReadConsoleW","WriteConsoleA","WriteConsoleW",
    "ReadConsoleOutputCharacterA","FillConsoleOutputCharacterA","WriteConsoleOutputCharacterA",
    "ReadConsoleOutputA","ReadConsoleOutputW","WriteConsoleOutputA","WriteConsoleOutputW",
    "ScrollConsoleScreenBufferA","ScrollConsoleScreenBufferW","GetConsoleScreenBufferInfoEx",
    "SetConsoleScreenBufferInfoEx","SetConsoleScreenBufferSize","SetConsoleWindowInfo",
    "SetConsoleActiveScreenBuffer","GetCurrentConsoleFont","GetCurrentConsoleFontEx",
    "SetCurrentConsoleFontEx","GetConsoleFontSize","SetConsoleDisplayMode","VerifyConsoleIoHandle",
    "PeekConsoleInputA","ReadConsoleInputA","WriteConsoleInputA"
};

struct Event {
    Word type, padding;
    Dword down;
    Word repeat, key, scan;
    char16_t ch;
    Dword state;
};
static_assert(sizeof(Event) == 20 && offsetof(Event,ch) == 14);

struct Cell { char16_t ch; Word attributes; }; // CHAR_INFO
struct Area { // SMALL_RECT: both corners belong to it
    std::int16_t left, top, right, bottom;
    bool empty() const { return left > right || top > bottom; }
    bool contains(int x, int y) const { return left <= x && x <= right && top <= y && y <= bottom; }
};
struct Position { std::int16_t x, y; };
Position position(Va packed) { return {std::int16_t(packed),std::int16_t(packed >> 16)}; }
void require(bool allowed) {
    if (!allowed) throw FileError(5,"insufficient console handle rights");
}
void check_count(Call& call, unsigned index) {
    call.memory.check_write(call.arg(index),sizeof(Dword));
}
Va report(Call& call, unsigned index, std::size_t count) {
    call.memory.write(call.arg(index),static_cast<Dword>(count));
    return 1;
}
} // namespace

// One screen buffer. CONOUT$ opens the active one; others belong to the
// handles that CreateConsoleScreenBuffer returned.
// The cell grid is allocated lazily on first write so processes that open
// or query a console without writing cells pay zero grid memory.
struct Console::Screen {
    int width{columns}, height{rows};
    std::vector<Cell> cells;
    int cursor{}; // row*width+column
    Word color{7}, popup{0xf5}, initial_color{7};
    std::array<Dword,2> cursor_info{25,1};
    Dword mode{processed|wrap};
    Area window{0,0,columns-1,rows-1};
    std::array<Dword,16> palette{0x0c0c0c,0xda3700,0x0ea113,0xdd963a,0x1f0fc5,0x981788,0x009cc1,0xcccccc,
                                 0x767676,0xff783b,0x0cc616,0xd6d661,0x5648e7,0x9e00b4,0xa5f1f9,0xf2f2f2};

    Screen() = default;
    std::size_t cell_count() const { return std::size_t(width)*std::size_t(height); }
    Cell blank() const { return {u' ',color}; }
    Cell default_cell() const { return {u' ',initial_color}; }
    void materialize() { if (cells.empty()) cells.assign(cell_count(),default_cell()); }
    Area area() const { return {0,0,std::int16_t(width-1),std::int16_t(height-1)}; }
    int index(Va packed) const { // -1 outside the screen
        const auto [x,y] = position(packed);
        return x < 0 || y < 0 || x >= width || y >= height ? -1 : y*width+x;
    }
    int required(Va packed) const {
        const auto at = index(packed);
        if (at < 0) throw FileError(87,"invalid console coordinate");
        return at;
    }
    void show_cursor() { // keep the cursor's row in the window
        const int y = cursor/width, x = cursor%width;
        const int down = y > window.bottom ? y-window.bottom : y < window.top ? y-window.top : 0;
        const int right = x > window.right ? x-window.right : x < window.left ? x-window.left : 0;
        window = {std::int16_t(window.left+right),std::int16_t(window.top+down),
                  std::int16_t(window.right+right),std::int16_t(window.bottom+down)};
    }
    void scroll() {
        if (cursor < int(cell_count())) return;
        if (!cells.empty() || color != initial_color) {
            materialize();
            std::move(cells.begin()+width,cells.end(),cells.begin());
            std::fill_n(cells.end()-width,width,blank());
        }
        cursor -= width;
    }
    void cell(char16_t ch) {
        if (!cells.empty() || ch != u' ' || color != initial_color) {
            materialize();
            cells[std::size_t(cursor)] = {ch,color};
        }
        if (cursor%width != width-1 || (mode & wrap)) ++cursor;
        scroll();
    }
    void put(char16_t ch) {
        if (mode & processed) {
            switch (ch) {
            case '\a': return; // No audio device is attached.
            case '\r': cursor -= cursor%width; return;
            case '\n': // also returns, unless DISABLE_NEWLINE_AUTO_RETURN is set
                cursor += width-(mode & 8 ? 0 : cursor%width);
                scroll();
                return;
            case '\b': if (cursor) --cursor; return;
            case '\t':
                for (auto spaces=8-cursor%width%8; spaces; --spaces) cell(' ');
                return;
            }
        }
        cell(ch);
    }
    void resize(int w, int h) {
        if (w < window.right-window.left+1 || h < window.bottom-window.top+1 || w > 32767 || h > 32767 || w*h > (1 << 22))
            throw FileError(87,"screen buffer smaller than its window");
        const int x = std::min(cursor%width,w-1), y = std::min(cursor/width,h-1);
        if (!cells.empty() || (color != initial_color && (w > width || h > height))) {
            materialize();
            std::vector<Cell> next(std::size_t(w)*std::size_t(h),blank());
            for (int row = 0; row < std::min(h,height); ++row)
                std::copy_n(cells.begin()+row*width,std::min(w,width),next.begin()+row*w);
            cells = std::move(next);
        }
        width = w;
        height = h;
        cursor = y*w+x;
        const int left = std::max(0,window.right-(w-1)), up = std::max(0,window.bottom-(h-1));
        window = {std::int16_t(window.left-left),std::int16_t(window.top-up),
                  std::int16_t(window.right-left),std::int16_t(window.bottom-up)};
    }
    void look(Area next) {
        if (next.empty() || next.left < 0 || next.top < 0 || next.right >= width || next.bottom >= height ||
            next.right-next.left >= widest || next.bottom-next.top >= tallest)
            throw FileError(87,"invalid console window");
        window = next;
    }
};

struct Console::Impl {
    std::mutex mutex;
    std::condition_variable changed;
    std::function<void()> wake;
    std::shared_ptr<std::atomic_bool> signaled;
    bool ready_flag_{};
    bool detached{};
    std::u16string title;
    Dword input_cp{65001}, output_cp{65001}, input_mode{0xf7};

    // The first screen is created on demand and lives as long as the console.
    // Another one is active until the last of its handles is closed.
    mutable ScreenPtr first;
    std::weak_ptr<Screen> chosen;
    ScreenPtr active() const {
        if (auto screen = chosen.lock()) return screen;
        if (!first) first = std::make_shared<Screen>();
        return first;
    }

    struct Font { // CONSOLE_FONT_INFOEX after its size
        Dword index{};
        Word width{8}, height{16};
        Dword family{54}, weight{400};
        std::array<char16_t,32> face{u'C',u'o',u'n',u's',u'o',u'l',u'a',u's'};
    } font;

    std::deque<Event> events;
    std::u16string edit, line;
    std::string pending_bytes;

    void set_ready(bool value) {
        ready_flag_ = value;
        if (signaled) signaled->store(value,std::memory_order_release);
    }

    // Locks on process handles and on the shared thread monitor are never
    // held while waiting for input. The monitor predicate itself is atomic.
    void publish(Lock& lock) {
        set_ready(!events.empty() || !line.empty() || !pending_bytes.empty() || detached);
        changed.notify_all();
        auto notify = wake;
        lock.unlock();
        if (notify) notify();
    }

    void check_active(Cancellation& stop) const {
        if (stop.stop_requested() || detached) throw FileError(995,"console read cancelled");
    }

    void await_input(Lock& lock, Cancellation& stop) {
        changed.wait(lock,[&] { return detached || stop.stop_requested() || !events.empty(); });
        check_active(stop);
    }

    char16_t character(Name name, char16_t ch) const { // CHAR_INFO and KEY_EVENT hold one byte in A functions
        if (name.ends_with('W')) return ch;
        const char byte = char(ch);
        const auto text = Text::decode_bytes(output_cp,{&byte,1});
        return text.empty() ? u'?' : text[0];
    }
    char16_t narrowed(Name name, char16_t ch) const {
        if (name.ends_with('W')) return ch;
        const auto bytes = Text::encode_bytes(output_cp,{&ch,1});
        return bytes.empty() ? u'?' : static_cast<unsigned char>(bytes[0]);
    }

    Va rectangle(Name name, Screen& s, Call& c) { // (screen, CHAR_INFO*, size, first cell, region*)
        auto& m = c.memory;
        const bool read = name.starts_with("Read");
        const auto size = position(c.arg(2)), from = position(c.arg(3));
        auto region = m.read<Area>(c.arg(4));
        if (region.empty() || from.x < 0 || from.y < 0 || from.x >= size.x || from.y >= size.y || region.left < 0 || region.top < 0)
            throw FileError(87,"invalid console region");
        region.right = std::int16_t(std::min<int>(region.right,region.left+size.x-from.x-1));
        region.bottom = std::int16_t(std::min<int>(region.bottom,region.top+size.y-from.y-1));
        const auto all = s.area();
        if (region.left > all.right || region.top > all.bottom) {
            if (read) throw FileError(87,"region outside the screen");
            m.write(c.arg(4),region);
            return 1;
        }
        region.right = std::min(region.right,all.right);
        region.bottom = std::min(region.bottom,all.bottom);
        const auto n = std::size_t(region.right-region.left+1);
        std::array<Cell,256> small_row;
        std::vector<Cell> heap_row;
        Cell* row = n <= small_row.size() ? small_row.data() : (heap_row.resize(n), heap_row.data());
        if (!read) s.materialize();
        for (int y = region.top; y <= region.bottom; ++y) {
            const auto address = c.arg(1)+sizeof(Cell)*Va((from.y+y-region.top)*size.x+from.x);
            if (read) {
                if (s.cells.empty()) {
                    const Cell empty{narrowed(name,u' '),s.initial_color};
                    std::fill_n(row,n,empty);
                } else {
                    const auto line = s.cells.begin()+y*s.width+region.left;
                    std::copy_n(line,n,row);
                    if (!name.ends_with('W'))
                        for (std::size_t i = 0; i < n; ++i) row[i].ch = narrowed(name,row[i].ch);
                }
                m.write(address,row,n*sizeof(Cell));
            } else {
                const auto line = s.cells.begin()+y*s.width+region.left;
                m.read(address,row,n*sizeof(Cell));
                if (!name.ends_with('W'))
                    for (std::size_t i = 0; i < n; ++i) row[i].ch = character(name,row[i].ch);
                std::copy_n(row,n,line);
            }
        }
        m.write(c.arg(4),region);
        return 1;
    }
    Va scroll(Name name, Screen& s, Call& c) { // (screen, source*, clip* or null, destination, fill*)
        auto& m = c.memory;
        const auto source = m.read<Area>(c.arg(1));
        const auto clip = c.arg(2) ? m.read<Area>(c.arg(2)) : s.area();
        const auto to = position(c.arg(3));
        auto fill = m.read<Cell>(c.arg(4));
        fill.ch = character(name,fill.ch);
        if (s.cells.empty() && fill.ch == u' ' && fill.attributes == s.initial_color) return 1;
        s.materialize();
        const int y0 = std::max<int>(0,clip.top), y1 = std::min<int>(s.height-1,clip.bottom);
        const int x0 = std::max<int>(0,clip.left), x1 = std::min<int>(s.width-1,clip.right);
        if (y0 > y1 || x0 > x1) return 1;
        const Area src_box{std::max<std::int16_t>(0,source.left),std::max<std::int16_t>(0,source.top),
                           std::min<std::int16_t>(std::int16_t(s.width-1),source.right),
                           std::min<std::int16_t>(std::int16_t(s.height-1),source.bottom)};
        std::vector<Cell> saved;
        const int sw = src_box.empty() ? 0 : src_box.right-src_box.left+1;
        if (!src_box.empty()) {
            const int sh = src_box.bottom-src_box.top+1;
            saved.resize(std::size_t(sw)*std::size_t(sh));
            for (int sy = 0; sy < sh; ++sy)
                std::copy_n(s.cells.begin()+(src_box.top+sy)*s.width+src_box.left,std::size_t(sw),
                            saved.begin()+std::ptrdiff_t(sy)*sw);
        }
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                auto& cell = s.cells[std::size_t(y*s.width+x)];
                const int sx = x-to.x+source.left, sy = y-to.y+source.top;
                if (source.contains(sx,sy)) {
                    if (src_box.contains(sx,sy))
                        cell = saved[std::size_t(sy-src_box.top)*std::size_t(sw)+std::size_t(sx-src_box.left)];
                } else if (source.contains(x,y)) cell = fill;
            }
        return 1;
    }
    Va run(Name name, Screen& s, Call& c) { // (screen, data or value, count, position, count*)
        auto& m = c.memory;
        const bool read = name.starts_with("Read"), fill = name.starts_with("Fill"), wide = !name.ends_with('A');
        const auto count = Dword(c.arg(2));
        check_count(c,4);
        const auto start = read ? s.index(c.arg(3)) : s.required(c.arg(3));
        if (start < 0) return report(c,4,0);
        const auto n = std::min(count,Dword(s.cell_count())-Dword(start));
        if (name.ends_with("Attribute")) {
            if (fill) {
                const auto attr = Word(c.arg(1));
                if (n && (!s.cells.empty() || attr != s.initial_color)) {
                    s.materialize();
                    const auto first = s.cells.begin()+start;
                    for (Dword i = 0; i < n; ++i) first[i].attributes = attr;
                }
                return report(c,4,n);
            }
            std::array<Word,256> small_vals;
            std::vector<Word> heap_vals;
            Word* values = n <= small_vals.size() ? small_vals.data() : (heap_vals.resize(n), heap_vals.data());
            if (read) {
                if (s.cells.empty()) std::fill_n(values,n,s.initial_color);
                else {
                    const auto first = s.cells.begin()+start;
                    for (Dword i = 0; i < n; ++i) values[i] = first[i].attributes;
                }
                if (n) m.write(c.arg(1),values,2*n);
            } else if (n) {
                m.read(c.arg(1),values,2*n);
                s.materialize();
                const auto first = s.cells.begin()+start;
                for (Dword i = 0; i < n; ++i) first[i].attributes = values[i];
            }
            return report(c,4,n);
        }
        if (read) {
            if (wide) {
                std::array<char16_t,256> small_text;
                std::vector<char16_t> heap_text;
                char16_t* out = n <= small_text.size() ? small_text.data() : (heap_text.resize(n), heap_text.data());
                if (s.cells.empty()) std::fill_n(out,n,u' ');
                else {
                    const auto first = s.cells.begin()+start;
                    for (Dword i = 0; i < n; ++i) out[i] = first[i].ch;
                }
                if (n) m.write(c.arg(1),out,2*n);
                return report(c,4,n);
            }
            std::u16string text(n,u' ');
            if (!s.cells.empty()) {
                const auto first = s.cells.begin()+start;
                for (Dword i = 0; i < n; ++i) text[i] = first[i].ch;
            }
            auto bytes = Text::encode_bytes(output_cp,text);
            bytes.resize(std::min<std::size_t>(bytes.size(),count));
            m.write(c.arg(1),bytes.data(),bytes.size());
            return report(c,4,bytes.size());
        }
        if (fill) {
            const auto ch = character(name,char16_t(c.arg(1)));
            if (n && (!s.cells.empty() || ch != u' ')) {
                s.materialize();
                const auto first = s.cells.begin()+start;
                for (Dword i = 0; i < n; ++i) first[i].ch = ch;
            }
            return report(c,4,n);
        }
        if (wide) {
            std::array<char16_t,256> small_text;
            std::vector<char16_t> heap_text;
            char16_t* in = n <= small_text.size() ? small_text.data() : (heap_text.resize(n), heap_text.data());
            if (n) {
                m.read(c.arg(1),in,2*n);
                s.materialize();
                const auto first = s.cells.begin()+start;
                for (Dword i = 0; i < n; ++i) first[i].ch = in[i];
            }
            return report(c,4,n);
        }
        std::string bytes(n,'\0');
        if (n) m.read(c.arg(1),bytes.data(),n);
        const auto text = Text::decode_bytes(output_cp,bytes);
        if (!text.empty()) {
            s.materialize();
            const auto first = s.cells.begin()+start;
            for (std::size_t i = 0; i < std::min<std::size_t>(text.size(),n); ++i) first[std::ptrdiff_t(i)].ch = text[i];
        }
        return report(c,4,n);
    }
    Va information(Name name, Screen& s, Call& c) {
        auto& m = c.memory;
        const bool extended = name.ends_with("Ex");
        const auto at = c.arg(1)+(extended ? 4 : 0);
        if (extended && m.read<Dword>(c.arg(1)) != 96) throw FileError(87,"CONSOLE_SCREEN_BUFFER_INFOEX size");
        if (name.starts_with("Get")) {
            m.write(at,std::array<Word,11>{Word(s.width),Word(s.height),Word(s.cursor%s.width),Word(s.cursor/s.width),s.color,
                Word(s.window.left),Word(s.window.top),Word(s.window.right),Word(s.window.bottom),
                Word(std::min(widest,s.width)),Word(std::min(tallest,s.height))});
            if (!extended) return 1;
            m.write(at+22,s.popup);
            m.write<Dword>(at+24,0); // full screen is not supported
            m.write(at+28,s.palette);
            return 1;
        }
        const auto size = m.read<Position>(at), cursor = m.read<Position>(at+4);
        const auto window = m.read<Area>(at+10);
        if (window.empty() || window.right-window.left >= size.x || window.bottom-window.top >= size.y)
            throw FileError(87,"invalid screen buffer information");
        const auto old = s.window;
        s.window = {0,0,0,0};
        try { s.resize(size.x,size.y); } catch (...) { s.window = old; throw; }
        s.window = window.left >= 0 && window.top >= 0 && window.right < size.x && window.bottom < size.y ? window
            : Area{0,0,std::int16_t(window.right-window.left),std::int16_t(window.bottom-window.top)};
        if (cursor.x >= 0 && cursor.y >= 0 && cursor.x < size.x && cursor.y < size.y) s.cursor = cursor.y*s.width+cursor.x;
        s.color = m.read<Word>(at+8);
        s.popup = m.read<Word>(at+22);
        s.palette = m.read<std::array<Dword,16>>(at+28);
        return 1;
    }
    Va fonts(Name name, Call& c) {
        auto& m = c.memory;
        if (name == "GetConsoleFontSize") {
            if (Dword(c.arg(1)) != font.index) throw FileError(87,"unknown console font");
            return font.width | (Dword(font.height) << 16);
        }
        if (name == "GetCurrentConsoleFont") {
            m.write(c.arg(2),std::array<Dword,2>{font.index,font.width | (Dword(font.height) << 16)});
            return 1;
        }
        if (m.read<Dword>(c.arg(2)) != 4+sizeof(Font)) throw FileError(87,"CONSOLE_FONT_INFOEX size");
        if (name.starts_with("Get")) m.write(c.arg(2)+4,font);
        else {
            auto next = m.read<Font>(c.arg(2)+4);
            next.face.back() = 0;
            if (!next.height) throw FileError(87,"console font height");
            if (!next.width) next.width = Word((next.height+1)/2);
            next.index = 0;
            font = next;
        }
        return 1;
    }

    Va output(Name name, Call& c, Dword access, const ScreenPtr& screen) {
        auto& m = c.memory;
        auto& s = *screen;
        if (name == "WriteConsoleW" || name == "WriteConsoleA" || name == "WriteFile") {
            require(access & generic_write);
            if (c.arg(4)) throw FileError(87,"invalid console write options");
            const auto count = Dword(c.arg(2));
            if (count > max_text) throw FileError(8,"console write too large");
            if (c.arg(3)) check_count(c,3);
            if (name == "WriteConsoleW") {
                if (count <= 1024) {
                    std::array<char16_t,1024> buf;
                    if (count) m.read(c.arg(1),buf.data(),2*count);
                    for (Dword i = 0; i < count; ++i) s.put(buf[i]);
                } else {
                    std::u16string text(count,u'\0');
                    m.read(c.arg(1),text.data(),2*count);
                    for (auto ch : text) s.put(ch);
                }
            } else {
                std::u16string text;
                if (count <= 1024) {
                    std::array<char,1024> narrow;
                    if (count) m.read(c.arg(1),narrow.data(),count);
                    text = Text::decode_bytes(output_cp,{narrow.data(),count});
                } else {
                    std::string narrow(count,0);
                    m.read(c.arg(1),narrow.data(),count);
                    text = Text::decode_bytes(output_cp,narrow);
                }
                for (auto ch : text) s.put(ch);
            }
            s.show_cursor();
            return c.arg(3) ? report(c,3,count) : 1;
        }
        const bool character_run = name.find("OutputCharacter") != name.npos || name.ends_with("OutputAttribute");
        const bool block = name.starts_with("ReadConsoleOutput") || name.starts_with("WriteConsoleOutput");
        if (character_run || block) {
            require(access & (name.starts_with("Read") ? generic_read : generic_write));
            return character_run ? run(name,s,c) : rectangle(name,s,c);
        }
        if (name == "SetConsoleActiveScreenBuffer") {
            if (!(access & generic_write)) throw FileError(6,"screen buffer opened for reading");
            chosen = screen;
            return 1;
        }
        require(access & (name.starts_with("Get") ? generic_read : generic_read | generic_write));
        if (name.starts_with("ScrollConsole")) return scroll(name,s,c);
        if (name.find("ScreenBufferInfo") != name.npos) return information(name,s,c);
        if (name.find("Font") != name.npos) return fonts(name,c);
        if (name == "SetConsoleScreenBufferSize") {
            const auto size = position(c.arg(1));
            s.resize(size.x,size.y);
        } else if (name == "SetConsoleWindowInfo") { // (screen, absolute, rectangle*)
            auto next = m.read<Area>(c.arg(2));
            if (!Dword(c.arg(1)))
                next = {std::int16_t(next.left+s.window.left),std::int16_t(next.top+s.window.top),
                        std::int16_t(next.right+s.window.right),std::int16_t(next.bottom+s.window.bottom)};
            s.look(next);
        } else if (name == "SetConsoleCursorPosition") {
            s.cursor = s.required(c.arg(1));
            s.show_cursor();
        } else if (name == "SetConsoleTextAttribute") s.color = Word(c.arg(1));
        else if (name == "GetConsoleCursorInfo") m.write(c.arg(1),s.cursor_info);
        else if (name == "SetConsoleCursorInfo") {
            auto value = m.read<std::array<Dword,2>>(c.arg(1));
            if (!value[0] || value[0] > 100) throw FileError(87,"invalid cursor size");
            value[1] = !!value[1];
            s.cursor_info = value;
        } else if (name == "GetLargestConsoleWindowSize") return widest | (tallest << 16);
        else if (name == "SetConsoleDisplayMode") throw FileError(120,"no full-screen console");
        else throw FileError(6,"not a console input handle");
        return 1;
    }

    // Convert whole key events only as the stream consumer needs them.
    // Repeats remain in the queue, while a completed line may span reads.
    void cook(Lock& lock, Cancellation& stop, unsigned limit) {
        const bool lines = input_mode & line_mode;
        const auto screen = active(); // echo goes to what is shown
        while (line.empty() && pending_bytes.empty()) {
            await_input(lock,stop);
            while (!events.empty()) {
                auto& event = events.front();
                if (event.type != 1 || !event.down || !event.ch || !event.repeat) {
                    events.pop_front();
                    continue;
                }
                const auto ch = event.ch;
                if (!--event.repeat) events.pop_front();
                if (!lines) {
                    line += ch;
                    if (line.size() == limit) break;
                    continue;
                }
                if (ch == '\r') {
                    if (input_mode & echo) { screen->put('\r'); screen->put('\n'); }
                    edit += u"\r\n";
                    line.swap(edit);
                    break;
                }
                if (ch == '\b' && (input_mode & processed)) {
                    if (!edit.empty()) {
                        edit.pop_back();
                        if (input_mode & echo) { screen->put('\b'); screen->put(' '); screen->put('\b'); }
                    }
                    continue;
                }
                if (input_mode & echo) screen->put(ch);
                edit += ch;
                if (edit.size() == 32766) { line.swap(edit); break; }
            }
            set_ready(!events.empty() || !line.empty() || !pending_bytes.empty());
        }
    }

    Va input(Lock& lock, Name name, Call& c, Dword access, Cancellation& stop) {
        auto& m = c.memory;
        if (name == "WriteConsoleInputW" || name == "WriteConsoleInputA") {
            require(access & generic_write);
            const auto count = Dword(c.arg(2));
            check_count(c,3);
            if (count > max_records-events.size()) throw FileError(8,"console input queue full");
            std::array<Event,64> small_records;
            std::vector<Event> heap_records;
            Event* records = count <= small_records.size() ? small_records.data()
                                                           : (heap_records.resize(count), heap_records.data());
            if (count) m.read(c.arg(1),records,count*sizeof(Event));
            if (!name.ends_with('W'))
                for (Dword i = 0; i < count; ++i)
                    if (records[i].type == 1) records[i].ch = character(name,records[i].ch);
            events.insert(events.end(),records,records+count);
            report(c,3,count);
            publish(lock);
            return 1;
        }
        require(access & generic_read);
        if (name == "GetNumberOfConsoleInputEvents") return report(c,1,events.size());
        if (name == "FlushConsoleInputBuffer") {
            std::deque<Event>{}.swap(events);
            line.clear(); line.shrink_to_fit();
            edit.clear(); edit.shrink_to_fit();
            pending_bytes.clear(); pending_bytes.shrink_to_fit();
            set_ready(false);
            return 1;
        }
        if (name.starts_with("ReadConsoleInput") || name.starts_with("PeekConsoleInput")) {
            const bool take = name.starts_with("Read");
            const auto count = Dword(c.arg(2));
            check_count(c,3);
            if (!count) return report(c,3,0);
            if (take) await_input(lock,stop);
            const auto n = std::min<std::size_t>(events.size(),count);
            if (n) {
                std::array<Event,64> small_records;
                std::vector<Event> heap_records;
                Event* records = n <= small_records.size() ? small_records.data()
                                                           : (heap_records.resize(n), heap_records.data());
                std::copy_n(events.begin(),n,records);
                if (!name.ends_with('W'))
                    for (std::size_t i = 0; i < n; ++i)
                        if (records[i].type == 1) records[i].ch = narrowed(name,records[i].ch);
                m.write(c.arg(1),records,n*sizeof(Event));
                if (take) {
                    events.erase(events.begin(),events.begin()+n);
                    if (events.empty() && n >= 256) std::deque<Event>{}.swap(events);
                }
            }
            set_ready(!events.empty() || !line.empty() || !pending_bytes.empty());
            return report(c,3,n);
        }
        if (name != "ReadConsoleW" && name != "ReadConsoleA" && name != "ReadFile")
            throw FileError(6,"not a console output handle");
        if (c.arg(4)) throw FileError(50,"extended console input controls unavailable");
        const auto count = Dword(c.arg(2));
        if (count > max_text) throw FileError(8,"console read too large");
        check_count(c,3);
        if (!count) return report(c,3,0);
        const bool wide = name == "ReadConsoleW";
        m.check_write(c.arg(1),count*(wide ? 2 : 1));
        cook(lock,stop,count);
        std::size_t n;
        if (wide) {
            if (!pending_bytes.empty()) {
                line = Text::decode_bytes(input_cp,pending_bytes);
                pending_bytes.clear();
                if (pending_bytes.capacity() > 16384) pending_bytes.shrink_to_fit();
            }
            n = std::min<std::size_t>(line.size(),count);
            m.write(c.arg(1),line.data(),2*n);
            line.erase(0,n);
            if (line.empty() && line.capacity() > 16384) line.shrink_to_fit();
        } else {
            if (pending_bytes.empty()) {
                pending_bytes = Text::encode_bytes(input_cp,line);
                line.clear();
                if (line.capacity() > 16384) line.shrink_to_fit();
            }
            n = std::min<std::size_t>(pending_bytes.size(),count);
            m.write(c.arg(1),pending_bytes.data(),n);
            pending_bytes.erase(0,n);
            if (pending_bytes.empty() && pending_bytes.capacity() > 16384) pending_bytes.shrink_to_fit();
        }
        set_ready(!events.empty() || !line.empty() || !pending_bytes.empty());
        return report(c,3,n);
    }
};

Console::Console() : impl_(std::make_unique<Impl>()) {}
Console::~Console() = default;

bool Console::global(Name name) {
    return name.find("Console") != name.npos && std::ranges::find(global_api,name) != std::end(global_api);
}
bool Console::supports(Name name) {
    return name.find("Console") != name.npos &&
           (global(name) || std::ranges::find(handle_api,name) != std::end(handle_api));
}

Console::Device Console::device(Call& c, bool wide) {
    auto path = wide ? c.wide(c.arg(0)) : utf16(c.narrow(c.arg(0)));
    if (path.starts_with(u"\\\\.\\") || path.starts_with(u"\\\\?\\")) path.erase(0,4);
    if (path.size() > 7) return Device::none;
    for (auto& ch : path) if (ch >= 'a' && ch <= 'z') ch -= 'a'-'A';
    if (path == u"CONIN$") return Device::input;
    if (path == u"CONOUT$") return Device::output;
    if (path == u"CON") {
        const auto mask = Dword(c.arg(1)) & 0xc0000000u;
        if (mask == 0x80000000u) return Device::input;
        if (mask == 0x40000000u) return Device::output;
        throw FileError(87,"ambiguous console direction");
    }
    return Device::none;
}

void Console::detach() {
    Lock lock(impl_->mutex);
    impl_->detached = true;
    impl_->publish(lock);
}

WaitSource Console::wait_source(std::function<void()> wake) {
    Lock lock(impl_->mutex);
    impl_->wake = std::move(wake);
    if (!impl_->signaled) impl_->signaled = std::make_shared<std::atomic_bool>(impl_->ready_flag_);
    return {[flag=impl_->signaled] { return flag->load(std::memory_order_acquire); }};
}

Va Console::settings(Name name, Call& c) {
    Lock lock(impl_->mutex);
    if (impl_->detached) throw FileError(6,"detached console");
    if (name.ends_with("CP")) {
        auto& cp = name.ends_with("OutputCP") ? impl_->output_cp : impl_->input_cp;
        if (name.starts_with("Get")) return cp;
        const auto value = Dword(c.arg(0));
        if (!Text::valid_code_page(value)) throw FileError(87,"unsupported console code page");
        cp = value;
        return 1;
    }
    if (name == "GetNumberOfConsoleFonts") return 1;
    if (name == "GetNumberOfConsoleMouseButtons") { c.memory.write<Dword>(c.arg(0),3); return 1; }
    if (name == "GetConsoleDisplayMode") { c.memory.write<Dword>(c.arg(0),0); return 1; } // windowed
    if (name == "GetConsoleSelectionInfo") { // flags, anchor, rectangle: nothing is selected
        c.memory.write(c.arg(0),std::array<Dword,4>{});
        return 1;
    }
    const bool wide = name.ends_with('W');
    if (name.starts_with("SetConsoleTitle")) {
        impl_->title = wide ? c.wide(c.arg(0)) : Text::decode_bytes(impl_->input_cp,c.narrow(c.arg(0)));
        return 1;
    }
    const auto capacity = Dword(c.arg(1));
    auto write = [&](const auto& text) -> Va {
        if (text.size() >= capacity) return 0;
        c.memory.write(c.arg(0),text.c_str(),(text.size()+1)*sizeof(text[0]));
        return text.size();
    };
    if (name.starts_with("GetConsoleOriginalTitle")) // the title the console was created with
        return wide ? write(std::u16string{}) : write(std::string{});
    return wide ? write(impl_->title) : write(Text::encode_bytes(impl_->input_cp,impl_->title));
}

Console::ScreenPtr Console::active_screen() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->active();
}

Console::ScreenPtr Console::create_screen(Call& c) const { // (access, share, attributes, flags, reserved)
    if (Dword(c.arg(3)) != 1 || c.arg(4)) throw FileError(87,"only text-mode screen buffers exist");
    std::lock_guard lock(impl_->mutex);
    if (impl_->detached) throw FileError(6,"detached console");
    const auto model = impl_->active();
    auto screen = std::make_shared<Screen>();
    screen->color = screen->popup = screen->initial_color = model->color;
    screen->palette = model->palette;
    screen->window = {0,0,std::int16_t(model->window.right-model->window.left),
                      std::int16_t(model->window.bottom-model->window.top)};
    screen->width = screen->window.right+1;
    screen->height = screen->window.bottom+1;
    return screen;
}

Va Console::invoke(Name name, Call& c, Device device, unsigned access, Cancellation& stop, const ScreenPtr& screen) {
    const bool input = device == Device::input;
    std::optional<Cancellation::Wake> interrupt;
    if (input && (name.starts_with("Read") || name.starts_with("Wait")))
        interrupt.emplace(stop,[this] {
            std::lock_guard lock(impl_->mutex);
            impl_->changed.notify_all();
        });
    Lock lock(impl_->mutex);
    if (impl_->detached) throw FileError(6,"detached console");
    if (name == "GetFileType") return 2;
    if (name == "VerifyConsoleIoHandle") return 1;
    if (name == "GetConsoleMode" || name == "SetConsoleMode") {
        require(access & generic_read);
        auto& mode = input ? impl_->input_mode : screen->mode;
        if (name == "GetConsoleMode") c.memory.write(c.arg(1),mode);
        else {
            const auto value = Dword(c.arg(1));
            if ((input && (value & echo) && !(value & line_mode)) || (value & ~(input ? 0xffu : 3u)))
                throw FileError(87,"unsupported console mode");
            mode = value;
        }
        return 1;
    }
    if (name.starts_with("WaitForSingleObject")) {
        if (!input) throw FileError(6,"console wait needs input");
        require(access & (generic_read | 0x100000));
        const auto timeout = Dword(c.arg(1));
        const auto ready = [&] { return stop.stop_requested() || impl_->ready_flag_; };
        if (timeout == UINT32_MAX) impl_->changed.wait(lock,ready);
        else if (!impl_->changed.wait_for(lock,std::chrono::milliseconds(timeout),ready)) return 258;
        impl_->check_active(stop);
        return 0;
    }
    return input ? impl_->input(lock,name,c,access,stop) : impl_->output(name,c,access,screen);
}

} // namespace transmute::win64
