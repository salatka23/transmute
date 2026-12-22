#include "win64/media/core.hpp"

#include <algorithm>

// The MCIWnd window class of msvfw32: a player in a window, driven by
// messages and built on MCI command strings.
namespace transmute::win64::media {
namespace {

constexpr Dword no_auto_window = 1, no_bar = 2, no_auto_movie = 4, show_name = 0x10, show_position = 0x20, show_mode = 0x40, tells_mode = 0x100,
                tells_position = 0x200, tells_size = 0x400, tells_media = 0x800, tells_error = 0x1000, quiet = 0x4000, ansi_media = 0x80;
constexpr Dword user = 0x400;
constexpr Long bar_height = 28;
constexpr Dword play_button = 100, slider = 101, timer_id = 1;

struct Player {
    std::u16string file, device, answer; // `answer`: what the last string command returned
    Dword id{}, error{};
    Dword zoom{100}, active{500}, inactive{2000};
    bool repeat{}, has_window{};
    Dword mode{524};
    Long position{-1};
    Va owner{}, bar_button{}, bar_slider{};
    std::array<Long, 2> size{}; // of the picture
};
struct Players : State {
    std::map<Va, std::shared_ptr<Player>> windows;
    Va creating{}; // the Unicode file name MCIWndCreate passes along
    bool registered{};
};

Va send(Context& x, Va window, Dword message, Va first = 0, Va second = 0) { return x.user("SendMessageW", window, message, first, second); }

struct Session {
    Context& x;
    Va window;
    std::shared_ptr<Player> p;

    std::u16string alias() const { return widen(std::to_string(window)); }
    Dword style() const { return Dword(x.user("GetWindowLongW", window, std::int64_t(-16))); }
    Va owner() const { return p->owner ? p->owner : x.user("GetParent", window); }

    // Runs a command string on this window's device.
    Dword run(std::u16string_view verb, std::u16string_view rest = {}) {
        const auto text = std::u16string(verb) + u" " + alias() + (rest.empty() ? u"" : u" ") + std::u16string(rest);
        return raw(text);
    }
    Dword raw(const std::u16string& text) {
        constexpr unsigned limit = 512;
        Scratch memory(x, 2 * limit + 2 * text.size() + 2);
        x.memory.write(memory + 2 * limit, text.c_str(), 2 * text.size() + 2);
        const auto error = Dword(x.system("winmm.dll", "mciSendStringW", memory + 2 * limit, Va(memory), limit, window));
        p->answer = error ? u"" : x.text(memory, true);
        return error;
    }
    std::u16string ask(std::u16string_view verb, std::u16string_view rest) { return run(verb, rest) ? std::u16string{} : p->answer; }
    Long ask_number(std::u16string_view verb, std::u16string_view rest) {
        Long n = 0;
        for (const auto c : ask(verb, rest)) {
            if (c < u'0' || c > u'9') break;
            n = Long(Dword(n) * 10 + (c - u'0'));
        }
        return n;
    }
    bool can(std::u16string_view what) { return p->id && ask(u"capability", what) == u"true"; }

    // Remembers and reports the outcome of a command the user gave.
    Dword done(Dword error) {
        p->error = error;
        if (!error) return 0;
        const auto s = style();
        if (s & tells_error) send(x, owner(), user + 205, window, error);
        if (!(s & quiet)) {
            Scratch text(x, 512);
            x.system("winmm.dll", "mciGetErrorStringW", error, Va(text), 256);
            x.user("MessageBoxW", window, text, 0, 0x30);
        }
        return error;
    }

    // Tells the owner and the bar what changed.
    void update() {
        const auto s = style();
        const auto mode = p->id ? mode_number(ask(u"status", u"mode")) : 524;
        if (mode != p->mode) {
            p->mode = mode;
            if (s & tells_mode) send(x, owner(), user + 200, window, mode);
            if (p->bar_button) set_text(p->bar_button, mode == 526 ? u"Stop" : u"Play");
            x.user("SetTimer", window, timer_id, mode == 526 ? p->active : p->inactive, 0);
        }
        const auto position = p->id ? ask_number(u"status", u"position") : 0;
        if (position != p->position) {
            p->position = position;
            if (s & tells_position) send(x, owner(), user + 201, window, Dword(position));
            if (p->bar_slider) send(x, p->bar_slider, user + 5, 1, Dword(position)); // TBM_SETPOS
        }
        if (s & (show_name | show_position | show_mode)) caption(s);
    }
    static Dword mode_number(std::u16string_view name) {
        constexpr std::u16string_view names[]{u"not ready", u"stopped", u"playing", u"recording", u"seeking", u"paused", u"open"};
        const auto it = std::ranges::find(names, name);
        return it == std::end(names) ? 524 : Dword(524 + (it - names));
    }
    void set_text(Va target, std::u16string_view text) {
        Scratch memory(x, 2 * text.size() + 2);
        put_text(x.memory, memory, text.size() + 1, text, true);
        x.user("SetWindowTextW", target, memory);
    }
    void caption(Dword s) {
        std::u16string text;
        if (s & show_name) text = p->file.substr(p->file.find_last_of(u"\\/") + 1);
        if (s & (show_position | show_mode) && p->id) {
            text += text.empty() ? u"(" : u" (";
            if (s & show_position) text += ask(u"status", u"position");
            if (s & show_mode) text += (s & show_position ? u" - " : u"") + ask(u"status", u"mode");
            text += u")";
        }
        set_text(window, text);
    }

    // Puts the picture and the bar where they belong.
    void layout() {
        Scratch cell(x, 16);
        x.user("GetClientRect", window, cell);
        const auto r = x.memory.read<std::array<Long, 4>>(cell);
        const auto bar = p->bar_button ? bar_height : 0;
        const auto height = std::max(r[3] - bar, 0);
        if (p->bar_button) {
            x.user("MoveWindow", p->bar_button, 0, height, 48, bar, 1);
            x.user("MoveWindow", p->bar_slider, 48, height, std::max(r[2] - 48, 0), bar, 1);
        }
        if (p->has_window && !(style() & no_auto_movie)) put(u"destination", {0, 0, r[2], height});
    }
    Dword put(std::u16string_view what, std::array<Long, 4> r) {
        auto text = std::u16string(what) + u" at";
        for (const auto v : r) text += u" " + widen(std::to_string(v));
        return run(u"put", text);
    }
    // Makes the window as large as the zoomed picture.
    void resize() {
        const auto s = style();
        if (s & no_auto_window) return layout();
        const auto bar = p->bar_button ? bar_height : 0;
        Long width = p->has_window ? p->size[0] * Long(p->zoom) / 100 : 300, height = p->has_window ? p->size[1] * Long(p->zoom) / 100 : 0;
        Scratch cell(x, 16);
        x.memory.write(cell, std::array<Long, 4>{0, 0, width, height + bar});
        x.user("AdjustWindowRect", cell, s, 0);
        const auto r = x.memory.read<std::array<Long, 4>>(cell);
        x.user("SetWindowPos", window, 0, 0, 0, r[2] - r[0], r[3] - r[1], 0x16); // NOMOVE|NOZORDER|NOACTIVATE
        layout();
        if (s & tells_size) send(x, owner(), user + 202, window);
    }
    void set_bar(bool on) {
        if (on == (p->bar_button != 0)) return;
        if (!on) {
            const auto a = std::exchange(p->bar_button, 0), b = std::exchange(p->bar_slider, 0);
            x.user("DestroyWindow", a);
            x.user("DestroyWindow", b);
            return;
        }
        Scratch names(x, 128);
        x.memory.write(names, u"button", 14);
        x.memory.write(names + 16, u"msctls_trackbar32", 36);
        x.memory.write(names + 64, u"Play", 10);
        p->bar_button = x.user("CreateWindowExW", 0, names, names + 64, 0x50000000, 0, 0, 48, bar_height, window, play_button, 0, 0);
        x.system("comctl32.dll", "InitCommonControls");
        p->bar_slider = x.user("CreateWindowExW", 0, names + 16, 0, 0x50000000, 48, 0, 100, bar_height, window, slider, 0, 0);
        if (p->bar_slider) send(x, p->bar_slider, user + 8, 1, ask_number(u"status", u"length")); // TBM_SETRANGEMAX
    }

    void close() {
        if (!p->id) return;
        run(u"close");
        p->id = 0;
        p->has_window = false;
        p->file.clear();
        p->device.clear();
        p->size = {};
    }
    void media_changed() {
        const auto s = style();
        if (!(s & tells_media)) return;
        Scratch text(x, 4 * p->file.size() + 2);
        put_text(x.memory, text, 4 * p->file.size() + 1, p->file, !(s & ansi_media));
        send(x, owner(), user + 203, window, text);
    }
    Dword open(const std::u16string& name) {
        close();
        if (name.empty()) {
            media_changed();
            return 0;
        }
        const auto text = u"open \"" + name + u"\" alias " + alias();
        auto error = raw(text);
        // A name that says nothing: whichever device can play the file.
        for (const auto type : {u" type avivideo", u" type waveaudio", u" type mpegvideo"})
            if (error == 263 || error == 281 || error == 296) error = raw(text + type);
        if (error) return done(error);
        p->file = name;
        p->error = 0;
        Scratch id(x, 32);
        put_text(x.memory, id, 16, alias(), true);
        p->id = Dword(x.system("winmm.dll", "mciGetDeviceIDW", Va(id)));
        p->device = ask(u"capability", u"device type");
        run(u"set", u"time format frames") == 0 || run(u"set", u"time format ms");
        if (can(u"has video") && !run(u"window", u"handle " + alias())) {
            p->has_window = true;
            const auto r = rect(u"source");
            p->size = {r[2], r[3]};
        }
        if (p->bar_slider) send(x, p->bar_slider, user + 8, 1, ask_number(u"status", u"length"));
        p->position = -1;
        p->mode = 524;
        resize();
        media_changed();
        update();
        return 0;
    }
    std::array<Long, 4> rect(std::u16string_view what) {
        std::array<Long, 4> r{};
        const auto text = ask(u"where", what);
        std::size_t i = 0;
        bool negative = false;
        for (const auto c : text) {
            if (c == u' ') { if (negative) r[i] = -r[i]; negative = false; if (++i == 4) break; }
            else if (c == u'-') negative = true;
            else r[i] = r[i] * 10 + (c - u'0');
        }
        return r;
    }
    Dword play(std::u16string_view extra) {
        const bool again = p->repeat && p->has_window;
        const auto e = done(run(u"play", std::u16string(extra) + (again ? u" repeat" : u"")));
        update();
        return e;
    }
    // A command given without the device: "seek to start".
    Dword command(const std::u16string& text) {
        const auto space = text.find(u' ');
        const auto e = done(run(text.substr(0, space), space == text.npos ? u"" : text.substr(space + 1)));
        if (p->id) update();
        return e;
    }
    Va copy(const std::u16string& text, bool wide) {
        if (x.arg(3)) put_text(x.memory, x.arg(3), x.u32(2), text, wide);
        return text.empty();
    }
};

Va window_procedure(Context& x) {
    const auto window = x.arg(0), first = x.arg(2), second = x.arg(3);
    const auto message = x.u32(1);
    auto& all = x.core.state<Players>();
    if (message == 0x0081) all.windows[window] = std::make_shared<Player>(); // WM_NCCREATE
    const auto it = all.windows.find(window);
    if (it == all.windows.end()) return x.user("DefWindowProcW", window, message, first, second);
    Session s{x, window, it->second};
    auto& p = *s.p;
    switch (message) {
    case 0x0001: { // WM_CREATE
        const auto file = x.memory.read<Va>(second);
        if (!(s.style() & no_bar)) s.set_bar(true);
        x.user("SetTimer", window, timer_id, p.inactive, 0);
        if (file) {
            const auto parent = x.user("GetParent", window);
            const bool wide = file == all.creating || (parent && Dword(x.user("IsWindowUnicode", parent)));
            send(x, window, wide ? user + 252 : user + 153, 0, file);
        } else {
            s.resize();
        }
        return 0;
    }
    case 0x0002: // WM_DESTROY
        x.user("KillTimer", window, timer_id);
        s.close();
        break;
    case 0x0082: // WM_NCDESTROY
        all.windows.erase(window);
        break;
    case 0x0005: s.layout(); return 0;                          // WM_SIZE
    case 0x0113: if (first == timer_id) { s.update(); return 0; } break; // WM_TIMER
    case 0x0111: // WM_COMMAND
        if (Word(first) == play_button && p.id) {
            if (p.mode == 526) s.command(u"stop");
            else {
                if (s.ask_number(u"status", u"position") >= s.ask_number(u"status", u"length")) s.run(u"seek", u"to start");
                s.play(u"");
            }
            return 0;
        }
        break;
    case 0x0114: // WM_HSCROLL
        if (second && second == p.bar_slider && p.id) {
            const auto to = Long(send(x, p.bar_slider, user));  // TBM_GETPOS
            s.command(u"seek to " + widen(std::to_string(to)));
            return 0;
        }
        break;
    case 0x0806: s.play(u""); return p.error;                   // MCI_PLAY and its like can be sent as messages
    case 0x0808: return s.command(u"stop");
    case 0x0809: return s.command(u"pause");
    case 0x0855: return s.command(u"resume");
    case 0x0804: s.close(); s.media_changed(); return 0;
    case 0x0807: { // MCI_SEEK: a position, or MCIWND_START and MCIWND_END
        const auto to = Long(second);
        return s.command(to == -1 ? u"seek to start" : to == -2 ? u"seek to end" : u"seek to " + widen(std::to_string(to)));
    }
    case 0x080f: return s.command(u"record");
    case 0x0813: return second ? s.command(u"save \"" + x.text(second, true) + u"\"") : s.done(304);

    case user + 100: return p.id;                               // GETDEVICEID
    case user + 137: return p.id ? window : 0;                  // GETALIAS
    case user + 101: case user + 201: {                         // SENDSTRING
        const auto text = second ? x.text(second, message >= user + 200) : std::u16string{};
        return s.command(text);
    }
    case user + 138: case user + 238: return s.copy(p.answer, message >= user + 200); // RETURNSTRING
    case user + 102: case user + 202: {                         // GETPOSITION
        const auto text = p.id ? s.ask(u"status", u"position") : std::u16string{};
        s.copy(text, message >= user + 200);
        return p.id ? s.ask_number(u"status", u"position") : 0;
    }
    case user + 103: return 0;                                  // GETSTART
    case user + 104: case user + 105: return p.id ? s.ask_number(u"status", u"length") : 0; // GETLENGTH, GETEND
    case user + 106: case user + 206: {                         // GETMODE
        const auto text = p.id ? s.ask(u"status", u"mode") : u"not ready";
        s.copy(text, message >= user + 200);
        return Session::mode_number(text);
    }
    case user + 107: return s.command(u"set door open");        // EJECT
    case user + 108: p.zoom = Dword(second) ? Dword(second) : 100; s.resize(); return 0; // SETZOOM
    case user + 109: return p.zoom;
    case user + 110: return s.command(u"setaudio volume to " + widen(std::to_string(Dword(second)))); // SETVOLUME
    case user + 111: return p.id ? s.ask_number(u"status", u"volume") : 0;
    case user + 112: return s.command(u"set speed " + widen(std::to_string(Dword(second))));          // SETSPEED
    case user + 113: return 1000;
    case user + 114: p.repeat = Dword(second); return 0;        // SETREPEAT
    case user + 115: return p.repeat;
    case user + 118: return s.run(u"realize");                  // REALIZE
    case user + 119: case user + 219: {                         // SETTIMEFORMAT
        const auto e = s.done(s.run(u"set", u"time format " + (second ? x.text(second, message >= user + 200) : std::u16string{})));
        if (!e && p.bar_slider) send(x, p.bar_slider, user + 8, 1, s.ask_number(u"status", u"length"));
        return e;
    }
    case user + 120: case user + 220: {                         // GETTIMEFORMAT
        const auto text = p.id ? s.ask(u"status", u"time format") : std::u16string{};
        s.copy(text, message >= user + 200);
        constexpr std::u16string_view names[]{u"milliseconds", u"hms", u"msf", u"frames"};
        const auto n = std::ranges::find(names, text);
        return n == std::end(names) ? text == u"samples" ? 9 : text == u"bytes" ? 8 : 0 : Va(n - names);
    }
    case user + 121: s.layout(); x.user("InvalidateRect", window, 0, 1); return 0; // VALIDATEMEDIA
    case user + 122: return s.play(u"from " + widen(std::to_string(Dword(second))));  // PLAYFROM
    case user + 123: return s.play(u"to " + widen(std::to_string(Dword(second))));    // PLAYTO
    case user + 139: return s.done(274);                        // PLAYREVERSE
    case user + 124: case user + 224: return s.copy(p.file, message >= user + 200);   // GETFILENAME
    case user + 125: case user + 225: return s.copy(p.device, message >= user + 200); // GETDEVICE
    case user + 128: case user + 228: {                         // GETERROR
        if (second && first) x.system("winmm.dll", message >= user + 200 ? "mciGetErrorStringW" : "mciGetErrorStringA", p.error, second, first);
        return p.error;
    }
    case user + 129: p.active = Word(first); p.inactive = Word(second); return 0; // SETTIMERS
    case user + 130: p.active = Dword(first); return 0;
    case user + 131: p.inactive = Dword(first); return 0;
    case user + 132: return p.active;
    case user + 133: return p.inactive;
    case user + 134: case user + 234: {                         // NEW
        s.close();
        const auto device = second ? x.text(second, message >= user + 200) : u"waveaudio";
        const auto e = s.raw(u"open new type " + device + u" alias " + s.alias());
        if (e) return s.done(e);
        Scratch id(x, 32);
        put_text(x.memory, id, 16, s.alias(), true);
        p.id = Dword(x.system("winmm.dll", "mciGetDeviceIDW", Va(id)));
        p.device = device;
        s.update();
        return 0;
    }
    case user + 135: { // CHANGESTYLES
        const auto style = s.style();
        x.user("SetWindowLongW", window, std::int64_t(-16), (style & ~Dword(first)) | (Dword(second) & Dword(first)));
        s.set_bar(!(s.style() & no_bar));
        s.resize();
        return 0;
    }
    case user + 136: return s.style() & 0xffff;                 // GETSTYLES
    case user + 140: case user + 142:                           // GET_SOURCE, GET_DEST
        if (!second) return 0;
        {
            auto r = s.rect(message == user + 140 ? u"source" : u"destination");
            r[2] += r[0];
            r[3] += r[1];
            x.memory.write(second, r);
        }
        return 0;
    case user + 141: case user + 143: {                         // PUT_SOURCE, PUT_DEST
        if (!second) return 0;
        const auto r = x.memory.read<std::array<Long, 4>>(second);
        return s.done(s.put(message == user + 141 ? u"source" : u"destination", {r[0], r[1], r[2] - r[0], r[3] - r[1]}));
    }
    case user + 144: return s.can(u"can play");
    case user + 145: return p.has_window;
    case user + 146: return s.can(u"can record");
    case user + 147: return s.can(u"can save");
    case user + 148: return s.can(u"can eject");
    case user + 149: return 0;
    case user + 152: p.owner = first; return 0;                 // SETOWNER
    case user + 153: case user + 252: return s.open(second ? x.text(second, message == user + 252) : std::u16string{}); // OPEN
    }
    return x.user("DefWindowProcW", window, message, first, second);
}

bool register_class(Context& x) {
    auto& all = x.core.state<Players>();
    if (all.registered) return true;
    constexpr std::u16string_view name = u"MCIWndClass";
    Scratch c(x, 72 + 32);
    x.memory.write(c + 72, name.data(), 2 * name.size() + 2);
    x.memory.write<Dword>(c, 0x4008); // CS_GLOBALCLASS|CS_DBLCLKS
    x.memory.write<Va>(c + 8, x.core.service("media", "MciWnd"));
    x.memory.write<Va>(c + 24, x.kernel("GetModuleHandleW", 0));
    x.memory.write<Va>(c + 40, x.user("LoadCursorW", 0, 32512));
    x.memory.write<Va>(c + 48, x.gdi("GetStockObject", 4)); // BLACK_BRUSH
    x.memory.write<Va>(c + 64, c + 72);
    return all.registered = Word(x.user("RegisterClassW", c)) != 0;
}
Va MCIWndRegisterClass(Context& x) { return register_class(x); }

template<bool Wide> Va MCIWndCreate(Context& x) {
    constexpr Dword child = 0x40000000, popup = 0x80000000;
    const auto parent = x.arg(0);
    register_class(x);
    auto style = x.u32(2) | 0x06000000;       // CLIPSIBLINGS|CLIPCHILDREN
    if (!(x.u32(2) & 0xffff0000)) style |= parent ? 0x50800000 : 0x10cf0000; // VISIBLE|CHILD|BORDER, VISIBLE|OVERLAPPEDWINDOW
    std::optional<Scratch> text;
    Va file = x.arg(3);
    if (file && !Wide) {
        const auto name = x.text(file, false);
        text.emplace(x, 2 * name.size() + 2);
        file = *text;
        x.memory.write(file, name.c_str(), 2 * name.size() + 2);
    }
    constexpr std::u16string_view name = u"MCIWndClass";
    Scratch c(x, 32);
    x.memory.write(c, name.data(), 2 * name.size() + 2);
    auto& creating = x.core.state<Players>().creating;
    const auto saved = std::exchange(creating, file);
    const bool numbered = parent && (style & child || !(style & popup));
    const auto window = x.user("CreateWindowExW", 0, c, 0, style, 0, 0, 300, 0, parent, numbered ? 66 : 0, x.arg(1), file);
    creating = saved;
    return window;
}

} // namespace

std::span<const Export> mciwnd_exports() {
    static constexpr Export exports[] = {
        {"msvfw32.dll", "MCIWndRegisterClass", MCIWndRegisterClass}, {"msvfw32.dll", "MCIWndCreateA", MCIWndCreate<false>},
        {"msvfw32.dll", "MCIWndCreateW", MCIWndCreate<true>}, {"msvfw32.dll", "MCIWndCreate", MCIWndCreate<false>},
        {"media", "MciWnd", window_procedure},
    };
    return exports;
}

} // namespace transmute::win64::media
