#include "win64/gui/gui.hpp"
#include "win64/gui/handles.hpp"
#include "win64/gui/offscreen.hpp"
#include "win64/gui/presentation.hpp"
#include "win64/gui/edit.hpp"
#include "win64/gui/message_acp.hpp"
#include "win64/gui/desktop.hpp"
#include "win64/gui/display.hpp"
#include "win64/gui/status.hpp"
#include "win64/gui/font.hpp"
#include "win64/gui/menus.hpp"
#include "win64/gui/bitmaps.hpp"
#include "win64/gui/controls.hpp"
#include "win64/gui/list_view.hpp"
#include "win64/gui/listbox.hpp"
#include "win64/gui/tree.hpp"
#include "win64/gui/progress.hpp"
#include "win64/gui/updown.hpp"
#include "win64/gui/rebar.hpp"
#include "win64/gui/combo.hpp"
#include "win64/gui/control.hpp"
#include "win64/gui/button_face.hpp"
#include "win64/gui/classes.hpp"
#include "win64/gui/tooltips.hpp"
#include "win64/gui/events.hpp"
#include "win64/gui/input_method.hpp"
#include "win64/gui/theme.hpp"
#include "win64/gui/font_resources.hpp"
#include "win64/gui/gdi_text.hpp"
#include "win64/gui/dialogs.hpp"
#include "win64/gui/message_box.hpp"
#include "win64/gui/property_sheet.hpp"
#include "win64/gui/file_dialog.hpp"
#include "win64/gui/regions.hpp"
#include "win64/gui/spooler.hpp"
#include "win64/gui/characters.hpp"
#include "win64/gui/scratch.hpp"
#include "win64/gui/stations.hpp"
#include "win64/gui/accessibility.hpp"
#include "win64/gui/dde.hpp"
#include "win64/gui/metafiles.hpp"
#include "win64/gui/glyphs.hpp"
#include "win64/gui/dib.hpp"
#include "win64/gui/gdi_paths.hpp"
#include "win64/gui/gdi_extras.hpp"
#include "win64/gui/gdi_text_info.hpp"
#include "win64/gui/richedit_com.hpp"
#include "win64/gui/user_services.hpp"
#include "win64/gui/raw_input.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <thread>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {

using Word = std::uint32_t;
using offscreen::Color;
using offscreen::Rect;
using regions::Region;
using regions::bounds;
using regions::intersection;
using regions::subtract;

enum : Word {
    create = 1, destroy = 2, move = 3, size = 5, gain_focus = 7, kill_focus = 8,
    set_text = 12, get_text = 13, text_length = 14,
    paint = 15, close = 16, quit = 18, erase_background = 20, wm_show_window = 24,
    position_changing = 70, position_changed = 71,
    nc_create = 129, nc_destroy = 130, nc_calc_size = 131, command = 0x111
};
constexpr Word visible = 0x10000000, child_style = 0x40000000, popup_style = 0x80000000;
constexpr bool is_child(Word style) { return (style & (child_style | popup_style)) == child_style; }
constexpr Word minimized = 0x20000000, maximized = 0x01000000, disabled = 0x08000000;
constexpr Word invalid_color = 0xffffffff;

// Win64 structures live only in Memory. No HWND, HDC or pointer passed to
// a window procedure can be interpreted as a native AppKit object.
struct MdiCreate { Va klass, title, owner; int x, y, width, height; Word style, pad; Va param; }; // MDICREATESTRUCT
struct CreateInfo {
    Va param{}, instance{}, menu{}, parent{};
    int height{}, width{}, y{}, x{};
    Word style{}, pad{};
    Va title{}, klass{};
    Word extended{}, tail{};
};
struct Message {
    Va hwnd{};
    Word id{}, pad{};
    Va w{}, l{};
    Word time{};
    int x{}, y{};
    Word reserved{};
};
// Keep the source encoding outside the public MSG. An ANSI caller must
// be able to peek an individual posted byte before the next byte exists.
struct Posted : Message {
    bool ansi{};
    Posted(Message m,bool narrow=false) : Message(m),ansi(narrow) {}
};
// CWPSTRUCT and CWPRETSTRUCT use 64-bit WPARAM, LPARAM and LRESULT.
// Guest hooks observe copies. Their edits cannot replace the sent message.
struct Sent {
    Va l, w;
    Word message, pad;
    Va hwnd;
};
struct Returned {
    Va result;
    Sent sent;
};
static_assert(sizeof(Sent) == 32 && sizeof(Returned) == 40);

struct WindowPos {
    Va hwnd{}, after{};
    int x{}, y{}, width{}, height{};
    Word flags{}, pad{};
};
using gdi::Point;
static_assert(sizeof(WindowPos) == 40 && sizeof(Point) == 8);
struct Paint {
    Va dc{};
    Word erase{};
    Rect area{};
    Word restore{}, update{};
    std::uint8_t reserved[32]{};
    Word pad{};
};
static_assert(sizeof(CreateInfo) == 80);
static_assert(sizeof(Message) == 48 && sizeof(Paint) == 72 && sizeof(Rect) == 16);

Word now_ms() {
    using namespace std::chrono;
    return Word(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

Rect shifted(Rect r, int x, int y) {
    return {int(Word(r.left) + Word(x)), int(Word(r.top) + Word(y)),
            int(Word(r.right) + Word(x)), int(Word(r.bottom) + Word(y))};
}

// Windows accepts any position and size, and keeps what fits.
Rect placed(int x, int y, int width, int height) {
    constexpr int far = 1 << 24;
    x = std::clamp(x, -far, far);
    y = std::clamp(y, -far, far);
    return {x, y, x + std::clamp(width, 0, 65535), y + std::clamp(height, 0, 65535)};
}

// The bitmap behind a window. A larger window has pixels for its first
// part only.
Point backing(int width, int height) {
    width = std::clamp(width, 1, 8192);
    return {width, std::clamp(height, 1, std::min(8192, 16 * 1024 * 1024 / width))};
}

std::u16string folded(std::u16string text) {
    for (auto& ch : text) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    return text;
}

Va fail(Call& c, Word error, Va result = 0) {
    c.error(error);
    return result;
}

Va copy_text(Call& c, Va target, int count, std::u16string_view text) {
    if (!target || count <= 0) return 0;
    auto length = std::min(text.size(), std::size_t(count - 1));
    if (length) c.memory.write(target, text.data(), length * 2);
    c.memory.write(target + length * 2, char16_t{});
    return length;
}

Va narrow_text(Call& c, Va target, int count, std::u16string_view text) {
    if (!target || count<=0) return 0;
    auto bytes=acp::encode(text);
    if (bytes.size()>=std::size_t(count)) {
        auto n=std::size_t(count-1);
        while (n && (bytes[n]&0xc0)==0x80) --n;
        bytes.resize(n);
    }
    c.memory.write(target,bytes.c_str(),bytes.size()+1);
    return bytes.size();
}

struct Subclass {
    Va proc, key, data, order;
};

template<class T>
struct Box {
    std::unique_ptr<T> ptr;
    explicit operator bool() const noexcept { return static_cast<bool>(ptr); }
    T& operator*() const noexcept { return *ptr; }
    T* operator->() const noexcept { return ptr.get(); }
    T* get() const noexcept { return ptr.get(); }
    template<class... Args>
    T& emplace(Args&&... args) {
        ptr = std::make_unique<T>(std::forward<Args>(args)...);
        return *ptr;
    }
    Box& operator=(T value) {
        ptr = std::make_unique<T>(std::move(value));
        return *this;
    }
    Box& operator=(std::optional<T> value) {
        if (value) ptr = std::make_unique<T>(std::move(*value));
        else ptr.reset();
        return *this;
    }
    void reset() noexcept { ptr.reset(); }
};

struct Window {
    // Capture guest identity before publishing the HWND. The backing-only
    // desktop DC has no HWND and is never registered in the shared map.
    const Word process_id,thread_id;
    explicit Window(Word pid=0,Word tid=0) : process_id(pid),thread_id(tid) {}

    window_classes::Ref registration;
    std::uint64_t serial{}; // counts created windows
    Va hwnd{}, proc{}, instance{}, menu{}, user{}, system_menu{};
    // `parent` is set for a window inside another one, whatever its style;
    // a top-level window has the desktop as parent (0) and may have an owner.
    Va parent{}, owner{};
    Va above() const { return parent ? parent : owner; } // gets its notifications
    Va dpi_context{};
    Va control_font{};
    Va combo_owner{};            // the combo box that a ComboLBox belongs to
    Va own_dc{};                 // CS_OWNDC: keeps its state between uses
    std::array<Va, 3> icons{};   // WM_SETICON: small, big, small2
    Word atom{}, style{}, extended{}, control{}, affinity{};
    // The encodings of the window procedure and of DWLP_DLGPROC.
    bool ansi{}, dialog_ansi{}, restore_maximized{};
    bool erase{}, destroying{}, internal_paint{}, frame_dirty{};
    bool hidden_by_owner{};      // ShowOwnedPopups(owner, FALSE) hid it
    bool frozen{};               // a control after WM_SETREDRAW(FALSE)
    bool orphan{};               // the thread of its parent or owner has ended
    // Created with (or moved under) HWND_MESSAGE: never enumerated, shown,
    // hit-tested or broadcast to; it exists to receive messages.
    bool message_only{};
    std::u16string title, name;
    acp::Stream characters;
    std::map<std::pair<Word, std::u16string>, Va> properties;
    std::vector<Subclass> subclasses;
    std::set<Word> allowed_messages;
    std::vector<std::uint8_t> extra;
    Region dirty;
    // The client area in its own coordinates and in those of the parent's
    // client area (a top-level window: the screen), and the whole window
    // with its frame. The surface holds only the client area; the frame
    // takes space and receives messages, but is not drawn.
    Rect deferred_paint{}, area{}, screen{}, outer{}, normal{};
    std::optional<Word> touch;   // RegisterTouchWindow flags
    std::optional<Point> icon_at; // where the minimized window is or was
    buttons::State button;
    std::array<events::Scroll, 2> scroll;
    // SetWindowRgn: the system-owned window region in window coordinates.
    Box<std::vector<offscreen::Rect>> shape;
    std::unique_ptr<offscreen::Surface> surface;
    Box<dialogs::State> dialog;
    Box<dialogs::Task> task;
    std::shared_ptr<sheets::Sheet> sheet;
    Box<buttons::Face> face_state;
    Box<Edit> edit;
    Box<StatusBar> status;
    Box<theme::State> theme_state;
    Box<controls::Tooltips> tips;
    std::unique_ptr<lists::View> list;
    std::unique_ptr<controls::ListBox> list_box;
    std::unique_ptr<controls::Tree> tree;
    Box<controls::Progress> progress;
    Box<controls::UpDown> updown;
    std::shared_ptr<lists::Header> header;
    std::unique_ptr<controls::Rebar> rebar;
    std::shared_ptr<controls::Combo> combo;
    std::unique_ptr<richedit::Control> rich;
    std::unique_ptr<controls::Control> custom; // the classes of controls.cpp
    std::unique_ptr<Staging> kept;             // guest copy of data it returned
    // FindText/ReplaceText: the guest FINDREPLACE record and its owner.
    struct Find { Va record{}, owner{}; bool replace{}, ansi{}; };
    Box<Find> find;
    // MDIClient: CLIENTCREATESTRUCT values and the active child.
    struct Mdi {
        Va window_menu{}, frame_menu{}, active{};
        Word first_child{}, bars{};
        Va augmented{};       // the frame menu that shows the maximized child's buttons
        bool measuring{};     // a request to recompute the scroll ranges is queued
    };
    Box<Mdi> mdi;
    std::unique_ptr<user_services::Extra> more;

    buttons::Face& face() { return face_state ? *face_state : face_state.emplace(); }
    theme::State& theme() { return theme_state ? *theme_state : theme_state.emplace(); }
    const theme::State* theme_if() const { return theme_state.get(); }

    void invalidate(Rect rect, bool clear) {
        rect = intersection(area, rect);
        if (rect.empty()) return;
        subtract(dirty, rect);
        dirty.push_back(rect);
        erase |= clear;
    }
};
using Hwnd = std::shared_ptr<Window>;

using gdi::Pen;

struct DcState {
    Region clip;
    Region system{};
    std::optional<Region> application{}, meta{};

    Color ink{}, background{0xffffff};
    int stretch{1};
    int colour_management{1}; // ICM_OFF
    Word align{};
    gdi::DrawingState drawing{};
    Va bitmap{};
    Va font{gdi::stock + 13}, pen{gdi::stock + 7}, brush{gdi::stock};
    gdi::Point brush_origin{};
    Va palette{gdi::stock + 15}; // DEFAULT_PALETTE
};

struct Dc : DcState {
    Hwnd window;
    std::optional<Region> desktop_constraint;
    Va initial_bitmap{};
    bool painting{}, suppressed{}, bypass{};
    std::vector<DcState> saved;

    Dc(Hwnd win, Region area, bool paint)
        : DcState{std::move(area)}, window(std::move(win)), painting(paint) {
        if (window && window->shape) clip = regions::combine(clip, *window->shape, 1);
        system = clip;
    }

    unsigned select(std::optional<Region> selection) {
        auto result = suppressed ? Region{} : selection ? regions::combine(system, *selection, 1) : system;
        if (meta) result = regions::combine(result, *meta, 1);
        application = std::move(selection);
        clip = std::move(result);
        return regions::kind(clip);
    }

    bool contains(int x, int y) const {
        return std::any_of(clip.begin(), clip.end(), [&](Rect r) { return r.contains(x, y); });
    }
};

} // namespace

struct Gui::Impl {
    GuiStats stats;
    ResourceApi* resources;
    Files* files{};
    // CommDlgExtendedError is per thread.
    static inline thread_local Word dialog_error{};
    handles::Table table;
    Menus menus;
    InputMethod input;
    gdi::Bitmaps bitmaps;
    window_classes::Registry class_table;
    handles::Sequence<Hwnd> windows{table};
    std::vector<Va> order;       // from front to back
    std::uint64_t created{};
    Va update_lock{};
    // GetForegroundWindow, and the thread that receives keyboard input.
    Va foreground{};
    Word foreground_thread{};
    handles::Map<std::vector<WindowPos>> deferred{table};
    std::map<std::u16string, Word> registered;
    std::atomic<Word> common_controls{};
    desktop::Display display_state;
    desktop::Awareness awareness;
    Va display_revision{};
    Hwnd desktop_dc;
    handles::Map<Dc> dcs{table};
    handles::Map<Region> shapes{table};
    handles::Map<Color> brushes{table};
    // Hatched and pattern brushes keep their LOGBRUSH style and data.
    struct Patterned { gdi::Pattern tile; Word style{}; Va data{}; };
    std::map<Va, Patterned> patterns;
    // Logical palettes hold PALETTEENTRY values (red, green, blue, flags
    // bytes). The display is true colour: realizing changes no pixels.
    handles::Map<std::vector<Word>> palettes{table};
    std::set<Va> display_dcs;  // CreateDC/CreateIC screen DCs, freed by DeleteDC
    handles::Map<Pen> pens{table};
    // ExtCreatePen's full description, for GetObject's EXTLOGPEN.
    struct ExtPen { Word style, width, brush_style, color; Va hatch; std::vector<Word> dashes; std::optional<gdi::Pattern> tile; };
    std::map<Va, ExtPen> ext_pens;
    // Metafile DCs record into a raster; closing one yields EMF or WMF bytes.
    struct Recording {
        Va bitmap{}, old{}, bits{};
        int width{}, height{}, left{}, top{};
        bool enhanced{}, framed{};
        metafiles::Box frame{};
        std::u16string description;
    };
    std::map<Va, Recording> recordings;
    struct Metafile { bool enhanced{}; metafiles::Bytes bytes; };
    handles::Map<Metafile> metafile_objects{table};
    struct EnumMapping { double x{}, y{}, scale_x{1}, scale_y{1}; };
    std::vector<EnumMapping> enum_mappings;
    struct PropertyPage { Va bytes; bool ansi; };
    std::map<Va, PropertyPage> property_pages; // by HPROPSHEETPAGE, the guest copy
    handles::Map<gdi::Font> fonts{table};
    richedit::Services rich_services;
    struct Chain {
        Va hwnd, before;
    };
    // The subclass and hook frames being executed describe this thread's
    // own nested calls. Other threads run their own chains concurrently.
    static inline thread_local Chain active{};
    Va subclass_order{};

    // Never register host event monitors or forward hooks across guest
    // processes. Thread hooks live in the hooked thread's queue below.
    // A chain is kept in installation order: `serial` says which hook is
    // older, because a handle value does not once handles are reused.
    struct Hook { Va id, proc, serial; int type; };
    struct Hooks {
        std::vector<Hook> items;
        bool empty() const { return items.empty(); }
        std::size_t size() const { return items.size(); }
        // The newest hook installed before `serial`.
        const Hook* before(Va serial) const {
            for (auto it = items.rbegin(); it != items.rend(); ++it)
                if (it->serial < serial) return &*it;
            return nullptr;
        }
    };
    Va hook_serial{};
    // SetWinEventHook registrations, keyed by HWINEVENTHOOK.
    struct WinEventHook { Word first, last, process, thread, flags, owner; Va proc; };
    handles::Sequence<WinEventHook> win_events{table};
    struct HookFrame {
        Hooks* hooks{};
        Va before{};
    };
    static inline thread_local HookFrame observing{nullptr, 0};

    // ---- USER threading ------------------------------------------------
    // One lock serializes every window, queue and GDI structure, as the
    // Windows USER lock does. It is released whenever guest code runs on
    // the holding thread (Callout) and while that thread waits for input,
    // so a guest thread never blocks while holding it. Code that already
    // tolerates re-entrancy across a window procedure therefore also
    // tolerates other threads changing state during that call.
    struct UserLock final : Callout {
        std::mutex mutex;
        std::atomic<std::thread::id> owner{};
        unsigned depth{};
        bool held() const { return owner.load(std::memory_order_relaxed) == std::this_thread::get_id(); }
        unsigned leave() override {
            const auto token = depth;
            depth = 0;
            owner.store({}, std::memory_order_relaxed);
            mutex.unlock();
            return token;
        }
        void enter(unsigned token) override {
            mutex.lock();
            owner.store(std::this_thread::get_id(), std::memory_order_relaxed);
            depth = token;
        }
    } user;
    struct Guard {
        UserLock& lock;
        Callout* previous{};
        bool outer{};
        explicit Guard(UserLock& l) : lock(l) {
            if (lock.held()) { ++lock.depth; return; }
            lock.enter(1);
            outer = true;
            previous = std::exchange(active_callout, &lock);
        }
        ~Guard() {
            if (!outer) { --lock.depth; return; }
            active_callout = previous;
            lock.leave();
        }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
    };
    // Release the lock entirely around a host wait. No guest code runs.
    struct Unlocked {
        UserLock& lock;
        Callout* saved;
        unsigned token;
        explicit Unlocked(UserLock& l)
            : lock(l), saved(std::exchange(active_callout, nullptr)), token(l.leave()) {}
        ~Unlocked() {
            lock.enter(token);
            active_callout = saved;
        }
        Unlocked(const Unlocked&) = delete;
        Unlocked& operator=(const Unlocked&) = delete;
    };

    // A message sent to a window of another thread. The sender blocks until
    // `replied` (SendMessage, SendMessageTimeout) or continues at once
    // (SendNotifyMessage, SendMessageCallback). The receiver delivers it
    // while it retrieves or waits for messages, or itself sends one.
    struct Transfer {
        // `activation`: the receiver changes its own active window to `hwnd`.
        enum Kind { send, notify, callback, activation };
        Va hwnd{};
        Word id{};
        Va w{}, l{};
        bool ansi{};
        Kind kind{send};
        Word sender{};
        Va proc{}, data{};   // SendMessageCallback
        Va result{};
        bool replied{}, failed{}, abandoned{};
    };
    using TransferRef = std::shared_ptr<Transfer>;

    // Every guest thread gets its queue on first use of USER or GDI.
    struct InputState { Va active{}, focus{}, capture{}; };
    struct ThreadQueue {
        Word id{};
        std::deque<Posted> posted;
        std::deque<Message> pending_bytes;
        std::deque<TransferRef> incoming;   // sent here, not yet delivered
        std::deque<TransferRef> replies;    // SendMessageCallback results to call
        std::vector<TransferRef> receiving; // delivered now, innermost last
        // QS_* classes posted since the last GetQueueStatus, GetMessage or
        // PeekMessage, and the level-triggered paint, timer and script
        // classes reported by the last GetQueueStatus.
        Word fresh{}, reported_levels{};
        Word message_time{};
        // Active, focus and capture windows, shared by attached threads.
        std::shared_ptr<InputState> input = std::make_shared<InputState>();
        // Thread hooks. WH_GETMESSAGE, CALLWNDPROC and CALLWNDPROCRET run
        // in this thread. Kinds that no offscreen event triggers (keyboard,
        // mouse, message filter, idle, debug, shell) are kept so that
        // installation and removal behave as documented, but never called.
        Hooks before_send, after_send, get_message, dormant;
        // WH_CBT: only HCBT_CREATEWND is delivered (MFC attaches its CWnd there).
        Hooks cbt;
        std::array<Hooks*, 5> chains() { return {&before_send, &after_send, &get_message, &dormant, &cbt}; }
        std::condition_variable changed;
        bool main{};                        // the host main thread
        bool orphans{};                     // has windows for reap()
    };
    std::map<Word, std::unique_ptr<ThreadQueue>> queues;
    std::set<std::pair<Word, Word>> attachments; // AttachThreadInput
    std::set<std::pair<Word, Word>> related;     // threads with a child or an owned window on another's
    std::function<std::size_t()> thread_count;
    // Short slices let a blocked thread notice process teardown.
    static constexpr auto wait_slice = std::chrono::milliseconds(100);

    ThreadQueue& queue_of(Word thread) {
        auto& slot = queues[thread];
        if (!slot) {
            slot = std::make_unique<ThreadQueue>();
            slot->id = thread;
        }
        return *slot;
    }
    ThreadQueue& self(Call& c) {
        auto& q = queue_of(c.thread_id());
        if (offscreen::main_thread()) q.main = true;
        return q;
    }
    InputState& input_of(Word thread) { return *queue_of(thread).input; }
    InputState& input_of(const Hwnd& win) { return input_of(win->thread_id); }
    InputState& input_of(Call& c) { return input_of(c.thread_id()); }
    bool focused(const Hwnd& win) { return input_of(win).focus == win->hwnd; }
    bool captured(const Hwnd& win) { return input_of(win).capture == win->hwnd; }

    ThreadQueue* existing_queue(Word thread) {
        auto it = queues.find(thread);
        return it == queues.end() ? nullptr : it->second.get();
    }
    // AppKit wakeups reach only the host main thread, and only once AppKit
    // exists (a main-thread window). Every other thread waits on its queue.
    bool appkit_waits(const ThreadQueue& q) const { return q.main && have_app; }
    void wake(ThreadQueue& q, bool appkit = true) {
        q.changed.notify_all();
        if (appkit && appkit_waits(q)) offscreen::signal();
    }
    // True when another guest thread could still produce input for `q`.
    bool others_alive() const { return thread_count && thread_count() > 1; }

    // Workers may post to a window on the main thread. They look up the
    // handle under this lock, and never touch AppKit views or issue callbacks.
    struct Tracking {
        Word size{24}, flags{};
        Va hwnd{};
        Word hover{}, pad{};
    } tracking;
    static_assert(sizeof(Tracking) == 24);
    events::Timers::Clock::time_point hover_due{};
    events::Timers timers;
    events::Keyboard keyboard;
    events::Caret caret;
    std::mutex queue_mutex;
    std::deque<GuiCommand> commands;
    std::optional<Message> staged;
    // A scripted close is user input that takes effect when the target
    // thread has handled it. Hold the next action until that thread next
    // goes idle (blocks for input), or at most a second for one that polls.
    std::optional<std::chrono::steady_clock::time_point> script_due; // of a delayed action in front
    Word script_gate{};
    std::chrono::steady_clock::time_point script_gate_until{};
    bool script_gated() {
        if (script_gate && std::chrono::steady_clock::now() >= script_gate_until) script_gate = 0;
        return script_gate != 0;
    }
    // Called before a thread blocks; true when a held action became ready.
    bool script_idle(const ThreadQueue& q) {
        if (script_gate != q.id) return false;
        script_gate = 0;
        return true;
    }
    // Creation runs synchronous guest code, including nested message pumps.
    // Wait until the entire tree and any dialog controls have initialized.
    // Each thread counts only its own construction.
    static inline thread_local unsigned constructing{}, selecting{};
    struct Constructing {
        unsigned& depth;
        explicit Constructing(unsigned& value) : depth(value) { ++depth; }
        ~Constructing() { --depth; }
    };
    bool have_app{};
    std::shared_ptr<presentation::Endpoint> endpoint;
    struct Layer {
        Va hwnd, revision;
        Rect bounds, clip;
        bool operator==(const Layer&) const = default;
    };
    std::vector<Layer> composition;
    std::u16string mirror_title;
    std::vector<std::byte> mirror_frame;
    bool mirror_pointer{true};
    Point pointer{}, last_position{};
    std::optional<Rect> pointer_limit;
    bool cursor_shown{true};
    Word mouse_buttons{};
    Word last_input{now_ms()};   // GetLastInputInfo: the latest queued input
    Word default_layout{};       // SetProcessDefaultLayout
    std::set<Va> notifications;  // device and power-setting registrations

    explicit Impl(ResourceApi* api)
        : resources(api), menus(api, table), bitmaps(api, table,
                                    [this](Va id) { return selected(id); }) {
        struct StockFont { unsigned index; int height, width, weight; unsigned charset, pitch; std::u16string_view family; };
        constexpr StockFont stock_fonts[]{
            {10, 12, 8, 400, 255, 0x31, u"Terminal"},     // OEM_FIXED_FONT
            {11, 12, 9, 400, 0, 0x31, u"Courier"},        // ANSI_FIXED_FONT
            {12, 12, 9, 400, 0, 0x22, u"MS Sans Serif"},  // ANSI_VAR_FONT
            {13, 16, 7, 700, 0, 0x22, u"System"},         // SYSTEM_FONT
            {14, 16, 7, 700, 0, 0x22, u"System"},         // DEVICE_DEFAULT_FONT
            {16, 15, 8, 400, 0, 0x31, u"Fixedsys"},       // SYSTEM_FIXED_FONT
            {17, -11, 0, 400, 0, 0x22, u"MS Shell Dlg"}}; // DEFAULT_GUI_FONT
        for (const auto& entry : stock_fonts) {
            gdi::Font font;
            font.attr = {entry.height, entry.width, 0, 0, entry.weight};
            font.attr.charset = std::uint8_t(entry.charset);
            font.attr.pitch = std::uint8_t(entry.pitch);
            gdi::set_family<char16_t>(font, entry.family);
            fonts.emplace(gdi::stock + entry.index, font);
        }
        constexpr Color shades[]{0xffffff, 0xc0c0c0, 0x808080, 0x404040, 0, 0};
        for (unsigned i = 0; i < std::size(shades); ++i) brushes.emplace(gdi::stock + i, shades[i]);
        pens.emplace(gdi::stock + 6, Pen{0, 1, 0, 0xffffff});
        pens.emplace(gdi::stock + 7, Pen{0, 1, 0, 0});
        pens.emplace(gdi::stock + 8, Pen{5, 1, 0, 0});
        brushes.emplace(gdi::stock + 18, 0xffffff);
        palettes.emplace(gdi::stock + 15, std::vector<Word>(std::begin(static_colors), std::end(static_colors)));
        pens.emplace(gdi::stock + 19, Pen{0, 1, 0, 0});
    }

    // A COLORREF as RGB: palette and DIB colour-table indices are looked up
    // for the device context they are used on.
    Color resolve(const DcState& dc, Color color) {
        if (!(color >> 24)) return color;
        if ((color & 0xffff0000) == 0x10ff0000) { // DIBINDEX
            const auto table = bitmaps.color_table(dc.bitmap);
            return table.empty() ? 0 : table[(color & 0xffff) < table.size() ? color & 0xffff : 0];
        }
        if (color >> 24 & 1) { // PALETTEINDEX
            const auto& entries = palettes.at(dc.palette);
            const auto index = color & 0xffff;
            return (index < entries.size() ? entries[index] : entries.empty() ? 0 : entries[0]) & 0xffffff;
        }
        return color & 0xffffff; // PALETTERGB
    }

    offscreen::Surface& surface(const Dc& dc) {
        return dc.bitmap ? *bitmaps.surface(dc.bitmap) : *dc.window->surface;
    }

    gdi::Target target(Va handle, bool need_surface = false) {
        auto it = dcs.find(handle);
        if (it == dcs.end()) return {};
        auto& dc = it->second;
        const auto color = resolve(dc, dc.brush == gdi::stock + 18 ? dc.drawing.brush_color : brushes.at(dc.brush));
        offscreen::Surface* canvas{};
        Rect bounds{};
        if (dc.bitmap && !need_surface && bitmaps.backed(dc.bitmap)) {
            bounds = *bitmaps.area(dc.bitmap);
        } else {
            canvas = &surface(dc);
            bounds = canvas->area();
        }
        auto& mapping = dc.drawing.mapping;
        if (mapping.mirrored()) {
            const bool whole = !dc.bitmap && (mapping.origin.x || mapping.origin.y);
            mapping.width = whole ? dc.window->outer.right - dc.window->outer.left : bounds.right;
        }
        gdi::Target result{canvas, dc.clip, dc.bitmap, color, resolve(dc, dc.ink), resolve(dc, dc.background),
                           dc.drawing.mapping, palettes.at(dc.palette), dc.stretch, dc.brush == gdi::stock + 5};
        if (auto p = patterns.find(dc.brush); p != patterns.end()) result.pattern = &p->second.tile;
        result.origin = {dc.brush_origin.x + mapping.origin.x, dc.brush_origin.y + mapping.origin.y};
        result.transparent = dc.drawing.mode == 1;
        result.raw_ink = dc.ink;
        result.raw_background = dc.background;
        result.bounds = bounds;
        return result;
    }

    // Repeat a brush tile over a device rectangle of a surface.
    static void tile(offscreen::Surface& surface, Rect part, const gdi::Target& brush) {
        std::vector<Color> row(part.right - part.left);
        for (int y = part.top; y < part.bottom; ++y) {
            const Rect line{part.left, y, part.right, y + 1};
            surface.read(line, row);
            for (int x = part.left; x < part.right; ++x)
                if (auto v = brush.brush_at(x, y)) row[x - part.left] = *v;
            surface.write(line, row);
        }
    }

    static gdi::Pattern hatch(int style) {
        gdi::Pattern p{8, 8, std::vector<Color>(64), gdi::Pattern::hatch};
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) {
                const bool across = y == 3, down = x == 4, fall = x == y, rise = x + y == 7;
                p.pixels[std::size_t(y * 8 + x)] = style == 0 ? across : style == 1 ? down : style == 2 ? fall :
                                                   style == 3 ? rise : style == 4 ? across || down : fall || rise;
            }
        return p;
    }

    // Pens and pattern brushes share these tiles: hatches, bitmaps and
    // packed DIBs, whose palette indices are looked up when drawn.
    std::optional<gdi::Pattern> brush_tile(Memory& memory, Word style, Color color, Va data) {
        if (style == 2) return data <= 5 ? std::optional(hatch(int(data))) : std::nullopt;
        if (style == 3) return bitmaps.pattern(data);
        if (!data || color > 2) return std::nullopt;
        std::vector<Color> indices(256);
        std::iota(indices.begin(), indices.end(), 0u);
        const auto h = gdi::dib::read_header(memory, data);
        auto layout = gdi::dib::parse(memory, data, {.usage = color, .palette = indices, .indices = true});
        if (!layout || std::int64_t(layout->width) * layout->height > (1 << 22)) return std::nullopt;
        gdi::Pattern p{layout->width, layout->height, {}, color == 1 && layout->depth <= 8 ? gdi::Pattern::palette : gdi::Pattern::colours};
        if (color == 2 && layout->depth == 1) p.kind = gdi::Pattern::monochrome;
        p.pixels.resize(std::size_t(p.width) * std::size_t(p.height));
        // The bits follow the colour table without alignment.
        const Va bits = gdi::dib::table_address(h, data) + (layout->depth > 8 ? 0 : color == 2 ? 0 :
            Va(gdi::dib::table_entries(h)) * (color == 1 ? 2 : h.size == 12 ? 3 : 4));
        std::vector<std::uint8_t> row(std::size_t(layout->stride()));
        for (int y = 0; y < p.height; ++y) {
            const int at = layout->top_down ? y : p.height - 1 - y;
            memory.read(bits + Va(at) * row.size(), row.data(), row.size());
            const std::span<Color> out{&p.pixels[std::size_t(y) * std::size_t(p.width)], std::size_t(p.width)};
            gdi::dib::decode(*layout, row.data(), out);
            if (p.kind == gdi::Pattern::monochrome) for (auto& v : out) v = v != 0;
        }
        return p;
    }

    bool selected(Va object, const Dc* except = nullptr) const {
        auto using_object = [=](const DcState& state) {
            return state.font == object || state.pen == object || state.brush == object || state.palette == object ||
                   state.bitmap == object;
        };
        for (const auto& [id, dc] : dcs)
            if (&dc != except && (dc.initial_bitmap == object || using_object(dc) ||
                                  std::ranges::any_of(dc.saved, using_object))) return true;
        return false;
    }

    gdi::Stroke stroke(const DcState& dc) {
        gdi::Stroke out{pens.at(dc.pen)};
        if (dc.pen == gdi::stock + 19) out.pen.color = dc.drawing.pen_color;
        out.pen.color = resolve(dc, out.pen.color);
        if (auto ext = ext_pens.find(dc.pen); ext != ext_pens.end()) {
            const auto& p = ext->second;
            out.geometric = p.style & 0x10000;
            out.cap = p.style & 0xf00;
            out.join = p.style & 0xf000;
            out.dashes = p.dashes;
            if (p.tile) out.pattern = &*p.tile;
        }
        return out;
    }

    Va get_object(std::string_view name, Call& c) {
        auto object = [&](const auto& data) -> Va {
            if (!c.arg(2)) return sizeof(data);
            if (int(c.arg(1)) < int(sizeof(data))) return 0;
            c.memory.write(c.arg(2), data);
            return sizeof(data);
        };
        auto id = c.arg(0);
        if (!id) return 0; // no error
        if (auto font = fonts.find(id); font != fonts.end())
            return name.ends_with('W') ? object(font->second) : object(gdi::ansi(font->second));
        if (auto ext = ext_pens.find(id); ext != ext_pens.end()) {
            // EXTLOGPEN: style, width, brush style, colour, hatch, count, entries
            const auto& p = ext->second;
            const Word size = Word(28 + 4 * p.dashes.size());
            if (!c.arg(2)) return size;
            if (Word(c.arg(1)) < size) return 0;
            std::vector<std::uint8_t> bytes(size, 0);
            const Word head[]{p.style, p.width, p.brush_style, p.color};
            std::memcpy(bytes.data(), head, sizeof(head));
            std::memcpy(bytes.data() + 16, &p.hatch, 8);
            const Word count = Word(p.dashes.size());
            std::memcpy(bytes.data() + 24, &count, 4);
            if (count) std::memcpy(bytes.data() + 28, p.dashes.data(), 4 * count);
            c.memory.write(c.arg(2), bytes.data(), bytes.size());
            return size;
        }
        if (auto pen = pens.find(id); pen != pens.end()) {
            // The null pen also answers as an EXTLOGPEN of that exact size.
            if (pen->second.style == 5 && c.arg(2) && int(c.arg(1)) == 32) return object(std::array<Word, 8>{5});
            return object(pen->second);
        }
        if (auto palette = palettes.find(id); palette != palettes.end())
            return object(std::uint16_t(palette->second.size())); // the entry count
        if (bitmaps.contains(id)) return bitmaps.get_object(c);
        if (auto brush = brushes.find(id); brush != brushes.end()) {
            struct Brush { Word style, color; Va hatch; };
            if (auto p = patterns.find(id); p != patterns.end()) {
                const Word color = p->second.style == 2 ? brush->second : 0;
                return object(Brush{p->second.style, color, p->second.data});
            }
            return object(Brush{id == gdi::stock + 5 ? 1u : 0u, brush->second, 0});
        }
        return fail(c, 6);
    }

    Va drawing_state(std::string_view name, Call& c) {
        auto found = dcs.find(c.arg(0));
        if (found == dcs.end()) return fail(c, 6, name.ends_with("Color") ? invalid_color : 0);
        auto& dc = found->second;
        if (gdi::DrawingState::shape(name)) {
            if (dc.drawing.path && dc.drawing.path->open) {
                target(found->first); // the mapping knows the device width
                try { gdi::figures::record(name, c, dc.drawing, *dc.drawing.path); }
                catch (const gdi::figures::Invalid& e) { return fail(c, e.error); }
                return 1;
            }
            auto area = bitmaps.shape(name, c, target(found->first), dc.drawing, stroke(dc));
            if (!area) return 0;
            attempted(dc, *area);
            return 1;
        }
        if (name == "SetTextAlign") return std::exchange(dc.align, Word(c.arg(1)) & 0x11fu);
        if (name == "GetTextAlign") return dc.align;
        if (name == "SetStretchBltMode") {
            int mode = int(c.arg(1));
            if (mode < 1 || mode > 4) return fail(c, 87);
            return std::exchange(dc.stretch, mode);
        }
        if (name == "SaveDC") {
            if (dc.saved.size() >= 1024) return fail(c, 8);
            dc.saved.push_back(dc);
            return dc.saved.size();
        }
        if (name == "RestoreDC") {
            auto index = int(c.arg(1));
            if (!index) return 0;
            auto at = index < 0 ? int(dc.saved.size()) + index : index - 1;
            if (at < 0 || std::size_t(at) >= dc.saved.size()) return 0;
            // A saved application clip survives a display mode change. The
            // visible desktop extent belongs to the device, not the save level.
            if (desktop_dc && dc.window == desktop_dc) dc.saved[at].system = dc.system;
            static_cast<DcState&>(dc) = std::move(dc.saved[at]);
            dc.saved.resize(at);
            dc.select(dc.application);
            return 1;
        }
        if (name == "SelectObject") {
            auto id = c.arg(1);
            if (auto shape = shapes.find(id); shape != shapes.end()) return dc.select(on_surface(found->first, shape->second));
            if (fonts.contains(id)) return std::exchange(dc.font, id);
            if (pens.contains(id)) return std::exchange(dc.pen, id);
            if (brushes.contains(id)) return std::exchange(dc.brush, id);
            if (!id) return 0; // no error
            if (auto area = bitmaps.area(id)) {
                // The display is a 32-bit device: other device-dependent
                // depths than its own and monochrome cannot be selected.
                const int depth = bitmaps.depth(id);
                if (!dc.initial_bitmap || (id != bitmaps.create_default() && selected(id, &dc)) ||
                    (!bitmaps.section(id) && depth != 1 && depth != 32)) return 0;
                dc.system = regions::rectangle(*area);
                dc.select(dc.application);
                const Va old = std::exchange(dc.bitmap, id);
                if (old) bitmaps.collect_retired();
                return old;
            }
            return fail(c, 6);
        }
        return dc.drawing.change(name, c);
    }

    // Text functions of a device context: drawing, metrics and attributes.
    gdi::TextTarget text_target(Dc& dc) {
        return {fonts.at(dc.font), dc.drawing, dc.align, dc.drawing.mode == 2, {}, &bitmaps};
    }

    Va text_query(std::string_view name, Call& c) {
        auto it = dcs.find(c.arg(0));
        if (it == dcs.end()) {
            if (name == "GetTextCharsetInfo" || name == "GetTextCharset") return fail(c, 6, 1); // DEFAULT_CHARSET
            const bool error = name.starts_with("GetGlyphOutline") || name == "GetFontData" ||
                               name == "GetFontLanguageInfo" || name.starts_with("GetGlyphIndices");
            if (name.starts_with("GetGlyphOutline")) return 0xffffffff;
            return fail(c, 6, error ? 0xffffffff : 0);
        }
        target(it->first); // the mapping knows the device width
        auto text = text_target(it->second);
        return gdi::query_text(name, c, text);
    }

    Va user_handle() { return table.issue(handles::Kind::user); }
    Va gdi_handle() { return table.issue(handles::Kind::gdi); }

    Hwnd window(Va id) {
        auto found = windows.find(id);
        return found == windows.end() ? nullptr : found->second;
    }

    // The windows inside another one, from front to back. A dialog's tab
    // order is this order, and a new child window is put at the back.
    std::vector<Hwnd> children_of(Va parent) {
        std::vector<Hwnd> result;
        for (auto id : order)
            if (auto w = window(id); w && w->parent == parent) result.push_back(std::move(w));
        return result;
    }
    // Every window, the oldest first. Handles do not tell: they are reused.
    std::vector<Hwnd> by_age() {
        std::vector<Hwnd> result;
        for (const auto& [id, w] : windows) result.push_back(w);
        std::ranges::sort(result, {}, [](const Hwnd& w) { return w->serial; });
        return result;
    }

    bool shown(Hwnd win) {
        while (win) {
            if (!(win->style & visible)) return false;
            win = window(win->parent);
        }
        return true;
    }

    // The client area on the screen.
    Rect screen_rect(const Hwnd& win) { return on_screen(win, win->screen); }
    // The window with its frame on the screen.
    Rect window_rect(const Hwnd& win) { return on_screen(win, win->outer); }
    Rect on_screen(Hwnd win, Rect r) {
        while ((win = window(win->parent)))
            r = shifted(r, win->screen.left, win->screen.top);
        return r;
    }

    bool enabled(Hwnd win) {
        while (win) {
            if (win->style & disabled) return false;
            win = window(win->parent);
        }
        return true;
    }

    // What GetParent returns, except for the desktop: it follows the style.
    static Va logical_parent(const Hwnd& win) {
        return win->style & popup_style ? win->owner : win->style & child_style ? win->parent : 0;
    }

    Va root(Hwnd win, bool owners = false) {
        for (unsigned depth = 0; depth < 1024; ++depth) { // owners and parents can form a loop
            const auto next = window(owners ? logical_parent(win) : win->parent);
            if (!next && owners && is_child(win->style) && !win->parent) return desktop::window;
            if (!next) break;
            win = next;
        }
        return win->hwnd;
    }

    Va relative(const Hwnd& win, Word which) {
        if (which == 4) return win->owner; // GW_OWNER
        if (which == 6) {
            for (auto id : order) {
                auto popup = window(id);
                if (popup->owner == win->hwnd && !win->parent && (popup->style & visible) && !(popup->style & disabled)) return id;
            }
            return 0;
        }
        auto parent = which == 5 ? win->hwnd : win->parent;
        Va previous{};
        bool after{};
        for (auto id : order) {
            auto w = window(id);
            if (w->parent != parent || (!parent && w->message_only != win->message_only)) continue;
            if (which == 0 || which == 5 || (which == 2 && after)) return id;
            if (id == win->hwnd) {
                if (which == 3) return previous;
                after = true;
            }
            previous = id;
        }
        return which == 1 ? previous : 0;
    }

    Va enumerate(Call& c, bool thread) { return enumerate(c, thread, c.arg(0), c.arg(1), c.arg(2)); }

    // EnumWindows visits the top-level windows, as EnumChildWindows does
    // for the desktop.
    Va enumerate(Call& c, bool thread, Va parent, Va proc, Va data) {
        if (!thread && parent == desktop::window) parent = 0;
        if (!proc) return fail(c, 87);
        if (!thread && parent && !window(parent)) return fail(c, 1400);
        std::vector<Va> ids;
        // A guest visitor may create and destroy windows. Snapshot once,
        // recheck each handle immediately before crossing the ABI boundary.
        for (auto id : order) {
            auto w = window(id);
            if (thread || !parent) {
                if (!w->parent && !w->message_only && (!thread || w->thread_id==Word(parent))) ids.push_back(id);
            } else {
                while (w && w->parent) {
                    if (w->parent == parent) { ids.push_back(id); break; }
                    w = window(w->parent);
                }
            }
        }
        if (ids.empty() && parent && !thread) return 0;
        for (auto id : ids)
            if (window(id) && !Word(c.callback(proc, std::array<Va, 2>{id, data}))) return 0;
        return 1;
    }

    Va from_point(Call& c, bool child, std::optional<Word> fixed = {}) {
        const auto point = c.arg(child ? 1 : 0);
        auto parent = child ? c.arg(0) : 0;
        auto flags = fixed ? *fixed : child ? Word(c.arg(2)) : 3;
        int x = int(point), y = int(point >> 32);
        if (child && parent == desktop::window) {
            if (!screen_bounds().contains(x, y)) return 0;
            parent = 0;
        } else if (child) {
            auto w = window(parent);
            if (!w || !w->area.contains(x, y)) return 0;
            auto origin = screen_rect(w);
            x = int(Word(x) + Word(origin.left));
            y = int(Word(y) + Word(origin.top));
        }
        if (!child) return under(c, x, y, 0);
        const auto result = hit_test(x, y, parent, flags, true);
        return result ? result : desktop::window;
    }

    // The window that takes the mouse at a point on the screen. One that
    // answers HTTRANSPARENT passes it to what is behind it in its thread.
    Va under(Call& c, int x, int y, Va parent) {
        const auto win = window(parent);
        if (!win || screen_rect(win).contains(x, y)) // else on its frame
            for (auto id : std::vector<Va>(order.begin(), order.end())) {
                const auto w = window(id);
                if (!w || w->destroying || w->parent != parent || w->message_only || !shown(w) || !enabled(w) || !covers(w, x, y)) continue;
                if (const auto found = under(c, x, y, id)) return found;
            }
        return win && !transparent(c, win, x, y) ? parent : 0;
    }
    bool transparent(Call& c, const Hwnd& win, int x, int y) {
        return !win->destroying && win->thread_id == c.thread_id() &&
               int(send(c, win, 0x84, 0, Word(x & 0xffff) | (Word(y) << 16))) == -1; // WM_NCHITTEST
    }
    bool covers(const Hwnd& w, int x, int y) {
        const auto bounds = window_rect(w);
        return bounds.contains(x, y) && (!w->shape || std::ranges::any_of(*w->shape, [&](Rect r) {
            return r.contains(x - bounds.left, y - bounds.top); }));
    }

    Va hit_test(int x, int y, Va parent = 0, Word flags = 3, bool child = false) {
        for (;;) {
            Va match{};
            if (auto w = window(parent); w && !child && !screen_rect(w).contains(x, y)) return parent; // on its frame
            for (auto id : order) {
                auto w = window(id);
                if (w->parent != parent || w->message_only || ((flags & 1) && !shown(w)) ||
                    ((flags & 2) && !enabled(w)) || ((flags & 4) && (w->extended & 0x20))) continue;
                if (covers(w, x, y)) { match = id; break; }
            }
            if (!match) return parent;
            if (child) return match;
            parent = match;
        }
    }

    Va reparent(Call& c, const Hwnd& win, Va where) {
        const bool message_only = where == Va(-3); // HWND_MESSAGE
        const Va target = message_only || where == desktop::window ? 0 : where;
        auto replacement = window(target);
        if (target && (!replacement || replacement->destroying)) return fail(c, 1400);
        if (win->orphan || (replacement && replacement->orphan)) return fail(c, 87);
        for (auto w = replacement; w; w = window(w->parent))
            if (w == win) return fail(c, 87);
        const auto old = win->parent;
        if (old != target) {
            win->surface->reparent(replacement ? replacement->surface.get() : nullptr,
                                   win->screen.left, win->screen.top);
            win->parent = target;
        }
        if (message_only) win->message_only = true;
        else if (target || where == desktop::window || !where) win->message_only = false;
        relate_input(win, replacement);
        if (update_lock) for (auto& [id, dc] : dcs) refresh_lock(dc);
        return old ? old : desktop::window;
    }

    // The top-level window that activating or focusing `win` activates.
    // Zero if it is hidden behind a disabled or minimized ancestor.
    Va activation_root(Hwnd win) {
        for (;;) {
            if (win->destroying || (win->style & (disabled | minimized))) return 0;
            if (!is_child(win->style)) return win->hwnd;
            auto next = window(win->parent);
            if (!next) return 0;
            win = next;
        }
    }

    // Move a window to the front, with the popups it owns above it.
    void raise(const Hwnd& win) {
        std::vector<Va> owned;
        if (!win->parent)
            for (auto id : order)
                if (auto popup = window(id); popup->owner == win->hwnd) owned.push_back(id);
        std::erase(order, win->hwnd);
        // Ordinary top-level windows stay behind the topmost ones.
        auto at = order.begin();
        if (!win->parent && !(win->extended & 8))
            while (at != order.end() && [&] { auto w = window(*at); return w->parent || (w->extended & 8); }()) ++at;
        if (at == order.end()) at = order.begin();
        order.insert(at, win->hwnd);
        for (auto it = owned.rbegin(); it != owned.rend(); ++it) raise(window(*it));
    }

    // WM_ACTIVATEAPP tells every top-level window of a thread that the
    // activation came to it or left it.
    void activate_thread(Call& c, Word thread, bool on, Word other) {
        for (const auto& w : broadcast_targets())
            if (w->thread_id == thread && !w->destroying) input_send(c, w, 0x1c, on, other);
    }

    // Change the active window of one input queue. `how` is WA_ACTIVE 1 or
    // WA_CLICKACTIVE 2. The caller belongs to the queue.
    bool set_active(Call& c, Word thread, Va top, Word how = 1) {
        const auto state = queue_of(thread).input;
        const Va old = state->active;
        if (old == top) return true;
        auto iconic = [](const Hwnd& w) { return w->style & minimized ? 0x10000u : 0u; };
        const auto before = window(old);
        const auto after = window(top);
        if (before && !before->destroying) {
            input_send(c, before, 0x86, 0, top); // WM_NCACTIVATE
            if (state->active == old && !before->destroying) input_send(c, before, 6, iconic(before), top); // WM_ACTIVATE
            if (state->active != old) return state->active == top; // the program activated another window
        }
        state->active = top;
        if (foreground_thread == thread || !foreground || (after && foreground_thread == after->thread_id)) {
            foreground = top;
            if (after) foreground_thread = after->thread_id;
        }
        const Word from = before ? before->thread_id : 0, to = after ? after->thread_id : 0;
        if (after && order.front() != top) {
            position(c, after, {top, 0, 0, 0, 0, 0, 0x13}); // NOSIZE | NOMOVE | NOACTIVATE
            if (after->destroying || state->active != top) return state->active == top;
        }
        if (from != to) {
            if (before) activate_thread(c, from, false, to);
            if (after && state->active == top) activate_thread(c, to, true, from);
        }
        if (after && !after->destroying && state->active == top) {
            input_send(c, after, 0x86, 1, old);
            if (state->active == top && !after->destroying)
                input_send(c, after, 6, how | iconic(after), old); // DefWindowProc sets the focus
            if (foreground == top && !after->destroying) shell_notify(c, 4, after); // HSHELL_WINDOWACTIVATED
        }
        // The focus stays inside the active window.
        if (state->active == top) {
            const auto now = window(state->focus);
            if (now ? !after || root(now) != top : after && !iconic(after)) focus_to(c, state, after && !iconic(after) ? top : 0);
        }
        return state->active == top;
    }

    // SetForegroundWindow. Another input queue changes its own windows when
    // it next looks at its messages.
    bool set_foreground(Call& c, const Hwnd& win, Word how = 1) {
        const Va top = activation_root(win) ? activation_root(win) : win->style & minimized ? win->hwnd : 0;
        const auto target = window(top);
        if (!target || target->message_only) return false;
        const auto old_state = queue_of(foreground_thread).input, state = queue_of(target->thread_id).input;
        const Word left = foreground_thread;
        const bool leaves = old_state != state && old_state->active;
        foreground = top;
        foreground_thread = target->thread_id;
        if (leaves) {
            if (old_state == input_of_shared(c)) set_active(c, left, 0);
            else request_activation(left, 0);
        }
        if (!window(top)) return false;
        if (state == input_of_shared(c)) return set_active(c, target->thread_id, top, how);
        request_activation(target->thread_id, top);
        return true;
    }
    std::shared_ptr<InputState> input_of_shared(Call& c) { return queue_of(c.thread_id()).input; }

    void request_activation(Word thread, Va top) {
        auto t = std::make_shared<Transfer>();
        t->kind = Transfer::activation;
        t->hwnd = top;
        auto& target = queue_of(thread);
        target.incoming.push_back(t);
        wake(target);
    }

    // Perform what set_foreground requested, unless it changed again.
    void settle_activation(Call& c, Va top) {
        const Word thread = c.thread_id();
        if (top ? foreground == top && window(top) != nullptr
                : queue_of(foreground_thread).input != input_of_shared(c))
            set_active(c, thread, top);
    }

    // The active window was hidden, minimized or destroyed: activate its
    // owner or the next window that can be.
    void yield_activation(Call& c, const Hwnd& win) {
        const auto state = queue_of(win->thread_id).input;
        if (state->active != win->hwnd) return;
        const bool front = foreground == win->hwnd;
        auto usable = [&](const Hwnd& w) {
            return w && w != win && !w->destroying && !w->message_only && (w->style & visible) &&
                   !w->parent && !(w->style & (child_style | disabled | minimized)) && !(w->extended & 0x08000000) &&
                   (front || queue_of(w->thread_id).input == state);
        };
        auto next = window(win->owner);
        if (!usable(next)) {
            next.reset();
            for (auto id : order)
                if (auto w = window(id); usable(w) && !(w->extended & 0x80)) { next = w; break; } // no tool windows
        }
        if (next && front) set_foreground(c, next);
        else set_active(c, win->thread_id, next ? next->hwnd : 0);
    }

    Va activate(Call& c, const Hwnd& win) { return set_foreground(c, win); }

    Va enable(Call& c, const Hwnd& win) {
        bool was_disabled = win->style & disabled;
        bool enable = Word(c.arg(1)) != 0;
        if (enable != was_disabled) return was_disabled;
        if (!enable) {
            send(c, win, 0x1f); // WM_CANCELMODE precedes WM_ENABLE.
            if (win->destroying) return was_disabled;
            win->style |= disabled;
            if (focused(win)) set_focus(c, 0);
        } else win->style &= ~disabled;
        if (!win->destroying) send(c, win, 0x0a, enable);
        return was_disabled;
    }

    Va defer(std::string_view name, Call& c) {
        if (name == "BeginDeferWindowPos") {
            if (int(c.arg(0)) < 0 || c.arg(0) > 65535) return fail(c, 87);
            auto id = user_handle();
            deferred[id].reserve(c.arg(0));
            return id;
        }
        auto it = deferred.find(c.arg(0));
        if (it == deferred.end()) return fail(c, 6);
        if (name == "DeferWindowPos") {
            auto w = window(c.arg(1));
            auto& batch = it->second;
            auto first = batch.empty() ? w : window(batch.front().hwnd);
            if (!w || !first || w->parent != first->parent || batch.size() >= 65535) {
                deferred.erase(it);
                return fail(c, 87);
            }
            batch.push_back({w->hwnd, c.arg(2), int(c.arg(3)), int(c.arg(4)),
                             int(c.arg(5)), int(c.arg(6)), Word(c.arg(7))});
            return it->first;
        }
        auto batch = std::move(it->second);
        deferred.erase(it);
        for (const auto& item : batch) {
            auto w = window(item.hwnd);
            if (!w || !position(c, w, item)) return 0;
        }
        return 1;
    }

    Va placement(Call& c, const Hwnd& win, bool set) {
        struct Placement { Word length, flags, show; Point min, max; Rect normal; };
        static_assert(sizeof(Placement) == 44);
        if (!c.arg(1) || (set && c.memory.read<Word>(c.arg(1)) != sizeof(Placement))) return fail(c, 87);
        const Word state = win->style & (minimized | maximized);
        if (!set) {
            const Word shown_as = state & minimized ? 2 : state ? 3 : 1;
            if (state & minimized) win->icon_at = Point{win->outer.left, win->outer.top};
            // A maximized window that covers the work area has no position of its own.
            Point most{-1, -1};
            const auto room = desktop::work_area(screen_bounds());
            const auto& r = win->outer;
            if (state == maximized && !win->parent &&
                (r.left > room.left || r.top > room.top || r.right < room.right || r.bottom < room.bottom)) most = {r.left, r.top};
            c.memory.write(c.arg(1), Placement{sizeof(Placement), (state & minimized) && win->restore_maximized ? 2u : 0, shown_as,
                                               win->icon_at.value_or(Point{-1, -1}), most, state ? win->normal : win->outer});
            return 1;
        }
        const auto p = c.memory.read<Placement>(c.arg(1));
        auto r = p.normal;
        if (r.right < r.left || r.bottom < r.top) return fail(c, 87);
        if (p.flags & 1) win->icon_at = p.min; // WPF_SETMINPOSITION
        if (state) win->normal = r;
        else if (!position(c, win, {win->hwnd, 0, r.left, r.top, r.right - r.left, r.bottom - r.top, 0x14}))
            return 0;
        if (win->destroying) return 1;
        display(c, win, p.show);
        if ((win->style & minimized) && (p.flags & 2)) win->restore_maximized = true; // WPF_RESTORETOMAXIMIZED
        return 1;
    }

    void display(Call& c, const Hwnd& win, Word command) {
        const Word old = win->style & (minimized | maximized);
        if (command == 2 || command == 6 || command == 7 || command == 11) set_state(c, win, minimized);
        else if (command == 3) set_state(c, win, maximized);
        else if (command == 9 && old == minimized && win->restore_maximized) set_state(c, win, maximized);
        else if (command == 1 || command == 4 || command == 9) set_state(c, win, 0);
        if (win->destroying) return;
        const auto state = queue_of(win->thread_id).input;
        const bool was_minimized = old & minimized;
        show(c, win, command != 0);
        if (win->destroying) return;
        const bool now_minimized = win->style & minimized;
        if (!command || command == 6 || command == 7) yield_activation(c, win); // hidden, or minimized and passed on
        if (win->destroying) return;
        if (!command && state->focus == win->hwnd && win->parent) set_focus(c, win->parent);
        if (now_minimized && window(state->focus) && root(window(state->focus)) == win->hwnd) focus_to(c, state, 0);
        else if (was_minimized && !now_minimized && state->active == win->hwnd) send(c, win, 6, 1);
        if (win->destroying) return;
        if (command == 1 || command == 2 || command == 3 || command == 5 || command == 9 || command == 10)
            show_activates(c, win);
    }

    // The frame without caption, menu and scroll bars.
    static Rect border(const Hwnd& win) {
        return desktop::frame(win->style & 0xc00000 ? (win->style & ~0xc00000u) | (win->style & 0x400000 ? 0x400000 : 0x800000)
                                                    : win->style, win->extended, false);
    }

    // The sizes WM_GETMINMAXINFO lets a window change: the maximized
    // rectangle and the limits of the window while the user sizes it.
    struct Limits { Point reserved, size, position, least, most; };
    static_assert(sizeof(Limits) == 40);
    Limits limits(Call& c, const Hwnd& win) {
        const auto monitor = screen_bounds();
        const auto edge = border(win);
        Limits l{};
        auto room = monitor;
        if (auto parent = window(win->parent)) room = parent->area;
        l.size = {room.right - room.left + 2 * edge.left, room.bottom - room.top + 2 * edge.top};
        l.position = {-edge.left, -edge.top};
        if (win->style & 0xc00000) l.least = {int(desktop::system_metric(34, monitor)), int(desktop::system_metric(35, monitor))};
        else l.least = {2 * edge.left, 2 * edge.top};
        l.most = {int(desktop::system_metric(59, monitor)), int(desktop::system_metric(60, monitor))};
        Scratch page(c.memory);
        c.memory.write(page.address, l);
        send(c, win, 0x24, 0, page.address);
        return c.memory.read<Limits>(page.address);
    }
    static bool sizable(Word style) { return (style & 0x40000) || !(style & (child_style | 0x80000000u)); }
    static void clamp_size(const Limits& l, int& width, int& height) {
        width = std::max(std::min(width, l.most.x), l.least.x);
        height = std::max(std::min(height, l.most.y), l.least.y);
    }

    // Where a window goes in a new state.
    Rect state_rect(Call& c, const Hwnd& win, Word state) {
        if (state & minimized) {
            const int width = int(desktop::system_metric(57, screen_bounds()));
            const int height = int(desktop::system_metric(58, screen_bounds()));
            const auto parent = window(win->parent);
            if (!parent && !win->owner) return {-32000, -32000, -32000 + width, -32000 + height};
            // Children and owned windows line up from the bottom left.
            const auto room = parent ? parent->area : desktop::work_area(screen_bounds());
            const int columns = std::max(1, (room.right - room.left) / width);
            for (int slot = 0;; ++slot) {
                const int left = room.left + slot % columns * width, bottom = room.bottom - slot / columns * height;
                const Rect r{left, bottom - height, left + width, bottom};
                if (slot < 1024 && std::ranges::any_of(windows, [&](const auto& item) {
                        const auto& w = item.second;
                        return w != win && w->parent == win->parent && (w->style & minimized) &&
                               w->outer.left == r.left && w->outer.top == r.top; })) continue;
                return r;
            }
        }
        if (state & maximized) {
            auto l = limits(c, win);
            // An ordinary window with a maximize box leaves the taskbar
            // free, unless it chose its size itself.
            const auto monitor = screen_bounds();
            const auto edge = border(win);
            const bool ordinary = (win->style & 0xc00000) == 0xc00000;
            if (!win->parent && (win->style & 0x10000) && ordinary && l.size.x == monitor.right + 2 * edge.left &&
                l.size.y == monitor.bottom + 2 * edge.top) {
                const auto room = desktop::work_area(monitor);
                l.size = {room.right - room.left + 2 * edge.left, room.bottom - room.top + 2 * edge.top};
            }
            const Rect r{l.position.x, l.position.y, l.position.x + std::max(0, l.size.x),
                         l.position.y + std::max(0, l.size.y)};
            return placed(r.left, r.top, r.right - r.left, r.bottom - r.top);
        }
        return win->normal;
    }

    void set_state(Call& c, const Hwnd& win, Word state) {
        const Word old = win->style & (minimized | maximized);
        if (old == state) return;
        if (!old) win->normal = win->outer;
        win->restore_maximized = state == minimized && old == maximized;
        win->style = (win->style & ~(minimized | maximized)) | state;
        const auto r = state_rect(c, win, state);
        if (win->destroying) return;
        if (state & minimized) win->icon_at = Point{r.left, r.top};
        // SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_STATECHANGED
        position(c, win, {win->hwnd, 0, r.left, r.top, r.right - r.left, r.bottom - r.top, 0x8034});
    }

    // The part of a window that DefWindowProc keeps out of the client area.
    Rect nonclient(const Hwnd& win, const Rect* outer = nullptr) {
        if (win->message_only || win == desktop_dc) return {};
        Word style = win->style, extended = win->extended;
        const bool builtin = win->control && win->control != 0x8002; // a dialog is an ordinary window
        if (builtin) {
            // Built-in controls draw their own border and scroll bars inside
            // the client area. Only a caption or sizing border adds a frame.
            // Buttons and static controls have the usual ones.
            if (win->control != 0x80 && win->control != 0x82) {
                if ((style & 0xc00000) != 0xc00000 && !(style & 0x40000)) return {};
                extended &= ~0x20200u;
            }
        }
        auto edge = desktop::frame(style, extended, !is_child(style) && menus.contains(win->menu));
        if (!builtin) {
            const int bar = int(desktop::system_metric(2, screen_bounds()));
            // A bar needs room: the vertical one its width, the horizontal one a pixel more.
            if (outer) {
                if (outer->right - outer->left - edge.left - edge.right < bar) style &= ~0x200000u;
                if (outer->bottom - outer->top - edge.top - edge.bottom <= bar) style &= ~0x100000u;
            }
            if (style & 0x200000) (extended & 0x4000 ? edge.left : edge.right) += bar; // WS_VSCROLL
            if (style & 0x100000) edge.bottom += bar;                                  // WS_HSCROLL
        }
        return edge;
    }

    // Ask the window for its client rectangle with WM_NCCALCSIZE. `pos` is
    // absent while the window is being created.
    Rect client_rect(Call& c, const Hwnd& win, Rect outer, const WindowPos* pos = nullptr) {
        if (win->style & minimized) return {outer.left, outer.top, outer.left, outer.top};
        Scratch page(c.memory);
        c.memory.write(page.address, outer);
        if (pos) {
            c.memory.write(page.address + 16, win->outer);
            c.memory.write(page.address + 32, win->screen);
            c.memory.write(page.address + 48, page.address + 64);
            c.memory.write(page.address + 64, *pos);
        }
        send(c, win, nc_calc_size, pos != nullptr, page.address);
        auto r = c.memory.read<Rect>(page.address);
        r.right = std::max(r.left, r.right);
        r.bottom = std::max(r.top, r.bottom);
        const auto width = std::int64_t(r.right) - r.left, height = std::int64_t(r.bottom) - r.top;
        return placed(r.left, r.top, int(std::min<std::int64_t>(width, 65535)), int(std::min<std::int64_t>(height, 65535)));
    }

    // The part of the client area that has pixels.
    static Rect canvas(const Hwnd& win) {
        return win->surface ? intersection(win->area, win->surface->area()) : win->area;
    }

    // Place the client area. Returns true if its size changed.
    bool set_client(const Hwnd& win, Rect client) {
        const int width = client.right - client.left, height = client.bottom - client.top;
        const bool resized = width != win->area.right || height != win->area.bottom;
        win->screen = client;
        win->area = {0, 0, width, height};
        const auto pixels = backing(width, height);
        win->surface->reframe(client.left, client.top, pixels.x, pixels.y);
        return resized;
    }

    // Recompute the frame after a change of the menu or scroll bars.
    void frame_changed(Call& c, const Hwnd& win) {
        if (!win->destroying) position(c, win, {win->hwnd, 0, 0, 0, 0, 0, 0x37});
    }

    // WM_SIZE and WM_MOVE carry the client size and position.
    void send_size(Call& c, const Hwnd& win) {
        const Word how = win->style & minimized ? 1 : win->style & maximized ? 2 : 0;
        send(c, win, size, how, (Word(win->area.right) & 0xffff) | (Word(win->area.bottom) << 16));
    }
    void send_move(Call& c, const Hwnd& win) {
        send(c, win, move, 0, (Word(win->screen.left) & 0xffff) | (Word(win->screen.top) << 16));
    }

    // Showing a top-level window with an activating command (and creating
    // one with WS_VISIBLE) makes it the active and foreground window, as
    // documented for ShowWindow. WS_EX_NOACTIVATE windows never activate.
    void show_activates(Call& c, const Hwnd& win) {
        if (!window(win->hwnd) || win->destroying || (win->style & child_style) || win->message_only ||
            (win->extended & 0x08000000) || !enabled(win) || foreground == win->hwnd)
            return;
        activate(c, win);
    }

    Va find_window(Call& c, bool extended,bool ansi) {
        auto parent = extended ? c.arg(0) : 0, after = extended ? c.arg(1) : 0;
        if (parent == desktop::window) parent = 0;
        // FindWindowEx(HWND_MESSAGE, ...) searches only message-only windows.
        const bool message_only = parent == Va(-3);
        if (message_only) parent = 0;
        auto klass = c.arg(extended ? 2 : 0), title = c.arg(extended ? 3 : 1);
        auto read=[&](Va address,unsigned limit) {
            return folded(ansi ? acp::decode(c.narrow(address,limit*4)) : c.wide(address,limit));
        };
        auto name = klass > 0xffff ? read(klass,257) : std::u16string{};
        auto caption = title ? read(title,32768) : std::u16string{};
        auto eligible = !after;
        for (auto id : order) {
            auto win = window(id);
            if (win->parent != parent) continue;
            if (!parent && win->message_only != message_only) continue;
            if (!eligible) { eligible = id == after; continue; }
            if (klass && (klass <= 0xffff ? win->atom != klass : folded(win->name) != name)) continue;
            auto& text = win->edit ? win->edit->state.text : win->title;
            if (!title || folded(text) == caption) return id;
        }
        return 0;
    }

    Va enumerate_monitors(Call& c) {
        if (!c.arg(2)) return fail(c, 87);
        auto area = screen_bounds();
        if (c.arg(0)) {
            auto dc = dcs.find(c.arg(0));
            if (dc == dcs.end()) return fail(c, 6);
            area = intersection(area, bounds(dc->second.clip));
        }
        if (c.arg(1)) area = intersection(area, c.memory.read<Rect>(c.arg(1)));
        if (area.empty()) return 1;
        Scratch scratch(c.memory);
        c.memory.write(scratch.address, area);
        return c.callback(c.arg(2), std::array<Va, 4>{desktop::monitor, c.arg(0), scratch.address, c.arg(3)}) != 0;
    }

    Va map_points(Call& c, Va from, Va to, Va address, Word count, bool packed) {
        if (from == desktop::window) from = 0;
        if (to == desktop::window) to = 0;
        auto src = window(from), dst = window(to);
        if ((from && !src) || (to && !dst)) return fail(c, 1400);
        if (count > 65536 || (count && !address)) return fail(c, 87);
        auto a = src ? screen_rect(src) : Rect{};
        auto b = dst ? screen_rect(dst) : Rect{};
        auto dx = Word(a.left) - Word(b.left), dy = Word(a.top) - Word(b.top);
        std::vector<Point> points(count);
        c.memory.read(address, points.data(), count * sizeof(Point));
        for (auto& p : points) {
            p.x = int(Word(p.x) + dx);
            p.y = int(Word(p.y) + dy);
        }
        c.memory.write(address, points.data(), count * sizeof(Point));
        return packed ? (dy << 16) | (dx & 0xffff) : 1;
    }

    // A child left this part of its parent, which has to be painted.
    void expose(Call& c, const Hwnd& child, Rect part) {
        if (const auto parent = window(child->parent); parent && !parent->destroying && shown(parent))
            redraw(c, parent, regions::rectangle(part), 5);
    }

    void show(Call& c, const Hwnd& win, bool show) {
        if (show == bool(win->style & visible)) return;
        if (logs_dialogs() && !is_child(win->style))
            std::fprintf(stderr, "window %s: %#llx %s \"%s\"%s\n", show ? "shown" : "hidden",
                         static_cast<unsigned long long>(win->hwnd), utf8(win->name).c_str(),
                         utf8(win->title).c_str(), enabled(win) ? "" : " (disabled)");
        if (show) { win->style |= visible; win->invalidate(win->area, true); }
        else {
            win->style &= ~visible;
            expose(c, win, win->outer);
        }
        send(c, win, wm_show_window, show);
    }

    Va position(Call& c, const Hwnd& win, WindowPos p) {
        Scratch page(c.memory);
        if (!(p.flags & 0x400) && (win->parent || !win->message_only)) {
            c.memory.write(page.address, p);
            send(c, win, position_changing, 0, page.address);
            if (win->destroying) return 0;
            p = c.memory.read<WindowPos>(page.address);
            p.hwnd = win->hwnd;
        }
        const auto before = win->outer;
        // A minimized window keeps its size.
        if ((win->style & minimized) && !(p.flags & 0x8000)) p.flags |= 1;
        if (p.flags & 1) { p.width = before.right - before.left; p.height = before.bottom - before.top; }
        if (p.flags & 2) { p.x = before.left; p.y = before.top; }
        if (win->message_only && !win->parent) { // moves without a message
            win->outer = placed(p.x, p.y, p.width, p.height);
            set_client(win, win->outer);
            return 1;
        }
        const bool moved = p.x != before.left || p.y != before.top;
        const bool sized = p.width != before.right - before.left || p.height != before.bottom - before.top;
        if (update_lock == win->hwnd && moved) return fail(c, 87);
        {
            const auto r = placed(p.x, p.y, p.width, p.height);
            p.x = r.left, p.y = r.top, p.width = r.right - r.left, p.height = r.bottom - r.top;
        }
        if (!moved) p.flags |= 2;  // SWP_NOMOVE
        if (!sized) p.flags |= 1;  // SWP_NOSIZE
        if (!(p.flags & 4) && p.after != win->hwnd) {
            if (p.after > 1 && p.after != Va(-1) && p.after != Va(-2) && !window(p.after))
                return fail(c, 1400);
            if (!win->parent && p.after >= Va(-2)) { // HWND_TOPMOST and HWND_NOTOPMOST include the owned windows
                for (const auto& [id, w] : windows) {
                    auto owner = w;
                    for (int depth = 0; owner && owner != win && depth < 64; ++depth) owner = window(owner->owner);
                    if (owner != win) continue;
                    if (p.after == Va(-1)) w->extended |= 8; // WS_EX_TOPMOST
                    else w->extended &= ~8u;
                }
            }
            if (!p.after || p.after >= Va(-2)) raise(win);
            else {
                std::erase(order, win->hwnd);
                order.insert(p.after == 1 ? order.end() : std::next(std::ranges::find(order, p.after)), win->hwnd);
            }
        }
        const Rect outer{p.x, p.y, p.x + p.width, p.y + p.height};
        if (win->orphan) return fail(c, 87);
        const auto old = win->screen;
        Rect client = shifted(old, p.x - before.left, p.y - before.top);
        if (sized || (p.flags & 0x20)) { // SWP_FRAMECHANGED
            client = client_rect(c, win, outer, &p);
            if (win->destroying) return 0;
        }
        win->outer = outer;
        if (win->parent && (moved || sized) && (win->style & visible) && !(p.flags & 8)) expose(c, win, before);
        if (set_client(win, client)) {
            win->dirty.clear();
            if (!(p.flags & 8)) win->invalidate(win->area, true);
            for (auto& [id, dc] : dcs)
                if (dc.window == win && !dc.painting) limit(dc, regions::rectangle(canvas(win)));
        } else p.flags |= 0x800; // SWP_NOCLIENTSIZE
        if (client.left == old.left && client.top == old.top) p.flags |= 0x1000; // SWP_NOCLIENTMOVE
        if (p.flags & 0xc0) show(c, win, p.flags & 0x40);
        if (!win->destroying) {
            c.memory.write(page.address, p);
            send(c, win, position_changed, 0, page.address);
        }
        if (!(p.flags & 0x90) && !win->destroying && !is_child(win->style) && !win->parent && // SWP_NOACTIVATE, SWP_HIDEWINDOW
            (foreground != win->hwnd || input_of(win).active != win->hwnd)) set_foreground(c, win);
        return 1;
    }

    Va window_menu(Call& c,const Hwnd& win) {
        if (!(win->style&0x80000)) return 0; // WS_SYSMENU
        if (!menus.contains(win->system_menu)) win->system_menu=menus.system_menu(c,win->style);
        return win->system_menu;
    }

    Va translate_accelerator(Call& c,const Hwnd& win) {
        if (!c.arg(2)) return fail(c,87);
        auto msg=c.memory.read<Message>(c.arg(2));
        unsigned modifiers=0;
        if (keyboard.keys[16]&128) modifiers|=4;
        if (keyboard.keys[17]&128) modifiers|=8;
        if ((keyboard.keys[18]&128) || ((msg.id==0x104 || msg.id==0x106) && (msg.l&0x20000000)))
            modifiers|=16;
        auto id=menus.command(c.arg(1),msg.id,msg.w,modifiers);
        if (!id) return 0;
        Va sys=win->system_menu;
        if (*id>=0xf000) sys=window_menu(c,win);
        bool system=menus.action(sys,*id).has_value();
        auto menu=system ? sys : is_child(win->style) ? 0 : win->menu;
        auto action=menus.action(menu,*id);
        if (!enabled(win) || win->destroying || (action && (input_of(win).capture || (!system && (win->style&minimized)))))
            return 1;
        if (action) {
            // Callbacks may remove or disable a command, replace the menu,
            // or destroy the window. Never reuse an iterator after sending.
            auto current=[&]() -> std::optional<Menus::Action> {
                if (win->destroying || !enabled(win) || input_of(win).capture ||
                    menu!=(system ? win->system_menu : win->menu)) return {};
                return menus.action(menu,*id);
            };
            send(c,win,0x116,menu); // WM_INITMENU
            action=current();
            if (!action) return 1;
            if (system || action->popup) {
                send(c,win,0x117,action->popup ? action->popup : menu,
                     action->position | (system ? 0x10000u : 0));
                action=current();
            }
            if (!action || !action->enabled) return 1;
        }
        send(c,win,system ? 0x112 : command,0x10000u | *id);
        return 1;
    }

    Va translate(Call& c, const Message& m) {
        if (m.id == 0x101 || m.id == 0x105) return 1;
        if (m.id != 0x100 && m.id != 0x104) return 0;
        // SendInput with KEYEVENTF_UNICODE carries the character in the
        // high word of lParam and the VK_PACKET virtual key.
        if (m.w == 0xe7) return post(c, m.hwnd, m.id + 2, (m.l >> 16) & 0xffff, m.l & 0xffff);
        // Use the same guest-only layout and modifier state as ToUnicode.
        if (auto ch = keyboard.character(Word(m.w), keyboard.keys))
            post(c, m.hwnd, m.id + 2, *ch, m.l);
        return 1;
    }

    Hwnd control(const Hwnd& win, Word id) {
        for (const auto& child : children_of(win->hwnd))
            if (Word(child->menu) == id)
                return child;
        return {};
    }

    Va dialog_item(std::string_view name, Call& c, const Hwnd& win) {
        if (name == "CheckRadioButton") {
            // The documented interval is based on control IDs, independent
            // of group boundaries, tab order and gaps in the ID sequence.
            const int first=int(c.arg(1)), last=int(c.arg(2)), selected=int(c.arg(3));
            std::vector<Hwnd> items;
            for (const auto& child : children_of(win->hwnd)) {
                if (child->control==0x80 && buttons::is_radio(child->style) &&
                    int(child->menu)>=first && int(child->menu)<=last) items.push_back(child);
            }
            if (items.empty()) return fail(c,1421);
            for (const auto& child : items)
                if (!child->destroying && child->parent==win->hwnd)
                    send(c,child,0xf1,int(child->menu)==selected);
            return 1;
        }
        auto item = control(win, Word(c.arg(1)));
        if (!item) {
            if (name == "GetDlgItemInt" && c.arg(2)) c.memory.write(c.arg(2), 0u);
            return fail(c, 1421);
        }
        if (name == "GetDlgItem") return item->hwnd;
        if (name == "CheckDlgButton") { send(c,item,0xf1,Word(c.arg(2))); return 1; }
        if (name == "IsDlgButtonChecked") return send(c,item,0xf0);
        if (name.starts_with("SendDlgItemMessage"))
            return send(c,item,Word(c.arg(2)),c.arg(3),c.arg(4),name.ends_with('A'));
        if (name.starts_with("GetDlgItemText"))
            return send(c,item,get_text,Word(c.arg(3)),c.arg(2),name.ends_with('A'));
        if (name.starts_with("SetDlgItemText"))
            return send(c,item,set_text,0,c.arg(2),name.ends_with('A'));
        if (name=="SetDlgItemInt") {
            auto text=utf16(c.arg(3) ? std::to_string(int(c.arg(2))) : std::to_string(Word(c.arg(2))));
            auto bytes=2*(text.size()+1);
            Scratch buffer(c.memory,bytes);
            c.memory.write(buffer.address,text.c_str(),bytes);
            return send(c,item,set_text,0,buffer.address);
        }
        Scratch buffer(c.memory,512);
        send(c,item,get_text,256,buffer.address);
        auto value=dialogs::integer(c.wide(buffer.address,256),c.arg(3)!=0);
        if (c.arg(2)) c.memory.write(c.arg(2),Word(value.has_value()));
        return value.value_or(0);
    }

    // Rebuild tab order from live controls. Button checks may move WS_TABSTOP
    // and a dialog procedure may destroy or add controls at any time.
    Va next_control(const Hwnd& win, Va start, bool previous, bool group) {
        auto item = window(start);
        if (start && (!item || item->parent != win->hwnd)) return 0;
        std::vector<Hwnd> items;
        if (group && item) items = control_group(item);
        else items = children_of(win->hwnd);
        auto count=items.size();
        auto i=item ? std::size_t(std::ranges::find(items,item)-items.begin()) :
                      previous || !count ? 0 : count-1;
        for (std::size_t n=0; n<count; ++n) {
            i=(i + (previous ? count-1 : 1)) % count;
            const auto& next=items[i];
            if (next->destroying || !(next->style & visible) || !enabled(next)) continue;
            if (group || (next->style & 0x10000)) return next->hwnd;
        }
        return start;
    }

    bool dialog_member(const Hwnd& win,Hwnd target) {
        while (target && target!=win) target=window(target->parent);
        return target==win;
    }

    void dialog_focus(Call& c,const Hwnd& win,const Hwnd& next) {
        if (!next || next==win || next->destroying || !enabled(next) || !dialog_member(win,next)) return;
        set_focus(c,next->hwnd);
        if (next->destroying || win->destroying || !focused(next)) return;
        auto code=send(c,next,0x87); // DLGC_HASSETSEL
        if (!next->destroying && focused(next) && (code&8)) send(c,next,0xb1,0,Va(-1));
    }

    bool dialog_access_key(Call& c,const Hwnd& win,char16_t key) {
        if (key<32 || acp::high(key) || acp::low(key)) return false;
        auto requested=fold_case(std::u16string_view(&key,1));
        std::vector<Hwnd> matches;
        for (const auto& item : children_of(win->hwnd)) {
            if (!(item->style&visible) || item->destroying || !enabled(item)) continue;
            if (item->control!=0x80 && (item->control!=0x82 || (item->style&0x80))) continue;
            const auto& text=item->title;
            for (std::size_t k=0;k+1<text.size();++k) {
                if (text[k]!=u'&') continue;
                auto ch=text[++k];
                if (ch==u'&') continue; // escaped ampersand
                if (!acp::high(ch) && !acp::low(ch) &&
                    fold_case(std::u16string_view(&ch,1))==requested) matches.push_back(item);
                break;
            }
        }
        if (matches.empty()) return false;
        auto chosen=matches.front();
        // Repeated access keys cycle focus. A unique button invokes its
        // normal click chain, while a static label names the next tab stop.
        for (std::size_t i=1;i<matches.size();++i)
            if (focused(matches[i-1])) chosen=matches[i];
        if (chosen->control==0x82 || buttons::kind(chosen->style)==buttons::group)
            dialog_focus(c,win,window(next_control(win,chosen->hwnd,false,false)));
        else {
            dialog_focus(c,win,chosen);
            if (matches.size()==1 && !chosen->destroying && chosen->parent==win->hwnd && !win->destroying)
                send(c,chosen,0xf5);
        }
        return true;
    }

    Va dialog_key(Call& c,const Hwnd& win,Va address,bool ansi=false) {
        if (!address) return 0;
        auto event=c.memory.read<Message>(address);
        if (event.id<0x100 || event.id>0x107) return 0;
        auto from=window(event.hwnd);
        if (!from || !dialog_member(win,from)) return 0;
        const bool down=event.id==0x100;
        auto code=down || acp::character(event.id) ? send(c,from,0x87,event.w,address,ansi) : 0;
        // A control may reparent or destroy itself in WM_GETDLGCODE.
        if (win->destroying || from->destroying || !dialog_member(win,from)) return 1;
        if (event.id==0x106 && !(code&4) && (!ansi || event.w<128) &&
            dialog_access_key(c,win,char16_t(event.w))) return 1;
        if (down && !(code&4)) { // DLGC_WANTALLKEYS / DLGC_WANTMESSAGE
            bool arrows=event.w>=37 && event.w<=40;
            if ((event.w==9 && !(code&2)) || (arrows && !(code&1))) {
                const bool previous=arrows ? event.w<=38 : (keyboard.keys[16] & 128)!=0;
                auto next=window(next_control(win,from==win ? 0 : from->hwnd,previous,arrows));
                if (!next) return 0;
                dialog_focus(c,win,next);
                if (arrows && !next->destroying && next->control==0x80 &&
                    buttons::kind(next->style)==buttons::auto_radio && !next->button.check)
                    send(c,next,0xf5);
                return 1;
            }
            if (event.w==13 || event.w==27) {
                Word choice=2;
                if (event.w==13) {
                    if (code&0x30) choice=Word(from->menu);
                    else {
                        auto selected=Word(send(c,win,0x400)); // DM_GETDEFID
                        if (win->destroying) return 1;
                        choice=selected>>16==0x534b ? selected&0xffff : 1;
                    }
                }
                auto target=control(win,choice);
                if (!target || (!target->destroying && enabled(target)))
                    send(c,win,command,choice,target ? target->hwnd : 0);
                return 1;
            }
        }
        // The caller must not translate or dispatch messages consumed by
        // IsDialogMessage. Deliver requested keys and characters exactly once.
        translate(c,event);
        deliver(c,from,event.id,event.w,event.l,ansi);
        return 1;
    }

    // Waits for the next message of a modal loop. False when none can come:
    // no user, script, timer or other thread is there to end the dialog.
    bool await_input(Call& c) {
        if (c.stopping()) return false;
        auto& q = self(c);
        auto wake = next_due(q.id);
        if (!endpoint && commands.empty() && wake == Steady::time_point::max() && q.incoming.empty() && !others_alive())
            return false;
        if (script_idle(q)) return true;
        if (!commands.empty()) wake = std::min(wake, Steady::now() + std::chrono::milliseconds(16));
        block(c, q, wake);
        return true;
    }

    void modal_pump(Call& c, const Hwnd& win) {
        // The guest may finish a modal dialog in WM_INITDIALOG or by posting
        // its own requests. Never synthesize a user's answer or open host UI.
        // The user can work with the dialog, whatever the program was doing
        // when it opened it.
        struct Working {
            unsigned depth = std::exchange(constructing, 0);
            ~Working() { constructing = depth; }
        } working;
        Scratch page(c.memory);
        const auto owner = window(win->above());
        while (!win->dialog->result && !win->destroying) {
            // The owner hears when the dialog has nothing to do: WM_ENTERIDLE(MSGF_DIALOGBOX).
            if (owner && !(win->style & 0x100) && !owner->destroying && // DS_NOIDLEMSG
                !next(c, true, false, false, page.address, 0, 0, 0, 0)) {
                send(c, owner, 0x121, 0, win->hwnd);
                if (win->dialog->result || win->destroying) break;
            }
            // PeekMessage(PM_REMOVE) in this thread, as the guest would.
            if (!retrieve(c, true, false, page.address, 0, 0, 0, 1)) {
                if (win->dialog->result || win->destroying) break;
                if (!await_input(c)) {
                    c.error(1459); // ERROR_REQUIRES_INTERACTIVE_WINDOWSTATION
                    break;
                }
                continue;
            }
            auto msg = c.memory.read<Message>(page.address);
            if (msg.id == quit) { post(c, 0, quit, msg.w, 0); break; }
            if (const auto sheet = win->sheet) {
                ControlHost host(*this, c, win);
                if (sheet->pretranslate(host, page.address)) {
                    if (sheet->result) win->dialog->result = sheet->result;
                    continue;
                }
            } else if (dialog_key(c,win,page.address)) continue;
            if (msg.id == 0x113 && msg.l)
                timer_callback(c, msg);
            else if (auto receiver = window(msg.hwnd)) deliver(c, receiver, msg.id, msg.w, msg.l);
        }
    }

    // DispatchMessage calls a TimerProc itself. An exception in it does not
    // reach the program, unless that turned the suppression off.
    void timer_callback(Call& c, const Message& m) {
        const std::array<Va, 4> args{m.hwnd, m.id, m.w, m.time};
        if (stations::suppresses_timer_exceptions()) c.callback_guarded(m.l, args);
        else c.callback(m.l, args);
    }

    // A message box, task dialog or name prompt. `field` is the first text
    // of its edit control, if it is to have one.
    Hwnd make_task(Call& c, dialogs::Task task, const std::u16string* field = nullptr) {
        auto make = [&](Va klass, Va parent, Va id, Word style, const std::u16string& text) {
            const auto bytes = (text.size() + 1) * 2;
            Scratch title(c.memory, bytes);
            c.memory.write(title.address, text.c_str(), bytes);
            return window(create_window(c, CreateInfo{0, 0, id, parent, 22, 320, 8, 8, style, 0, title.address, klass, 0}));
        };
        auto win = make(0x8002, task.parent, 0, 0x80c80000, task.title); // WS_POPUP | WS_CAPTION | WS_SYSMENU
        if (!win) return {};
        win->dialog->modal = true;
        auto& t = win->task.emplace(std::move(task));
        const auto font = nested("GetStockObject", c, {17}); // DEFAULT_GUI_FONT
        // From top to bottom, with the push buttons in a row at the end.
        std::vector<std::pair<Hwnd, controls::Extent>> column, row;
        auto add = [&](Va klass, Va id, Word style, const std::u16string& text) {
            const bool push = klass == 0x80 && (style & 15) < 2;
            auto item = make(klass, win->hwnd, id, style | child_style | visible, text);
            if (!item) return item;
            send(c, item, 0x30, font); // WM_SETFONT
            auto size = text_size(c, item, text, 480);
            if (klass == 0x81) size = {300, 24};
            else if (push) size = {std::max(88, size.width + 24), 26};
            else if (klass == 0x80) size = {size.width + 24, std::max(18, size.height)};
            (push ? row : column).emplace_back(item, size);
            return item;
        };
        constexpr Word group = 0x20000, stop = 0x10000, plain = 0x80; // SS_NOPREFIX
        Hwnd icon;
        if (t.icon) {
            icon = make(0x82, win->hwnd, 0x14, child_style | visible | 3, {}); // SS_ICON
            if (icon) send(c, icon, 0x170, nested("LoadIconW", c, {0, t.icon})); // STM_SETICON
        }
        if (!t.instruction.empty()) add(0x82, 0xffff, plain, t.instruction);
        if (!t.content.empty()) add(0x82, 0xffff, plain, t.content);
        if (field) add(0x81, 0x480, stop | 0x800080, *field); // WS_BORDER | ES_AUTOHSCROLL
        for (const auto& radio : t.radios)
            if (auto item = add(0x80, radio.id, 9 | (&radio == &t.radios.front() ? group | stop : 0), radio.label))
                item->button.check = radio.id == t.radio;
        if (!t.verification.empty())
            if (auto check = add(0x80, 0xfffe, 3 | group | stop, t.verification)) check->button.check = t.checked;
        for (std::size_t i = 0; i < t.buttons.size(); ++i) {
            const auto& button = t.buttons[i];
            const bool first = t.preferred ? button.id == t.preferred : !i;
            if (add(0x80, button.id, Word(first) | stop | (i ? 0 : group), button.label) && first)
                win->dialog->default_id = button.id;
        }
        if (win->destroying) return win;

        constexpr int margin = 12, gap = 8;
        const int left = margin + (icon ? 32 + margin : 0);
        int width = 0, height = margin, buttons = 0;
        for (auto& [item, size] : column) width = std::max(width, left + size.width);
        for (auto& [item, size] : row) buttons += size.width + (buttons ? gap : 0);
        width = std::max(width, margin + buttons) + margin;
        auto put = [&](const Hwnd& item, int x, int y, controls::Extent size) {
            if (!item->destroying) position(c, item, {item->hwnd, 0, x, y, size.width, size.height, 0x14}); // NOZORDER | NOACTIVATE
        };
        if (icon) put(icon, margin, margin, {32, 32});
        for (auto& [item, size] : column) {
            put(item, left, height, size);
            height += size.height + gap;
        }
        if (icon) height = std::max(height, margin + 32 + gap);
        height += gap;
        for (int x = width - margin - buttons; auto& [item, size] : row) {
            put(item, x, height, size);
            x += size.width + gap;
        }
        height += 26 + margin;
        if (win->destroying) return win;
        width += win->outer.right - win->outer.left - win->area.right;
        height += win->outer.bottom - win->outer.top - win->area.bottom;
        const auto area = desktop::work_area(screen_bounds());
        position(c, win, {win->hwnd, 0, area.left + std::max(0, (area.right - area.left - width) / 2),
                          area.top + std::max(0, (area.bottom - area.top - height) / 2), width, height, 0x14});
        return win;
    }

    // The size of a text in the font of a control, wrapped at `widest`.
    controls::Extent text_size(Call& c, const Hwnd& win, const std::u16string& text, int widest) {
        if (text.empty()) return {};
        const auto bytes = 2 * (text.size() + 1);
        Scratch page(c.memory, bytes + sizeof(Rect));
        const auto words = page.address + sizeof(Rect);
        c.memory.write(page.address, Rect{0, 0, widest, 0});
        c.memory.write(words, text.c_str(), bytes);
        const auto dc = nested("GetDC", c, {win->hwnd});
        const auto old = nested("SelectObject", c, {dc, win->control_font});
        nested("DrawTextW", c, {dc, words, Va(-1), page.address, 0xc10}); // DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX
        if (old) nested("SelectObject", c, {dc, old});
        nested("ReleaseDC", c, {win->hwnd, dc});
        const auto r = c.memory.read<Rect>(page.address);
        return {r.right + 2, r.bottom};
    }

    Va message_box(std::string_view name, Call& c) {
        Constructing building(constructing);
        dialogs::Task task;
        try {
            Scratch page(c.memory);
            task = dialogs::message_box(c, name, resources, page.address);
        } catch (const dialogs::Invalid& e) { return fail(c, e.code); }
        catch (const MemoryFault&) { return fail(c, 998); }
        // Offscreen runs never show the box; TRANSMUTE_LOG_DIALOGS reports
        // its text on the host's stderr for diagnosis.
        if (std::getenv("TRANSMUTE_LOG_DIALOGS"))
            std::fprintf(stderr,"message box: %s: %s%s\n",utf8(task.title).c_str(),
                         utf8(task.instruction).c_str(),utf8(task.content).c_str());
        return scripted_choice(c,std::move(task));
    }

    // SHBrowseForFolder messages are handled only on the current virtual HWND.
    struct BrowseReceiver { Va hwnd; Hwnd edit; const FolderHooks* hooks; };
    static inline thread_local BrowseReceiver* browser{};

    Va browse_message(Call& c, const Hwnd& win, Word id, Va first, Va second) {
        ++stats.messages;
        if (id==0x465) { // BFFM_ENABLEOK
            auto ok=control(win,1);
            if (!ok) return 0;
            if (second) ok->style&=~disabled;
            else ok->style|=disabled;
            send(c,ok,0x0a,second!=0);
            return 1;
        }
        const auto text=browser->hooks->selection(id==0x466,first!=0,second);
        if (!text || browser->edit->destroying) return 0;
        const auto bytes=2*(text->size()+1);
        Scratch page(c.memory,bytes);
        c.memory.write(page.address,text->c_str(),bytes);
        return send(c,browser->edit,0x0c,0,page.address); // WM_SETTEXT
    }

    // `class=#32770 command N` for a button that the dialog offers.
    static bool answers(const GuiCommand& event, const dialogs::Task& task, bool closes = false) {
        const auto button = closes && event.message == close ? 2u : Word(event.wparam);
        return event.target == GuiCommand::Target::Class && event.class_name == u"#32770" &&
               (event.message == command || (closes && event.message == close)) &&
               std::ranges::find(task.buttons, button, &dialogs::Task::Choice::id) != task.buttons.end();
    }

    // Only the explicit standard-dialog command following the complete
    // edit can commit it. An unrelated or incomplete script stays queued.
    Va scripted_choice(Call& c, dialogs::Task task, std::u16string* field = nullptr,
                       const FolderHooks* folder = nullptr) {
        auto owner = window(task.parent);
        if (task.parent && (!owner || owner->destroying)) return fail(c, 1400);
        // Without a script the user answers, or the time of the box runs out.
        const bool live = commands.empty() && (endpoint || task.timeout);
        if (!live && (selecting || staged || commands.empty())) return fail(c, 1459);
        std::u16string text;
        if (field && !live) {
            for (const auto& event : commands) {
                if (event.target != GuiCommand::Target::Class || event.class_name != u"edit" ||
                    event.message != 0x102) break;
                if (event.wparam < 32 || text.size() >= 32767) return fail(c,123);
                text.push_back(char16_t(event.wparam));
            }
        }
        if (!live && text.size()==commands.size()) return fail(c,1459);
        const auto choice = live ? GuiCommand{} : commands[text.size()];
        const auto selected = field && choice.message==close ? 2u : Word(choice.wparam);
        if (!live && !answers(choice, task, field != nullptr)) return fail(c, 1459);
        std::optional<Constructing> pending;
        if (!live) pending.emplace(selecting);
        const auto old_focus=input_of(c).focus;
        const auto timeout = task.timeout;
        auto win = make_task(c, std::move(task), field);
        if (!win) return fail(c, 8);
        const auto edit = field ? control(win, 0x480) : Hwnd{};
        if (field && (!edit || !edit->edit)) {
            if (!win->destroying) remove(c,win);
            return fail(c,8);
        }
        BrowseReceiver receiver{win->hwnd,edit,folder};
        struct Reset {
            BrowseReceiver*& active;
            ~Reset() { active=nullptr; }
        } reset{browser};
        if (folder && edit) {
            browser=&receiver;
            folder->notify(win->hwnd,false,{});
        }
        const bool disable = owner && !owner->destroying && !(owner->style & disabled);
        if (disable) {
            owner->style |= disabled;
            send(c, owner, 0x0a, 0);
        }
        if (!win->destroying) {
            show(c, win, true);
            show_activates(c, win);
        }
        if (edit && !edit->destroying) {
            set_focus(c,edit->hwnd);
            // Treat a run of UTF-16 input as one replacement. This avoids
            // drawing a split surrogate pair or repainting per character.
            if (!text.empty() && !edit->destroying) {
                send(c,edit,0xb1,0,~Va{}); // EM_SETSEL
                const auto bytes=2*(text.size()+1);
                Scratch replacement(c.memory,bytes);
                c.memory.write(replacement.address,text.c_str(),bytes);
                if (!edit->destroying) send(c,edit,0xc2,1,replacement.address);
            }
        }
        if (folder && edit && !win->destroying && !edit->destroying && selected==1)
            folder->notify(win->hwnd,true,edit->edit->state.text);
        auto button = control(win, live ? win->dialog->default_id : selected);
        if (live && !win->destroying) {
            if (!edit) dialog_focus(c, win, button);
            if (timeout) nested("SetTimer", c, {win->hwnd, dialogs::Task::timer, timeout, 0});
            if (!win->dialog->result && !win->destroying) modal_pump(c, win);
        } else if (button && !win->destroying && !button->destroying && enabled(button) && shown(button) &&
            (!edit || !edit->destroying)) {
            for (std::size_t i=0;i<=text.size();++i) commands.pop_front();
            send(c, button, 0xf5); // BM_CLICK sends BN_CLICKED to the dialog.
        }
        const auto result = win->dialog->result;
        if (edit && result==1) *field=edit->edit->state.text;
        if (disable && !owner->destroying) {
            owner->style &= ~disabled;
            send(c, owner, 0x0a, 1);
        }
        if (!win->destroying) remove(c, win);
        if (window(old_focus)) set_focus(c,old_focus);
        return result ? *result : fail(c, 1459);
    }

    Va file_dialog(std::string_view name, Call& c) {
        Constructing building(constructing);
        auto error=[&](Word common,Word code) {
            dialog_error=common;
            return fail(c,code);
        };
        if (!files) return error(picker::init,3);
        std::optional<picker::Request> request;
        try {
            request.emplace(c,name);
        } catch (const picker::Failure& e) { return error(e.common,e.system); }
        catch (const MemoryFault&) { return error(picker::init,998); }
        catch (const FileError& e) { return error(picker::invalid_name,e.code); }
        auto& dialog=*request;
        auto field=dialog.suggested;
        for (;;) {
            dialogs::Task task;
            task.parent=dialog.info.owner;
            task.title=dialog.caption.empty() ? (dialog.save ? u"Save As" : u"Open") : dialog.caption;
            task.buttons={{1,dialog.save ? u"Save" : u"Open"},{2,u"Cancel"}};
            auto selected=scripted_choice(c,std::move(task),&field);
            if (!selected) return error(picker::unavailable,c.error());
            if (selected==2) { dialog_error=0; return 0; }
            picker::Selection result;
            try {
                result=dialog.select(*files,field);
            } catch (const picker::Failure& e) { return error(e.common,e.system); }
            catch (const FileError& e) { return error(picker::invalid_name,e.code); }

            if (result.confirm!=picker::Confirm::None) {
                dialogs::Task question;
                question.parent=dialog.info.owner;
                question.title=result.confirm==picker::Confirm::Replace ? u"Confirm Save As" : u"Confirm Create";
                question.content=field;
                question.buttons={{6,u"Yes"},{7,u"No"}};
                auto confirmed=scripted_choice(c,std::move(question));
                if (!confirmed) return error(picker::unavailable,c.error());
                if (confirmed==7) continue; // Stay in the picker until an explicit selection or cancel.
            }
            try {
                dialog.publish(c.memory,*files,result);
            } catch (const picker::Failure& e) { return error(e.common,e.system); }
            catch (const MemoryFault&) { return error(picker::init,998); }
            catch (const FileError& e) { return error(picker::invalid_name,e.code); }
            dialog_error=0;
            return 1;
        }
    }

    Va task_dialog(Call& c) {
        Constructing building(constructing);
        Scratch page(c.memory);
        dialogs::Task task;
        try {
            task = dialogs::Task::parse(c, resources, page.address);
        } catch (const dialogs::Invalid& e) { return 0x80070000u | (e.code & 0xffff); }
        catch (const MemoryFault&) { return dialogs::Task::invalid; }
        // Like a message box: a user answers, or the next line of the script.
        // A program with a callback can end the dialog itself.
        if (!task.callback && !endpoint && (commands.empty() || !answers(commands.front(), task)))
            return dialogs::Task::interactive;
        if (task.parent && !window(task.parent)) return dialogs::Task::invalid;
        auto win = make_task(c, std::move(task));
        if (!win) return dialogs::Task::invalid;
        auto& t = *win->task;
        auto owner = window(t.parent);
        if (owner && (owner->destroying || (owner->style & disabled))) owner.reset();
        const auto old_focus = input_of(c).focus;
        t.notify(c, win->hwnd, 7); // TDN_DIALOG_CONSTRUCTED
        if (!win->destroying) t.notify(c, win->hwnd, 0); // TDN_CREATED
        if (!win->destroying && !win->dialog->result) {
            if (owner) nested("EnableWindow", c, {owner->hwnd, 0});
            show(c, win, true);
            show_activates(c, win);
            if (!win->destroying) dialog_focus(c, win, control(win, win->dialog->default_id));
        } else owner.reset();
        if (!win->destroying && !win->dialog->result) modal_pump(c, win);
        auto result = win->dialog->result;
        if (owner && !owner->destroying) nested("EnableWindow", c, {owner->hwnd, 1});
        if (!win->destroying) remove(c, win);
        if (window(old_focus)) set_focus(c, old_focus);
        t.notify(c, win->hwnd, 5); // TDN_DESTROYED, HWND no longer valid.
        if (!result) return dialogs::Task::interactive;
        if (c.arg(1)) c.memory.write(c.arg(1), Word(*result));
        if (c.arg(2)) c.memory.write(c.arg(2), t.radio);
        if (c.arg(3)) c.memory.write(c.arg(3), Word(t.checked));
        return 0;
    }

    Va dialog_box(std::string_view name, Call& c) {
        Constructing building(constructing);
        bool modal = name.starts_with("DialogBox");
        // The API suffix selects the resource-name and callback encoding.
        // DLGTEMPLATE and DLGTEMPLATEEX always contain UTF-16 strings.
        const bool ansi=name.ends_with('A');
        Va failure = modal ? Va(-1) : 0;
        auto module = c.arg(0), source = c.arg(1), owner = c.arg(2), proc = c.arg(3);
        dialogs::Template parsed;
        try {
            Va length = 16u << 20;
            if (name.find("Indirect") == name.npos)
                std::tie(source, length) = dialogs::resource(c, resources, module, source, ansi);
            parsed = dialogs::parse(c.memory, source, length);
        } catch (const dialogs::Invalid& e) { return fail(c, e.code, failure); }
        catch (const MemoryFault&) { return fail(c, 13, failure); }
        auto& frame = parsed.frame;
        auto units = parsed.units;
        // The owner of a modal dialog is never a child window.
        if (modal)
            for (auto w = window(owner); w && is_child(w->style) && w->parent; w = window(w->parent)) owner = w->parent;
        auto info = [&](const dialogs::Control& item, Va parent, Va menu, Word style) {
            return CreateInfo{item.data, module, menu, parent, units.y(item.height), units.x(item.width),
                              units.y(item.y), units.x(item.x), style, 0, item.title, item.klass, item.extended};
        };
        auto menu = parsed.menu ? menus.load(c, module, parsed.menu) : 0;
        Word dialog_style = (frame.style | 4) & ~visible; // DS_3DLOOK
        if (!(dialog_style & child_style) || (dialog_style & 0x400)) frame.extended |= 0x10000; // WS_EX_CONTROLPARENT
        // DS_CONTROL: a page of another dialog, without caption and menu.
        if (dialog_style & 0x400) dialog_style &= ~0xc80000u;
        // The template gives the client area; the frame goes around it.
        auto outline = info(frame, owner, menu, dialog_style);
        const auto edge = desktop::frame(outline.style, outline.extended, menu != 0);
        outline.width += edge.left + edge.right;
        outline.height += edge.top + edge.bottom;
        auto win = window(create_window(c, outline));
        if (!win) {
            if (menu) menus.destroy(menu);
            return failure;
        }
        if (!win->dialog) {
            // A private dialog class (CLASS in the template) must reserve
            // DLGWINDOWEXTRA bytes; its procedure normally forwards to DefDlgProc.
            if (win->extra.size() < 30) {
                remove(c, win);
                return fail(c, 1407, failure);
            }
            win->dialog.emplace();
        }
        auto& state = *win->dialog;
        state.modal = modal;
        state.units = units;
        if (parsed.font) {
            state.own_font = gdi_handle();
            fonts.emplace(state.own_font, *parsed.font);
            win->control_font = state.own_font;
        }
        for (const auto& spec : parsed.items) {
            const auto child = create_window(c, info(spec, win->hwnd, spec.id, spec.style | child_style));
            if (!child) {
                if (frame.style & 0x10) continue; // DS_NOFAILCREATE
                remove(c, win);
                return failure;
            }
            if (auto item = window(child)) {
                if (!state.default_id && item->control==0x80 &&
                    buttons::kind(item->style)==buttons::default_push) state.default_id=spec.id;
                if (state.own_font) send(c, item, 0x30, state.own_font, 0);
            }
            if (win->destroying) return failure;
        }
        win->dialog_ansi = ansi;
        std::memcpy(win->extra.data() + 8, &proc, sizeof(proc)); // DWLP_DLGPROC
        const auto initial = first_control(win);
        const auto first = initial ? initial->hwnd : 0;
        // A modal dialog disables its owner. EndDialog enables it, even if
        // it was disabled before.
        auto parent = window(owner);
        const auto old_focus = input_of(c).focus;
        const bool disable = modal && parent;
        if (disable && !(parent->style & disabled)) {
            parent->style |= disabled;
            send(c, parent, 0x0a, 0);
        }
        if (!win->destroying && send(c, win, 0x110, first, c.arg(4)) && first &&
            !state.result && !win->destroying && ((frame.style & visible) || modal || !(frame.style & 0x400))) // DS_CONTROL
            dialog_focus(c, win, window(first));
        if (!state.result && !win->destroying && ((frame.style & visible) || modal)) {
            show(c, win, true);
            show_activates(c, win);
        }
        if (!modal) return win->destroying ? 0 : win->hwnd;

        modal_pump(c, win);
        const auto result = state.result.value_or(c.error() == 1459 ? failure : 1);
        if (!win->destroying) remove(c, win);
        if (window(old_focus)) set_focus(c, old_focus);
        return result;
    }

    // The control that gets the focus of a new dialog: the first tab stop,
    // or without one the first control.
    Hwnd first_control(const Hwnd& win) {
        if (auto stop=window(next_control(win,0,false,false))) return stop;
        for (auto& child : children_of(win->hwnd)) return child;
        return {};
    }

    Va dialog_default(Call& c,const Hwnd& win,Word id,Va first,Va second,bool ansi) {
        auto& state=*win->dialog;
        if (id==0x400) // DM_GETDEFID
            return state.default_id ? 0x534b0000u|(state.default_id&0xffff) : 0;
        if (id==0x401) { // DM_SETDEFID
            auto previous=std::exchange(state.default_id,Word(first));
            if (state.default_id!=previous) {
                if (auto old=control(win,previous);old && old->control==0x80 &&
                    buttons::kind(old->style)==buttons::default_push) send(c,old,0xf4,0,1);
                if (auto target=control(win,state.default_id);!win->destroying && target &&
                    target->control==0x80 && buttons::kind(target->style)==buttons::push)
                    send(c,target,0xf4,1,1);
            }
            return 1;
        }
        if (id==0x28) { // WM_NEXTDLGCTL
            Va target=(second&0xffff) ? first : next_control(win,input_of(c).focus,first!=0,false);
            dialog_focus(c,win,window(target));
            return 0;
        }
        if (id==close) { // as if Cancel was pressed, unless that is disabled
            const auto cancel=control(win,2);
            if (!cancel || enabled(cancel)) post(c,win->hwnd,command,2,cancel ? cancel->hwnd : 0);
            return 0;
        }
        if (id==6) { // WM_ACTIVATE: the focus returns to the control that had it
            const auto now=window(input_of(win).focus);
            if (!(first&0xffff)) state.saved_focus=now && dialog_member(win,now) ? now->hwnd : 0;
            else if (!(first>>16&0xffff))
                if (auto saved=window(std::exchange(state.saved_focus,Va{})); saved && dialog_member(win,saved) && enabled(saved))
                    set_focus(c,saved->hwnd);
            return 0;
        }
        if (id==7) { // WM_SETFOCUS: a dialog passes the focus to a control
            auto target=window(std::exchange(state.saved_focus,Va{}));
            if (!target || !dialog_member(win,target)) target=first_control(win);
            dialog_focus(c,win,target);
            return 0;
        }
        return default_proc(c,win,id,first,second,ansi);
    }

    Va dialog_proc(Call& c,const Hwnd& win,Word id,Va first,Va second,bool ansi=false) {
        if (win->find && (id == 0x111 || id == 0x10)) return find_command(c, win, id == 0x10 ? 2 : Word(first & 0xffff));
        if (win->task) {
            auto value = win->task->message(c, win->hwnd, *win->dialog, id, first, second);
            if (value) return *value;
        }
        if (const auto sheet = win->sheet) {
            ControlHost host(*this, c, win);
            const auto value = sheet->message(host, id, first, second);
            if (sheet->result && win->dialog) win->dialog->result = sheet->result;
            if (id == 0x82) { // WM_NCDESTROY
                for (auto page : sheet->release()) nested("DestroyPropertySheetPage", c, {page});
                win->sheet.reset();
            }
            if (value) return *value;
        }
        Va proc{};
        std::memcpy(&proc, win->extra.data() + 8, sizeof(proc));
        if (!proc) return dialog_default(c,win,id,first,second,ansi);
        const bool receiver_ansi=win->dialog_ansi;
        auto invoke=[&](Word message,Va w,Va l) {
            std::fill_n(win->extra.data(), sizeof(Va), 0);
            auto handled=c.callback(proc,std::array<Va,4>{win->hwnd,message,w,l});
            // These messages use the callback result directly. All other
            // handled messages return DWLP_MSGRESULT, which nested sends reset.
            if (message==0x110 || message==0x2e || message==0x2f || message==0x37 ||
                message==0x39 || (message>=0x132 && message<=0x138)) return handled;
            if (handled || win->destroying) {
                Va result{};
                std::memcpy(&result,win->extra.data(),sizeof(result));
                return result;
            }
            return dialog_default(c,win,message,w,l,receiver_ansi);
        };
        return ansi==receiver_ansi ? invoke(id,first,second) :
               bridge(c,win,id,first,second,ansi,invoke);
    }

    // Snapshot the group before a BM_SETCHECK crosses a guest subclass.
    // The guest may destroy or reparent other members during the call.
    std::vector<Hwnd> control_group(const Hwnd& win) {
        std::vector<Hwnd> group;
        bool included{};
        for (const auto& item : children_of(win->parent)) {
            if (item->style & 0x20000) { // WS_GROUP
                if (included) break;
                group.clear();
            }
            group.push_back(item);
            included |= item == win;
        }
        return group;
    }

    void button_action(Call& c, const Hwnd& win) {
        if (win->destroying || !enabled(win)) return;
        switch (buttons::kind(win->style)) {
        case buttons::auto_box: send(c,win,0xf1,!win->button.check); break;
        case buttons::auto_three: send(c,win,0xf1,(win->button.check+1)%3); break;
        case buttons::auto_radio:
            for (const auto& item : control_group(win)) {
                if (item->destroying || item->parent!=win->parent || item->control!=0x80 ||
                    !buttons::is_radio(item->style)) continue;
                send(c,item,0xf1,item==win);
            }
            break;
        case buttons::group: return;
        default: break;
        }
        if (!win->destroying) notify(c,win,0); // BN_CLICKED observes the new state.
    }

    // The menu part of a split button.
    void drop_down(Call& c, const Hwnd& win) {
        Rect record=win->area; // NMBCDROPDOWN
        send(c,win,0x1606,1); // BCM_SETDROPDOWNSTATE
        if (!win->destroying) ControlHost(*this,c,win).notify(-1248,&record,sizeof record); // BCN_DROPDOWN
        if (!win->destroying) send(c,win,0x1606);
    }

    std::optional<Va> button_message(Call& c, const Hwnd& win, Word id, Va first, Va second) {
        auto& state = win->button;
        // The button hears about its own state through its whole subclass chain.
        auto pushed = [&](bool value) {
            if (state.pushed!=value) send(c,win,0xf3,value);
        };
        // Ends the click under way. Without one, nothing here belongs to the button.
        auto finish = [&] {
            if (!std::exchange(state.tracking,false)) return;
            pushed(false);
            if (!win->destroying && captured(win)) set_capture(c,0);
        };
        auto inside = [&] { return win->area.contains(std::int16_t(second),std::int16_t(second>>16)); };
        switch (id) {
        case 0x203: // WM_LBUTTONDBLCLK: a second press, except where the program wants to know
            if (enabled(win) && ((win->style & 0x4000) || buttons::is_radio(win->style) || buttons::kind(win->style)==11)) {
                notify(c,win,5); // BN_DBLCLK
                return 0;
            }
            [[fallthrough]];
        case 0x201: // WM_LBUTTONDOWN
            if (enabled(win) && buttons::kind(win->style)!=buttons::group) {
                if (buttons::Face::is_split(win->style)) {
                    ControlHost host(*this,c,win);
                    if (std::int16_t(second) >= win->area.right-win->face().split_width(host)) {
                        drop_down(c,win);
                        return 0;
                    }
                }
                state.tracking=true;
                set_capture(c,win->hwnd);
                if (!win->destroying) set_focus(c,win->hwnd);
                if (win->destroying || !enabled(win)) return 0;
                if (state.tracking) pushed(true);
            }
            return 0;
        case 0x200:
            if (state.tracking && captured(win)) pushed(inside());
            return 0;
        case 0x202:
            if (state.tracking && !state.keyboard) {
                const bool click=state.pushed && inside();
                finish();
                if (click && !win->destroying) button_action(c,win);
            }
            return 0;
        case 0x1f: case 0x215: case kill_focus: // cancel, capture lost, focus lost
            state.keyboard=false;
            if (id==0x215) {
                if (std::exchange(state.tracking,false)) pushed(false);
                return 0;
            }
            finish();
            if (id==kill_focus && !win->destroying) {
                if (win->style & 0x4000) notify(c,win,7);
                if (!win->destroying) win->invalidate(win->area,false);
            }
            return 0;
        case gain_focus:
            win->invalidate(win->area,false);
            if (win->style & 0x4000) notify(c,win,6); // BS_NOTIFY
            // Reaching an unchecked radio button other than with the mouse chooses it.
            if (!win->destroying && buttons::is_radio(win->style) && !state.check && !state.tracking) notify(c,win,0);
            return 0;
        case 0x100:
            if (first==40 && enabled(win) && buttons::Face::is_split(win->style)) { // VK_DOWN
                drop_down(c,win);
                return 0;
            }
            if (first==32 && enabled(win) && focused(win)) {
                state.keyboard=state.tracking=true;
                set_capture(c,win->hwnd);
                if (!win->destroying) pushed(true);
            }
            return 0;
        case 0x101:
            if (first==32 && std::exchange(state.keyboard,false)) {
                finish();
                if (!win->destroying && focused(win)) button_action(c,win);
            }
            return 0;
        case 0xf0: return state.check;
        case 0xf1:
            if (const auto old=state.check; state.set_check(win->style,Word(first)), old!=state.check)
                win->invalidate(win->area,false);
            return 0;
        case 0xf2: return state.bits(focused(win));
        case 0xf3: // BM_SETSTATE
            if (const bool value=Word(first)!=0; std::exchange(state.pushed,value)!=value) win->invalidate(win->area,false);
            return 0;
        case 0xf4: // BM_SETSTYLE changes the button type only.
            win->style=(win->style & ~15u) | buttons::kind(Word(first));
            state.check=std::min(state.check,buttons::maximum(win->style));
            if (second) win->invalidate(win->area,false);
            return 0;
        case 0xf5: // BM_CLICK traverses the same subclass chain as a physical click.
            if (enabled(win)) {
                send(c,win,0x201,1);
                if (!win->destroying) send(c,win,0x202);
            }
            return 0;
        case 0x84: // WM_NCHITTEST: what a group box surrounds is not its own
            if (buttons::kind(win->style)==buttons::group) return Va(-1);
            return {};
        case 0x87: return buttons::dialog_code(win->style);
        default: return {};
        }
    }

    // Ask the parent of a control for its colours with WM_CTLCOLOR*.
    controls::Host::Colors control_colors(Call& c, const Hwnd& win, Word message) {
        const Color ground = desktop::color(message == 0x133 || message == 0x134 ? 5 : message == 0x137 ? 0 : 15);
        controls::Host::Colors result{desktop::color(8), ground, ground};
        auto parent = window(win->above());
        if (!parent || parent->destroying) return result;
        const auto dc = acquire(c, win, false);
        const auto brush = send(c, parent, message, dc, win->hwnd);
        const auto it = dcs.find(dc);
        if (it == dcs.end()) return result;
        if (brush) {
            result.ink = it->second.ink;
            result.paper = it->second.background;
            if (brush == gdi::stock + 18) result.ground = it->second.drawing.brush_color;
            else if (brush <= desktop::color_count) result.ground = desktop::color(unsigned(brush - 1));
            else if (brush >= desktop::brush_base && brush < desktop::brush_base + desktop::color_count)
                result.ground = desktop::color(unsigned(brush - desktop::brush_base));
            else if (auto color = brushes.find(brush); color != brushes.end() && brush != gdi::stock + 5)
                result.ground = color->second;
        }
        dcs.erase(it);
        return result;
    }

    // The window side of the classes in controls.cpp.
    struct ControlHost final : controls::Host {
        Impl& g;
        const Hwnd win;
        ControlHost(Impl& gui, Call& call, const Hwnd& window) : Host(call, window->hwnd), g(gui), win(window) {}

        bool gone() const override { return win->destroying; }
        Va id() const override { return is_child(win->style) ? win->menu : 0; }
        Word style() const override { return win->style; }
        Rect area() const override { return win->area; }
        bool enabled() override { return g.enabled(win); }
        bool focused() override {
            for (auto w = g.window(g.input_of(win).focus); w; w = g.window(w->parent)) if (w == win) return true;
            return false;
        }
        Va instance() const override { return win->instance; }
        offscreen::Surface& canvas() override { return *win->surface; }
        offscreen::Style font() override {
            return g.fonts.contains(win->control_font) ? gdi::style(g.fonts.at(win->control_font)) : offscreen::Style{};
        }
        Va font_handle() override { return win->control_font; }
        int line_height() override { return g.line_height(win); }
        bool held(Word key) override { return g.keyboard.keys[key & 0xff] & 128; }
        Colors colors(Word message) override { return g.control_colors(c, win, message); }

        Va notify(int code, void* record, std::size_t bytes) override {
            auto parent = g.window(win->above());
            if (!parent || parent->destroying) return 0;
            struct Header { Va hwnd, id; int code; Word pad; } header{win->hwnd, win->menu, code, 0};
            Scratch page(c.memory, sizeof header + bytes);
            c.memory.write(page.address, header);
            if (bytes) c.memory.write(page.address + sizeof header, record, bytes);
            const auto result = g.send(c, parent, 0x4e, win->menu, page.address);
            if (bytes) c.memory.read(page.address + sizeof header, record, bytes);
            return result;
        }
        void command(Word code) override { g.notify(c, win, code); }
        bool has_parent() override { return bool(g.window(win->above())); }
        Va parent(Word message, Va w, Va l) override {
            auto target = g.window(win->above());
            return target && !target->destroying ? g.send(c, target, message, w, l) : 0;
        }
        Va send(Va to, Word message, Va w, Va l) override {
            auto target = g.window(to);
            return target && !target->destroying ? g.send(c, target, message, w, l) : 0;
        }
        Va create(std::u16string_view klass, Word style, Word extended, Rect at, Va id, std::u16string_view title,
                  Va param, bool on_desktop) override {
            g.common_controls |= 0xffff; // comctl32 is in use
            Constructing building(g.constructing);
            const std::u16string name(klass), text(title);
            Scratch page(c.memory, 2 * (name.size() + text.size() + 2));
            c.memory.write(page.address, name.c_str(), 2 * (name.size() + 1));
            const auto label = page.address + 2 * (name.size() + 1);
            c.memory.write(label, text.c_str(), 2 * (text.size() + 1));
            return g.create_window(c, CreateInfo{param, win->instance, id, on_desktop ? desktop::window : win->hwnd, at.bottom - at.top, at.right - at.left,
                                                 at.top, at.left, style, 0, label, page.address, extended});
        }
        void place(Va child, Rect at) override {
            auto target = g.window(child);
            if (!target || target->destroying) return;
            if (auto parent = g.window(target->parent)) {
                const auto base = g.screen_rect(parent);
                at = shifted(at, -base.left, -base.top);
            }
            g.position(c, target, {child, 0, at.left, at.top, at.right - at.left, at.bottom - at.top, 0x14}); // NOZORDER | NOACTIVATE
        }
        void popup(Va window, Rect at) override {
            if (auto target = g.window(window)) // HWND_TOPMOST, SWP_NOACTIVATE | SWP_SHOWWINDOW
                g.position(c, target, {window, Va(-1), at.left, at.top, at.right - at.left, at.bottom - at.top, 0x50});
        }
        Rect screen() const override { return g.screen_bounds(); }
        void resize(int width, int height) override {
            const auto& outer = win->outer;
            g.position(c, win, {win->hwnd, 0, 0, 0, outer.right - outer.left - win->area.right + width,
                                outer.bottom - outer.top - win->area.bottom + height, 0x16});
        }
        void adopt(Va child) override {
            if (auto target = g.window(child); target && target->parent != win->hwnd) g.reparent(c, target, win->hwnd);
        }
        void show(Va window, bool visible) override {
            if (auto target = g.window(window)) g.display(c, target, visible ? 8 : 0); // SW_SHOWNA, SW_HIDE
        }
        void destroy(Va window) override {
            if (auto target = g.window(window)) g.remove(c, target);
        }
        Rect on_screen(Va window) override {
            auto target = g.window(window);
            return target ? g.screen_rect(target) : Rect{};
        }
        std::u16string text(Va window) override {
            auto target = g.window(window);
            if (!target) return {};
            if (target == win) return win->title;
            const auto length = std::min<Va>(g.send(c, target, text_length), 1 << 16);
            Scratch page(c.memory, 2 * (length + 1));
            const auto n = std::min(g.send(c, target, get_text, length + 1, page.address), length);
            std::u16string result(n, 0);
            if (n) c.memory.read(page.address, result.data(), 2 * n);
            return result;
        }
        void set_text(Va window, std::u16string_view text) override {
            auto target = g.window(window);
            if (!target) return;
            const std::u16string copy(text);
            Scratch page(c.memory, 2 * (copy.size() + 1));
            c.memory.write(page.address, copy.c_str(), 2 * (copy.size() + 1));
            g.send(c, target, 0x0c, 0, page.address);
        }
        void invalidate() override { if (!win->destroying) win->invalidate(win->area, false); }
        void update() override { if (!win->destroying) g.update(c, win, true); }
        void focus(Va window) override { g.set_focus(c, window); }
        void capture(bool on, Va window) override {
            const auto target = window ? g.window(window) : win;
            if (!target) return;
            if (on) g.set_capture(c, target->hwnd);
            else if (g.captured(target)) g.set_capture(c, 0);
        }
        void timer(Va id, Word interval) override {
            g.timers.kill(win->hwnd, id, win->thread_id);
            if (interval) g.timers.set(win->hwnd, id, interval, 0, win->thread_id);
        }
        void cursor(Word id) override {
            const auto shape = g.toolbar_image(c, "LoadCursorW", {0, id});
            g.toolbar_image(c, "SetCursor", {shape});
        }
        Va open_dc(const Rect* part) override {
            const auto id = g.acquire(c, win, false);
            auto& dc = g.dcs.at(id);
            if (part) dc.select(regions::rectangle(*part));
            if (g.fonts.contains(win->control_font)) dc.font = win->control_font;
            return id;
        }
        void close_dc(Va dc) override { g.dcs.erase(dc); }
        Va service(std::string_view name, std::initializer_list<Va> args) override {
            if (name != "LoadStringW") return g.nested(name, c, args);
            if (!g.resources) return 0;
            Call query(c.memory, {args.begin(), args.size()});
            return g.resources->dispatch(name, query).value_or(0);
        }
        Va standard_images(Word set) override { return g.bitmaps.toolbar_images(set); }
        std::vector<std::uint8_t> resource(Va module, Va name, std::u16string_view type, bool wide) override {
            if (!g.resources) { c.error(1814); return {}; }
            const std::u16string kind(type);
            Scratch page(c.memory, 512);
            c.memory.write(page.address, kind.c_str(), 2 * (kind.size() + 1));
            if (!wide && name > 0xffff) { // the two names of one call share an encoding
                const auto text = acp::decode(c.narrow(name, 127));
                c.memory.write(page.address + 256, text.c_str(), 2 * (text.size() + 1));
                name = page.address + 256;
            }
            auto api = [&](std::string_view operation, std::initializer_list<Va> args) {
                Call request(c.memory, {args.begin(), args.size()});
                const auto value = g.resources->dispatch(operation, request).value();
                if (!value) c.error(request.error() ? request.error() : 1814);
                return value;
            };
            const auto token = api("FindResourceW", {module, name, page.address});
            if (!token) return {};
            const auto size = api("SizeofResource", {module, token}), loaded = api("LoadResource", {module, token});
            const auto data = loaded ? api("LockResource", {loaded}) : 0;
            if (!data || !size || size > 64u << 20) return {};
            std::vector<std::uint8_t> bytes(size);
            c.memory.read(data, bytes.data(), size);
            return bytes;
        }
        std::vector<std::uint8_t> file(std::u16string_view path) override {
            if (!g.files) return {};
            try {
                const auto source = g.files->open(path, 0x80000000, 1, 3); // GENERIC_READ, share read, OPEN_EXISTING
                std::vector<std::uint8_t> bytes(std::min<std::uint64_t>(source->size(), 64u << 20));
                bytes.resize(source->read_at(bytes.data(), bytes.size(), 0));
                return bytes;
            } catch (const FileError& e) { c.error(e.code); return {}; }
        }
        Va keep(const void* data, std::size_t bytes) override {
            win->kept.reset();
            win->kept = std::make_unique<Staging>(c.memory, bytes);
            if (data) c.memory.write(win->kept->address, data, bytes);
            return win->kept->address;
        }
    };

    // What a control may take from its child windows (Control::child_input).
    static bool control_input(Word id) {
        return id == 0x21 || id == 0x87 || (id >= 0x100 && id <= 0x106) || (id >= 0x200 && id <= 0x20e);
    }
    int line_height(const Hwnd& win) {
        const auto font = fonts.find(win->control_font);
        const auto m = offscreen::metrics(font == fonts.end() ? offscreen::Style{} : gdi::style(font->second));
        return m.ascent + m.descent;
    }

    std::optional<Va> custom_control(Call& c, const Hwnd& win, Word id, Va first, Va second) {
        ControlHost host(*this, c, win);
        const auto control = win->custom.get();
        if (id == paint) {
            win->dirty.clear();
            win->erase = false;
            control->draw(host);
            ++stats.paints;
            return 0;
        }
        if (id >= 0x200 && id <= 0x20d && !enabled(win)) return 0;
        return control->message(host, id, first, second);
    }

    void layout_combo(Call& c,const Hwnd& outer) {
        auto& model=*outer->combo;
        auto inner=window(model.inner);
        if (!inner || inner->destroying || outer->destroying) return;
        auto fit=[&](const Hwnd& child,int x,int y,int width,int height) {
            if (!child || child->destroying) return;
            Rect area{x,y,x+width,y+height};
            if (area!=child->outer) position(c,child,{child->hwnd,0,x,y,width,height,0x14});
        };
        auto area=outer->area;
        if (inner!=outer) fit(inner,0,0,area.right,area.bottom);
        int start=2;
        if (!(model.extended&3)) {
            if (auto pic=bitmaps.item_size(model.images,0)) start+=pic->width+5;
        }
        if (!inner->destroying)
            fit(window(model.edit),start,1,std::max(0,area.right-start-19),std::max(0,area.bottom-2));
    }

    std::optional<Va> combo_control(Call& c,const Hwnd& win,Word id,Va first,Va second) {
        auto& model=*win->combo;
        auto outer=window(model.outer);
        if (!outer) return {};
        auto edit=window(model.edit);
        if (id==create) {
            if (model.enhanced && win==outer) {
                auto child=create_window(c,CreateInfo{0,win->instance,0,win->hwnd,
                    win->area.bottom,win->area.right,0,0,child_style|visible|(model.style&0xffff),0,0,0x85,0});
                if (!child) return Va(-1);
            } else if (model.editable()) {
                model.edit=create_window(c,CreateInfo{0,win->instance,0,win->hwnd,
                    std::max(0,win->area.bottom-2),std::max(0,win->area.right-21),1,2,
                    child_style|visible|0x80,0,0,0x81,0});
                edit=window(model.edit);
                if (!edit || !edit->edit) return Va(-1);
                edit->edit->reset(model.field->text);
            }
            return 0;
        }
        if (id==size && win==outer) layout_combo(c,outer);
        if (id==0x164) { // CB_GETCOMBOBOXINFO
            if (!second || c.memory.read<Word>(second)!=64) return Va(0);
            const int right=win->area.right, bottom=std::min(win->area.bottom,model.field_height);
            const bool simple=(model.style&3)==1;
            const Rect item{2,1,std::max(2,right-(simple ? 2 : 21)),std::max(1,bottom-1)};
            const Rect button=simple ? Rect{} : Rect{std::max(0,right-19),1,std::max(0,right-1),std::max(1,bottom-1)};
            c.memory.write(second+4,item);
            c.memory.write(second+20,button);
            c.memory.write<Word>(second+36,simple ? 0x8000 : (model.dropped ? 8 : 0)); // INVISIBLE, PRESSED
            c.memory.write<Va>(second+40,win->hwnd);
            c.memory.write<Va>(second+48,model.editable() ? model.edit : win->hwnd);
            c.memory.write<Va>(second+56,0); // the drop-down list is drawn by the combo itself
            return Va(1);
        }
        if (id==paint) {
            model.draw(*win->surface,win->area,bitmaps);
            win->dirty.clear();
            win->erase=false;
            ++stats.paints;
            return 0;
        }
        if (id==command && edit && second==edit->hwnd) {
            switch (Word(first)>>16) {
            case 0x100: notify(c,outer,3); break; // EN_SETFOCUS -> CBN_SETFOCUS
            case 0x200: notify(c,outer,4); break;
            case 0x300:
                model.field->text=outer->title=edit->edit->state.text;
                model.modified=edit->edit->state.modified;
                model.selected=-1;
                notify(c,outer,5); // CBN_EDITCHANGE
                break;
            case 0x400: notify(c,outer,6); break;
            }
            return 0;
        }
        if (edit) {
            if (id==get_text || id==text_length || id==set_text || id==0x102)
                return send(c,edit,id,first,second);
            if (id==0x140) return send(c,edit,0xb0,first,second); // CB_GETEDITSEL
            if (id==0x141) return send(c,edit,0xc5,first,0); // CB_LIMITTEXT
            if (id==0x142) {
                send(c,edit,0xb1,Va(std::int16_t(second)),Va(std::int16_t(second>>16)));
                return 0;
            }
        }
        std::optional<Scratch> page;
        controls::Combo::Host host{c,outer->menu,outer->destroying,
            [&](Va bytes) {
                if (!page || page->length<bytes) page.emplace(c.memory,bytes);
                return page->address;
            },
            [&](Va address)->Va {
                if (auto parent=window(outer->above()); parent && !parent->destroying)
                    return send(c,parent,0x4e,outer->menu,address);
                return 0;
            },
            [&](Word code){ notify(c,outer,code); },
            [&](const std::u16string& text,bool select) {
                outer->title=text;
                if (auto combo=window(model.inner)) combo->title=text;
                if (edit && !edit->destroying) {
                    edit->edit->reset(text);
                    if (select) edit->edit->select(0,-1);
                    edit->invalidate(edit->area,true);
                }
            }};
        auto result=model.message(host,id,first,second);
        if (model.dirty && !outer->destroying) {
            model.dirty=false;
            outer->invalidate(outer->area,true);
            if (auto inner=window(model.inner)) inner->invalidate(inner->area,true);
            if (id==0x402 || id==0x408 || id==0x40e) layout_combo(c,outer);
        }
        return result;
    }

    Va toolbar_image(Call& c, std::string_view name, std::initializer_list<Va> arguments) {
        Call operation(c.memory,{arguments.begin(),arguments.size()});
        auto result = bitmaps.dispatch(name,operation,{}).value();
        if (operation.error()) c.error(operation.error());
        return result;
    }

    // ImageList_LoadImage(module, name, width, grow, mask colour, type, flags):
    // an image list from a bitmap that holds the pictures side by side.
    Va load_image_list(Call& c, bool ansi) {
        const int width = int(c.arg(2));
        auto name = c.arg(1);
        std::optional<Scratch> wide;
        if (ansi && name > 0xffff) {
            const auto text = acp::decode(c.narrow(name));
            wide.emplace(c.memory, 2 * (text.size() + 1));
            c.memory.write(wide->address, text.c_str(), 2 * (text.size() + 1));
            name = wide->address;
        }
        const auto bitmap = nested("LoadImageW", c, {c.arg(0), name, c.arg(5), 0, 0, c.arg(6)});
        if (!bitmap) return 0;
        Scratch page(c.memory, 32); // BITMAP
        Va list{};
        if (nested("GetObjectW", c, {bitmap, 32, page.address})) {
            const int total = c.memory.read<int>(page.address + 4), height = c.memory.read<int>(page.address + 8);
            const int each = width > 0 ? width : height;
            const Word mask = Word(c.arg(4));
            const bool masked = mask != 0xffffffff; // CLR_NONE
            list = nested("ImageList_Create", c, {Va(each), Va(height), masked ? 0x21u : 0x20u, Va(total / each), Va(std::max(int(c.arg(3)), 0))});
            if (list && nested(masked ? "ImageList_AddMasked" : "ImageList_Add", c, {list, bitmap, masked ? mask : 0}) == Va(-1)) {
                nested("ImageList_Destroy", c, {list});
                list = 0;
            }
        }
        nested("DeleteObject", c, {bitmap});
        return list;
    }

    // CreateToolbarEx. The button size stands for the size of the pictures
    // when it is given; a negative side means the default.
    Va create_toolbar(Call& c) {
        const auto parent = window(c.arg(0));
        if (!parent || parent->destroying) return fail(c, 1400);
        const int images = int(c.arg(3)), count = int(c.arg(7));
        int width = int(c.arg(8)), height = int(c.arg(9));
        const int dx = int(c.arg(10)), dy = int(c.arg(11));
        if (Word(c.arg(12)) != 32 || images < 0 || images > 65535 || count < 0 || count > 65535 || (count && !c.arg(6)) ||
            std::max({width, height, dx, dy}) > 8192) return fail(c, 87);
        if (!width) {
            width = dx;
            height = dx ? dy : 0;
        } else {
            if (width < 0) width = dx;
            if (height <= 0) height = dy;
        }
        if (width <= 0) width = 16;
        if (height <= 0) height = 16;
        common_controls |= 4;
        const auto hwnd = create_window(c, CreateInfo{0, parent->instance, Word(c.arg(2)), parent->hwnd, 0, 0, 0, 0,
                                                      Word(c.arg(1)) | child_style, 0, 0, 0x91, 0});
        auto win = window(hwnd);
        if (!win) return 0;
        auto ask = [&](Word id, Va first, Va second) { return win->destroying ? 0 : send(c, win, id, first, second); };
        ask(0x41e, 32, 0); // TB_BUTTONSTRUCTSIZE
        ask(0x420, 0, Va(Word(width) | Word(height) << 16)); // TB_SETBITMAPSIZE
        if (images || c.arg(4) == Va(-1)) {
            Scratch bitmap(c.memory, 16);
            c.memory.write(bitmap.address, std::array<Va, 2>{c.arg(4), Word(c.arg(4)) == ~Word{} || c.arg(4) ? Word(c.arg(5)) : c.arg(5)});
            if (ask(0x413, images, bitmap.address) == Va(-1)) { // TB_ADDBITMAP
                if (!win->destroying) remove(c, win);
                return fail(c, 1814);
            }
        }
        if (count) ask(0x444, count, c.arg(6)); // TB_ADDBUTTONSW
        return win->destroying ? 0 : hwnd;
    }

    void reflow(Call& c,const Hwnd& win) {
        auto& bar = *win->rebar;
        if (bar.laying_out || win->destroying) return;
        bar.laying_out = true;
        struct Reset { bool& value; ~Reset(){ value=false; } } reset{bar.laying_out};
        struct ChildSize { lists::Notification hdr; Word index, id; Rect child, band; };
        static_assert(sizeof(ChildSize)==64);
        Scratch page(c.memory);
        // A child resize callback can insert or delete another band. Restart
        // from the latest layout without retaining a reference to any band.
        for (int pass=0; pass<32 && bar.changed && !win->destroying; ++pass) {
            auto old = bar.height;
            auto placements = bar.layout(*win->surface,win->area.right,bitmaps);
            win->invalidate(win->area,true);
            for (auto item : placements) {
                if (bar.changed || win->destroying) break;
                auto child = window(item.child);
                if (!child || child->destroying) continue;
                if (child->parent != win->hwnd) {
                    reparent(c,child,win->hwnd);
                    if (child->parent != win->hwnd) continue;
                }
                show(c,child,item.show);
                if (!item.show || child->destroying || win->destroying || bar.changed) continue;
                auto area = item.content;
                if (auto parent=window(bar.target); parent && !parent->destroying) {
                    c.memory.write(page.address,ChildSize{{win->hwnd,win->menu,-839,0},
                                   item.index,item.id,area,item.bounds});
                    send(c,parent,0x4e,win->menu,page.address);
                    area = c.memory.read<ChildSize>(page.address).child;
                }
                if (child->destroying || child->parent!=win->hwnd || win->destroying || bar.changed ||
                    area==child->outer || area.empty()) continue;
                auto dx=std::int64_t(area.right)-area.left,dy=std::int64_t(area.bottom)-area.top;
                if (dx<=8192 && dy<=8192)
                    position(c,child,{child->hwnd,0,area.left,area.top,int(dx),int(dy),0x14});
            }
            if (old!=bar.height && !win->destroying) {
                if (auto parent=window(bar.target); parent && !parent->destroying) {
                    c.memory.write(page.address,lists::Notification{win->hwnd,win->menu,-831,0});
                    send(c,parent,0x4e,win->menu,page.address);
                }
            }
        }
    }

    std::optional<Va> rebar_control(Call& c,const Hwnd& win,Word id,Va first,Va second) {
        auto& bar=*win->rebar;
        if (id==0x4e || id==command || id==0x2e || id==0x2f) {
            auto parent=window(bar.target);
            if (parent && !parent->destroying && parent!=win) return send(c,parent,id,first,second);
            return 0;
        }
        if (id==paint) {
            bar.draw(*win->surface,win->area,bitmaps);
            win->dirty.clear();
            win->erase=false;
            ++stats.paints;
            return 0;
        }
        if (id==size) bar.changed=true;
        auto result=bar.message(c,id,first,second,[&](Va hwnd) {
            auto child=window(hwnd);
            if (!child || child->destroying) return false;
            for (auto w=win; w; w=window(w->parent)) if (w==child) return false;
            return true;
        });
        if (bar.changed) reflow(c,win);
        return result;
    }

    std::optional<Va> list_box_control(Call& c,const Hwnd& win,Word id,Va first,Va second) {
        auto& box=*win->list_box;
        // The list of a combo box reports to it, and its owner messages name
        // the combo box and go to the parent of that.
        const auto combo=window(win->combo_owner);
        if (combo && combo->custom && !combo->destroying && control_input(id)) {
            ControlHost host(*this,c,combo);
            if (auto result=combo->custom->child_input(host,win->hwnd,id,first,second)) return result;
            if (win->destroying) return 0;
        }
        if (id==0x201 || id==0x203) {
            if (!enabled(win)) return 0;
            if (!combo) set_focus(c,win->hwnd);
            else notify(c,combo,win,4); // LBN_SETFOCUS
            if (win->destroying) return 0;
        }
        unsigned mods=(keyboard.keys[16]&128 ? 4u : 0u) | (keyboard.keys[17]&128 ? 8u : 0u);
        const auto& face=combo ? combo : win;
        controls::ListBox::Host host{c,face->hwnd,Word(face->menu),win->destroying,win->area,
            focused(win),mods,[&](Word code){
                if (combo) notify(c,combo,win,code);
                else notify(c,win,code);
            },
            [&](Word msg,void* record,std::size_t length) -> Va {
                auto parent=window(face->above());
                if (!parent || (parent->destroying && msg!=0x2d)) return 0;
                *static_cast<Word*>(record)=combo ? 3 : 2; // ODT_COMBOBOX, ODT_LISTBOX
                Scratch page(c.memory,length);
                Va dc{};
                if (msg==0x2b) {
                    auto& draw=*static_cast<controls::ListBox::Draw*>(record);
                    dc=draw.dc=acquire(c,win,false);
                    dcs.at(dc).select(regions::rectangle(draw.area));
                }
                c.memory.write(page.address,record,length);
                auto result=send(c,parent,msg,Word(face->menu),page.address);
                if (dc) dcs.erase(dc);
                if (msg==0x2c) c.memory.read(page.address,record,length);
                return result;
            }};
        if (id==paint) {
            auto font=fonts.contains(win->control_font) ? gdi::style(fonts.at(win->control_font)) :
                      offscreen::Style{};
            win->dirty.clear();
            win->erase=false;
            const auto colors=control_colors(c,win,0x134); // WM_CTLCOLORLISTBOX
            if (win->destroying) return 0;
            box.draw(host,*win->surface,font,colors.ink,colors.paper,colors.ground);
            ++stats.paints;
            return 0;
        }
        if (id==0x30 && !box.owner_draw()) box.height=line_height(win);
        std::optional<Va> result;
        if ((id==0x100 || id==0x102) && (box.style&0x400)) { // LBS_WANTKEYBOARDINPUT
            if (auto parent=window(win->above())) {
                auto generation=box.revision;
                auto key=std::uint16_t(first) | (Word(box.caret)<<16);
                auto target=int(send(c,parent,id==0x100 ? 0x2e : 0x2f,key,win->hwnd));
                if (win->destroying || generation!=box.revision) return 0;
                if (target>=0) box.user_select(host,target,mods,id==0x102 || first==32);
                if (target!=-1 || id==0x102) result=0;
            }
        }
        if (!result) result=box.message(host,id,first,second);
        if (!win->destroying && std::exchange(box.dirty,false)) win->invalidate(win->area,false);
        return result;
    }

    using Label = lists::View::Label;

    Va label_notice(Call& c,const Hwnd& win,const Label& label,int index,
                    int code,const std::u16string* text) {
        auto parent=window(win->above());
        if (!parent || parent->destroying || win->destroying) return 0;
        bool wide=win->list->unicode;
        const auto capacity=text ? (wide ? text->size() : utf8(*text).size())+1 : 0;
        Scratch temp(c.memory,sizeof(lists::Display)+capacity*(wide ? 2 : 1));
        lists::Display n{{win->hwnd,win->menu,code,0},{}};
        n.item.index=index;
        n.item.mask=1|4;
        n.item.data=label.row ? label.row->data : 0;
        if (text) {
            n.item.text=temp.address+sizeof(n);
            n.item.capacity=int(capacity);
            lists::copy_text(c,n.item.text,int(capacity),*text,wide);
        }
        c.memory.write(temp.address,n);
        return send(c,parent,0x4e,win->menu,temp.address);
    }

    void close_label(Call& c,const Hwnd& win,const std::shared_ptr<Label>& active) {
        auto& view=*win->list;
        if (view.label==active) view.label.reset();
        auto editor=window(active->hwnd);
        if (editor && focused(editor) && !win->destroying) set_focus(c,win->hwnd);
        if (editor && !editor->destroying) remove(c,editor);
        if (!win->destroying) win->invalidate(win->area,false);
    }

    void finish_label(Call& c,const Hwnd& win,bool cancel) {
        auto& view=*win->list;
        auto active=view.label;
        if (!active || active->ending) return;
        active->ending=true;
        auto editor=window(active->hwnd);
        int i=view.editing(*active);
        // Keep a copy across WM_NOTIFY. A parent can recursively end the edit,
        // delete or reorder the item, or even destroy the entire control.
        auto text=editor && editor->edit ? editor->edit->state.text : active->original;
        bool changed=!cancel && i>=0 && text!=active->original;
        bool accept=label_notice(c,win,*active,i>=0 ? i : active->index,
                                 view.unicode ? -176 : -106,changed ? &text : nullptr);
        if (changed && accept && !win->destroying && view.label==active &&
            (i=view.editing(*active))>=0) {
            if (view.owner || active->row->cells[0].callback)
                label_notice(c,win,*active,i,view.unicode ? -178 : -151,&text); // LVN_SETDISPINFO
            else active->row->cells[0].text=std::move(text);
        }
        close_label(c,win,active);
    }

    Va start_label(Call& c,const Hwnd& win,lists::Host& host,int index) {
        auto& view=*win->list;
        if (index==-1) { finish_label(c,win,true); return 0; }
        if (view.label || !(win->style&0x200) || !view.valid(index) ||
            !focused(win) || win->destroying) return 0;
        lists::View::Cell cell;
        auto generation=view.revision;
        if (!view.cell(host,index,0,1,cell,32768) || view.revision!=generation ||
            view.label || win->destroying || !view.ensure(host,index)) return 0;
        auto r=view.part(host,index,0,2);
        auto width=std::clamp(r.right-r.left,1,std::max(1,win->area.right));
        auto editor=window(create_window(c,CreateInfo{0,win->instance,0,win->hwnd,
            r.bottom-r.top,width,r.top,r.left,child_style|0x80,0,0,0x81,0}));
        if (!editor) return 0;
        if (!editor->edit || win->destroying || view.revision!=generation || view.label) {
            remove(c,editor);
            return 0;
        }
        editor->control_font=win->control_font;
        editor->edit->reset(cell.text);
        editor->edit->select(0,-1);
        auto active=std::make_shared<Label>(Label{editor->hwnd,index,generation,
            view.owner ? nullptr : view.rows[index],std::move(cell.text)});
        // LVM_GETEDITCONTROL is valid inside LVN_BEGINLABELEDIT, but the
        // editor does not become visible or receive focus until approval.
        view.label=active;
        auto veto=label_notice(c,win,*active,index,view.unicode ? -175 : -105,&active->original);
        if (veto || win->destroying || editor->destroying || view.label!=active ||
            view.editing(*active)<0) {
            close_label(c,win,active);
            return 0;
        }
        show(c,editor,true);
        if (!editor->destroying && view.label==active) set_focus(c,editor->hwnd);
        return view.label==active && !editor->destroying ? editor->hwnd : 0;
    }

    std::optional<Va> list_control(Call& c, const Hwnd& win, Word id, Va first, Va second) {
        auto style = fonts.contains(win->control_font) ? gdi::style(fonts.at(win->control_font)) :
                     offscreen::Style{};
        std::optional<Scratch> page;
        auto make_host=[&]() {
            return lists::Host{c,win->hwnd,win->menu,win->destroying,
                [&](Va bytes) {
                    if (!page || page->length < bytes) page.emplace(c.memory,bytes);
                    return page->address;
                },
                [&](Va record) -> Va {
                    if (auto parent = window(win->above()); parent && !parent->destroying)
                        return send(c,parent,0x4e,win->menu,record);
                    return 0;
                },*win->surface,bitmaps,win->area,style};
        };
        std::optional<Va> result;
        if (win->tree) {
            if (id==0x201 || id==0x203) {
                if (!enabled(win)) return 0;
                set_focus(c,win->hwnd);
                if (win->destroying) return 0;
            }
            auto host=make_host();
            auto& view=*win->tree;
            if (id==paint) {
                win->dirty.clear();
                win->erase=false;
                view.draw(host);
                ++stats.paints;
                return 0;
            }
            result=view.message(host,id,first,second);
            if (std::exchange(view.dirty,false) && !win->destroying) win->invalidate(win->area,false);
            return result;
        }
        auto& header = win->list ? *win->list->header : *win->header;
        if (win->list) {
            auto& view = *win->list;
            if (id == create && view.view == 1) {
                Word flags = child_style | (view.header_height() ? visible : 0);
                auto child = create_window(c, CreateInfo{0,win->instance,0,win->hwnd,lists::Header::height,
                    win->area.right,0,0,flags,0,0,0x95,0});
                return child ? 0 : Va(-1);
            }
            if (id == size) {
                if (auto child = window(header.hwnd); child && child->area.right != win->area.right)
                    position(c, child, {child->hwnd,0,0,0,win->area.right,lists::Header::height,0x16});
            }
            auto host=make_host();
            if (id == 0x100) {
                if (keyboard.keys[18]&128) host.modifiers|=1; // LVKF_ALT
                if (keyboard.keys[17]&128) host.modifiers|=2;
                if (keyboard.keys[16]&128) host.modifiers|=4;
            }
            if (id>=0x201 && id<=0x206) {
                if (!enabled(win)) return 0;
                if (keyboard.keys[18]&128) host.modifiers|=1;
                if (id==0x201 || id==0x204 || id==0x203 || id==0x206) {
                    set_focus(c,win->hwnd);
                    if (win->destroying) return 0;
                    if (id==0x201 || id==0x204) set_capture(c,win->hwnd);
                    if (win->destroying) return 0;
                }
            }
            if (id==0x1018) return view.label ? view.label->hwnd : 0; // LVM_GETEDITCONTROL
            if (id==0x1017 || id==0x1076) return start_label(c,win,host,int(first));
            if (id==0x10b3 || id==0x1f) finish_label(c,win,true);
            if (id==0x10b3) return 0; // LVM_CANCELEDITLABEL
            if (id == paint) view.draw(host);
            else result = view.message(host,id,first,second);
            if (view.label && view.editing(*view.label)<0) finish_label(c,win,true);
            if ((id==0x202 || id==0x205 || id==0x1f) && captured(win)) set_capture(c,0);
            if (view.dirty) {
                view.top = std::min(view.top, std::max(0,view.count()-1));
                win->invalidate(win->area,false);
                view.dirty = false;
            }
        } else {
            if (id == paint) header.draw(*win->surface,win->area,style);
            else result = header.message(c,id,first,second,win->area);
        }
        if (header.changed) {
            auto list = win->list ? win : window(win->parent);
            if (list && list->list) list->invalidate(list->area,false);
            if (auto child = window(header.hwnd)) child->invalidate(child->area,false);
            header.changed = false;
        }
        if (id == paint) {
            win->dirty.clear();
            win->erase = false;
            ++stats.paints;
            return 0;
        }
        return result;
    }

    // WM_MOUSEWHEEL and WM_VSCROLL for the lists that scroll by rows.
    void scroll_rows(Call& c, const Hwnd& win, Word id, Va first) {
        int top{}, rows{}, height{};
        if (win->list_box) {
            top = int(send(c, win, 0x18e));                    // LB_GETTOPINDEX
            rows = int(send(c, win, 0x18b));                   // LB_GETCOUNT
            height = int(send(c, win, 0x1a1, Va(top)));        // LB_GETITEMHEIGHT
        } else if (win->tree) {
            win->tree->layout();
            top = win->tree->top;
            rows = int(win->tree->visible.size());
            height = win->tree->height;
        } else {
            top = win->list->top;
            rows = win->list->count();
        }
        if (win->destroying) return;
        const int page = std::max(1, win->list ? int(send(c, win, 0x1028)) : height > 0 ? win->area.bottom / height : 1); // LVM_GETCOUNTPERPAGE
        int next = top;
        if (id == 0x20a) next -= int(std::int16_t(first >> 16)) * 3 / 120;
        else switch (first & 0xffff) {
        case 0: --next; break;
        case 1: ++next; break;
        case 2: next -= page; break;
        case 3: next += page; break;
        case 4: case 5: next = int((first >> 16) & 0xffff); break; // SB_THUMBPOSITION, SB_THUMBTRACK
        case 6: next = 0; break;
        case 7: next = rows; break;
        default: break;
        }
        next = std::clamp(next, 0, std::max(0, rows - page));
        if (next == top || win->destroying) return;
        if (win->list_box) { send(c, win, 0x197, Va(next)); return; } // LB_SETTOPINDEX
        (win->list ? win->list->top : win->tree->top) = next;
        win->invalidate(win->area, false);
    }

    Va system_control(Call& c, const Hwnd& win, Word id, Va first, Va second) {
        if (win->dialog) return dialog_proc(c, win, id, first, second);
        if (win->mdi) return mdi_message(c, win, id, first, second);
        if (win->rich) return rich_message(c, win, id, first, second);
        if (id == 0x30) win->control_font = first; // WM_SETFONT
        if (id == 0xb) { // WM_SETREDRAW
            const bool changed = std::exchange(win->frozen, !Word(first)) != win->frozen;
            if (!changed) return 0;
            for (auto& [key, dc] : dcs) refresh_lock(dc);
            win->deferred_paint = {};
            if (!win->frozen) win->invalidate(win->area, true);
            return 0;
        }
        if ((id == 0x20a || id == 0x115) && (win->list || win->tree || win->list_box)) {
            scroll_rows(c, win, id, first);
            return 0;
        }
        if (id == 0x18d && win->list_box) return list_directory(c, win, Word(first), second); // LB_DIR
        if (win->custom) {
            if (auto result = custom_control(c, win, id, first, second)) return *result;
            if (win->destroying && id != destroy && id != nc_destroy) return 0;
        }
        if (id == 0x30) {
            if (second) win->invalidate(win->area, true);
            return 0;
        }
        if (id == 0x31) return win->control_font;
        if (win->edit) return edit_message(c, win, id, first, second);
        if (win->control==0x80) {
            ControlHost host(*this, c, win);
            if (id == paint || id == 0x318) { // WM_PRINTCLIENT
                if (id == paint) {
                    win->dirty.clear();
                    win->erase = false;
                    ++stats.paints;
                }
                const auto dc = id == paint ? host.open_dc(nullptr) : first;
                win->face().paint(host, win->button, dc, id == paint);
                if (id == paint) {
                    host.close_dc(dc);
                    if (!win->destroying) win->surface->present();
                }
                return 0;
            }
            if (auto result = win->face().message(host, id, first, second)) return *result;
            if (win->destroying && id != nc_destroy) return 0;
            if (auto result=button_message(c,win,id,first,second)) return *result;
        }
        if (win->tips) {
            if (id == paint) {
                win->tips->draw(*win->surface, win->area);
                win->dirty.clear();
                win->erase = false;
                ++stats.paints;
                return 0;
            }
            auto result = win->tips->message(c, id, first, second, *win->surface);
            if (result) {
                if (id == 0x411 || id == 0x41d || id == 0x422 || id == 0x439)
                    win->invalidate(win->area, true);
                return *result;
            }
        }
        if (win->progress) {
            auto& bar=*win->progress;
            if (id==paint) {
                win->dirty.clear();
                win->erase=false;
                bar.draw(*win->surface,win->area,win->style);
                ++stats.paints;
                return 0;
            }
            auto result=bar.message(c,timers,win->hwnd,win->style,id,first,second);
            if (std::exchange(bar.dirty,false)) win->invalidate(win->area,false);
            if (result) return *result;
        }
        if (win->updown) {
            auto& spin=*win->updown;
            if (id==paint) {
                win->dirty.clear();
                win->erase=false;
                spin.draw(*win->surface,win->area,win->style);
                ++stats.paints;
                return 0;
            }
            auto result=spin.message(c,id,first,second);
            if (std::exchange(spin.text_changed,false) && (win->style&controls::UpDown::set_buddy_int)) {
                if (auto buddy=window(spin.buddy); buddy && !buddy->destroying) {
                    const auto text=spin.text(win->style);
                    Scratch page(c.memory,2*(text.size()+1));
                    c.memory.write(page.address,text.c_str(),2*(text.size()+1));
                    send(c,buddy,0x0c,0,page.address); // WM_SETTEXT
                }
            }
            if (result) return *result;
        }
        if (win->list_box) {
            if (auto result=list_box_control(c,win,id,first,second)) return *result;
        }
        if (win->combo) {
            if (auto result = combo_control(c,win,id,first,second)) return *result;
        }
        if (win->rebar) {
            if (auto result = rebar_control(c,win,id,first,second)) return *result;
        }
        if (win->list || win->tree || win->header) {
            if (auto result = list_control(c,win,id,first,second)) return *result;
        }
        if (win->status) {
            if (id == paint) {
                win->status->draw(*win->surface, win->area);
                win->dirty.clear();
                win->erase = false;
                ++stats.paints;
                return 0;
            }
            auto result = win->status->message(c, id, first, second, win->area);
            if (result) {
                if (id == 0x401 || id == 0x404 || id == 0x409 || id == 0x40b)
                    win->invalidate(win->area, true);
                return *result;
            }
        }
        return default_proc(c, win, id, first, second);
    }

    // Focus, capture and activation changes notify a window of another
    // input queue without waiting for it: that thread may be blocked on
    // the caller, and Windows never makes them wait across queues.
    Va input_send(Call& c, const Hwnd& win, Word id, Va w = 0, Va l = 0) {
        if (shares_input(c, win)) return send(c, win, id, w, l);
        transfer(c, win, id, w, l, false, Transfer::notify, 0, 0, nullptr);
        return 0;
    }

    Va set_capture(Call& c, Va hwnd) {
        auto next = window(hwnd);
        if (hwnd && (!next || next->destroying)) return fail(c, 1400);
        auto old = std::exchange(input_of(c).capture, hwnd);
        if (old != hwnd)
            if (auto prior = window(old)) input_send(c, prior, 0x215, 0, hwnd); // WM_CAPTURECHANGED
        return old;
    }

    // SetFocus: activates the top-level window first, and moves the focus
    // only within the caller's input queue.
    Va set_focus(Call& c, Va hwnd) {
        const auto next = window(hwnd);
        if (hwnd && (!next || next->destroying)) return fail(c, 1400);
        const auto state = queue_of(c.thread_id()).input;
        const Va before = state->focus; // activation below may move it
        if (next) {
            if (queue_of(next->thread_id).input != state) return fail(c, 5);
            const auto top = activation_root(next);
            if (!top) return fail(c, 87);
            if (state->focus == hwnd) return hwnd;
            if (!next->message_only && state->active != top) {
                if (!foreground) foreground_thread = window(top)->thread_id;
                if (!set_active(c, next->thread_id, top) || next->destroying) return 0;
            }
        }
        focus_to(c, state, hwnd);
        return before;
    }

    Va focus_to(Call& c, const std::shared_ptr<InputState>& state, Va hwnd) {
        const auto old = std::exchange(state->focus, hwnd);
        if (old == hwnd) return old;
        if (auto prior = window(old)) input_send(c, prior, kill_focus, hwnd);
        // WM_KILLFOCUS may synchronously destroy or redirect focus.
        if (auto next = window(hwnd); next && !next->destroying && state->focus == hwnd) input_send(c, next, gain_focus, old);
        return old;
    }

    void notify(Call& c, const Hwnd& win, Word code) {
        auto parent = window(win->above());
        if (parent) send(c, parent, command, (code << 16) | (win->menu & 0xffff), win->hwnd);
    }

    // WM_COMMAND of a combo box's list to the combo box.
    void notify(Call& c, const Hwnd& combo, const Hwnd& list, Word code) {
        if (!combo->destroying) send(c, combo, command, (code << 16) | (list->menu & 0xffff), list->hwnd);
    }

    void render_edit(const Hwnd& win) {
        const auto& edit = *win->edit;
        auto& surface = *win->surface;
        const auto has_focus = focused(win);
        const auto highlight = has_focus || (win->style & 0x100); // ES_NOHIDESEL
        const auto text = std::u16string_view(edit.state.text);
        const int height = std::max(1, surface.measure(u"M").height);
        const std::array clip{win->area};
        surface.fill(win->area, 0xffffff);
        std::size_t offset = 0;
        for (int y = 1; y < win->area.bottom; y += height) {
            const auto next = text.find(u'\n', offset);
            auto line = text.substr(offset, next - offset);
            if (line.ends_with(u'\r')) line.remove_suffix(1);
            auto x_at = [&](std::size_t pos) {
                return 2 + surface.measure(line.substr(0, pos - offset)).width;
            };
            auto start = std::max(offset, edit.start());
            auto end = std::min(offset + line.size(), edit.end());
            if (highlight && start < end)
                surface.fill({x_at(start), y, x_at(end), y + height}, 0xffc080);
            surface.text(clip, 2, y, line, 0, 0xffffff, false);
            if (has_focus && edit.start() == edit.end() && edit.start() >= offset &&
                edit.start() <= offset + line.size()) {
                const auto x = x_at(edit.start());
                surface.fill({x, y, x + 1, y + height}, 0);
            }
            if (next == text.npos || !edit.multiline) break;
            offset = next + 1;
        }
        win->dirty.clear();
        win->erase = false;
        surface.present();
        ++stats.paints;
    }

    void changed(Call& c, const Hwnd& win, bool notification = true) {
        if (notification) notify(c, win, 0x400); // EN_UPDATE, before display
        if (win->destroying) return;
        win->invalidate(win->area, false);
        if (win->style & visible) render_edit(win);
        if (notification) notify(c, win, 0x300); // EN_CHANGE, after display
    }

    // RichEdit controls keep their own model; USER32 supplies the window
    // services through a Host for the duration of one message or COM call.
    void rich_visit(Call& c, const Hwnd& win, const richedit::Control::Visitor& visit) {
        std::vector<std::unique_ptr<Scratch>> pages;
        auto parent = window(win->above());
        richedit::Host host{c, win->hwnd, win->menu, win->style, *win->surface, win->area, focused(win), {}, {}, {}, {}, {}, {}, {}};
        if (parent) host.parent = [&, parent](std::uint32_t message, Va w, Va l) -> Va {
            return parent->destroying ? 0 : send(c, parent, message, w, l);
        };
        host.scratch = [&](Va bytes) { return pages.emplace_back(std::make_unique<Scratch>(c.memory, bytes))->address; };
        host.font = [this](Va handle) { return rich_font(handle); };
        host.focus = [&] { if (!focused(win)) set_focus(c, win->hwnd); };
        host.capture = [&](bool on) { set_capture(c, on ? win->hwnd : 0); };
        host.pressed = [this](int vk) { return (keyboard.keys[vk & 0xff] & 128) != 0; };
        host.scrollbar = [&](int bar, int low, int high, unsigned page, int position) {
            auto& scroll = win->scroll[bar & 1];
            scroll.used = true;
            scroll.low = low;
            scroll.high = high;
            scroll.page = page;
            scroll.position = position;
            scroll.normalize();
        };
        host.services = &rich_services;
        host.parent_hwnd = win->above();
        host.client_edge = win->extended & 0x200;
        visit(host);
        if (!win->destroying && win->rich->dirty()) win->invalidate(win->area, false);
    }

    const gdi::Font* rich_font(Va handle) const {
        auto found = fonts.find(handle);
        return found == fonts.end() ? nullptr : &found->second;
    }

    Va rich_message(Call& c, const Hwnd& win, Word id, Va first, Va second) {
        std::optional<Va> result;
        rich_visit(c, win, [&](richedit::Host& host) {
            if (id != paint) { result = win->rich->message(host, id, first, second); return; }
            win->rich->paint(host);
            win->dirty.clear();
            win->erase = false;
            ++stats.paints;
            result = 0;
        });
        return result ? *result : default_proc(c, win, id, first, second);
    }

    // The control's COM objects outlive messages and find the window again.
    void bind_rich(const Hwnd& win) {
        win->rich->bind([this, hwnd = win->hwnd](Call& c, const richedit::Control::Visitor& visit) {
            auto target = window(hwnd);
            if (target && !target->destroying && target->rich) rich_visit(c, target, visit);
        });
    }

    void bind_richedit(richedit::Hooks hooks) {
        hooks.font = [this](Va handle) { return rich_font(handle); };
        hooks.pressed = [this](int vk) { return (keyboard.keys[vk & 0xff] & 128) != 0; };
        hooks.draw = [this](Va dc, const auto& visit) {
            const auto device = target(dc, true);
            Point origin{};
            if (!device.surface || !device.mapping.device(origin)) return false;
            visit(*device.surface, device.clip, origin.x, origin.y);
            return true;
        };
        rich_services.bind(std::move(hooks));
        bitmaps.bind([this](Call& c, std::string_view name, std::initializer_list<Va> args) {
            return rich_services.system(c, name, args);
        });
    }

    Va edit_message(Call& c, const Hwnd& win, Word id, Va first, Va second) {
        auto& edit = *win->edit;
        auto parent=window(win->above());
        if (parent && parent->list && parent->list->label && parent->list->label->hwnd==win->hwnd &&
            !win->destroying && !parent->destroying) {
            if (id==0x1f || ((id==0x100 || id==0x102) && (first==13 || first==27))) {
                finish_label(c,parent,id==0x1f || first==27);
                return 0;
            }
            if (id==kill_focus) {
                notify(c,win,0x200);
                if (parent->list->label && parent->list->label->hwnd==win->hwnd)
                    finish_label(c,parent,false);
                return 0;
            }
        }
        if (parent && parent->custom && !parent->destroying && control_input(id)) {
            ControlHost host(*this, c, parent);
            if (const auto result = parent->custom->child_input(host, win->hwnd, id, first, second)) return *result;
            if (win->destroying) return 0;
        }
        switch (id) {
        case nc_create: return 1;
        case close: remove(c, win); return 0;
        case gain_focus: case kill_focus:
            win->invalidate(win->area, false);
            notify(c, win, id == gain_focus ? 0x100 : 0x200);
            return 0;
        case paint: render_edit(win); return 0;
        case set_text:
            edit.reset(second ? c.wide(second, 1 << 20) : std::u16string{});
            changed(c, win, !edit.multiline);
            return 1;
        case text_length: return edit.state.text.size();
        case get_text: return copy_text(c, second, int(first), edit.state.text);
        case 0x87: return edit.multiline ? 0x8d : 0x89; // WM_GETDLGCODE
        case 0xb0: { // EM_GETSEL
            auto begin = Word(edit.start()), end = Word(edit.end());
            if (first) c.memory.write(first, begin);
            if (second) c.memory.write(second, end);
            return end > 0xffff ? Va(-1) : begin | (end << 16);
        }
        case 0xb1: // EM_SETSEL
            edit.select(int(first), int(second));
            win->invalidate(win->area, false);
            return 0;
        case 0xb8: return edit.state.modified;
        case 0xb9: edit.state.modified = Word(first) != 0; return 0;
        case 0xba: return edit.lines();
        case 0xc2: // EM_REPLACESEL
            if (second && edit.replace(c.wide(second, 1 << 20), Word(first) != 0)) changed(c, win);
            return 0;
        case 0xc5: // EM_SETLIMITTEXT
            edit.limit = Word(first) ? Word(first) : edit.multiline ? 0xffff : 0x7ffffffe;
            return 0;
        case 0xc6: return bool(edit.previous);
        case 0xc7: case 0x304: // EM_UNDO, WM_UNDO
            if (!edit.undo()) return 0;
            changed(c, win);
            return 1;
        case 0xcd: edit.previous.reset(); return 0;
        case 0xcf: // EM_SETREADONLY
            edit.readonly = Word(first) != 0;
            if (edit.readonly) win->style |= 0x800;
            else win->style &= ~Word{0x800};
            return 1;
        case 0xd5: return edit.limit;
        case 0x100: // WM_KEYDOWN, unmodified cursor movement and Delete
            switch (Word(first)) {
            case 0x24: edit.select(0, 0); break;
            case 0x23: edit.select(0, -1); edit.select(-1, -1); break;
            case 0x25: {
                int pos = int(edit.start() < edit.end() ? edit.start() : edit.before(edit.start()));
                edit.select(pos, pos);
                break;
            }
            case 0x27: {
                int pos = int(edit.start() < edit.end() ? edit.end() : edit.after(edit.end()));
                edit.select(pos, pos);
                break;
            }
            case 0x2e:
                if (edit.readonly) return 0;
                if (edit.start() == edit.end()) edit.state.caret = edit.after(edit.end());
                if (edit.replace({}, true)) changed(c, win);
                return 0;
            default: return 0;
            }
            win->invalidate(win->area, false);
            return 0;
        case 0x102: // WM_CHAR carries one UTF-16 code unit.
            if (edit.character(char16_t(first))) changed(c, win);
            return 0;
        default: return 0;
        }
    }

    Va subclass(std::string_view name, Call& c, const Hwnd& win) {
        if (name == "DefSubclassProc") {
            if (active.hwnd != win->hwnd)
                return default_proc(c, win, Word(c.arg(1)), c.arg(2), c.arg(3));
            return forward(c, win, Word(c.arg(1)), c.arg(2), c.arg(3), active.before);
        }
        auto proc = c.arg(1), key = c.arg(2);
        if (!proc) return fail(c, 87);
        auto& chain = win->subclasses;
        auto found = std::ranges::find_if(chain, [&](const Subclass& item) {
            return item.proc == proc && item.key == key;
        });
        if (name == "SetWindowSubclass") {
            if (found != chain.end()) found->data = c.arg(3);
            else {
                if (chain.size() >= 256) return fail(c, 8);
                chain.push_back({proc, key, c.arg(3), ++subclass_order});
            }
            return 1;
        }
        if (found == chain.end()) return 0;
        if (name == "RemoveWindowSubclass") chain.erase(found);
        else if (c.arg(3)) c.memory.write(c.arg(3), found->data);
        return 1;
    }

    // Cross an A/W boundary only when the receiving procedure has a
    // different encoding. Untranslated sends retain their exact pointers,
    // buffer lengths and return values, including application messages.
    template<class Invoke>
    Va bridge(Call& c,const Hwnd& target,Word id,Va first,Va second,bool from_ansi,Invoke invoke) {
        // CallWindowProc accepts any window handle, even none; those convert as a plain window.
        const Hwnd win=target ? target : std::make_shared<Window>();
        if (acp::character(id)) {
            Va result{};
            if (from_ansi) {
                auto text=win->characters.incoming[acp::slot(id)].take(std::uint8_t(first));
                for (auto unit : text) {
                    result=invoke(id,unit,second);
                    if (win->destroying) break;
                }
            } else {
                auto bytes=win->characters.emit(id,char16_t(first));
                for (unsigned char ch : bytes) {
                    result=invoke(id,ch,second);
                    if (win->destroying) break;
                }
            }
            return result;
        }
        if (id==0x220 && second) { // WM_MDICREATE: the class and title of MDICREATESTRUCT
            auto request=c.memory.read<MdiCreate>(second);
            std::optional<Scratch> copies[2];
            Va* const strings[]{&request.klass,&request.title};
            for (int i=0;i<2;++i) {
                if (*strings[i]<=0xffff) continue;
                if (from_ansi) {
                    const auto text=acp::decode(c.narrow(*strings[i],1<<16));
                    copies[i].emplace(c.memory,2*(text.size()+1));
                    c.memory.write(copies[i]->address,text.c_str(),2*(text.size()+1));
                } else {
                    const auto bytes=acp::encode(c.wide(*strings[i],1<<16));
                    copies[i].emplace(c.memory,bytes.size()+1);
                    c.memory.write(copies[i]->address,bytes.c_str(),bytes.size()+1);
                }
                *strings[i]=copies[i]->address;
            }
            Scratch copy(c.memory,sizeof(request));
            c.memory.write(copy.address,request);
            return invoke(id,first,copy.address);
        }
        bool labels=win->list_box && win->list_box->strings();
        // A combo box stores strings unless it is owner-drawn without
        // CBS_HASSTRINGS. Its item text messages mirror the list box ones.
        const bool combo_labels=(win->custom && win->custom->strings()) ||
            (win->combo && win->combo->outer==win->hwnd && (!(win->combo->style&0x30) || (win->combo->style&0x200)));
        const bool list_text=labels && (id==0x189 || id==0x18a); // LB_GETTEXT, LB_GETTEXTLEN
        const bool combo_text=combo_labels && (id==0x148 || id==0x149); // CB_GETLBTEXT(LEN)
        if (list_text || combo_text) {
            const Word get=list_text ? 0x189 : 0x148, measure=list_text ? 0x18a : 0x149;
            auto n=invoke(measure,first,0);
            if (n>0x20000 || (id==get && !second)) return Va(-1);
            Scratch temp(c.memory,(n+1)*(from_ansi ? 2 : 1));
            auto copied=invoke(get,first,temp.address);
            if (copied>n) return Va(-1);
            if (from_ansi) {
                auto bytes=acp::encode(c.wide(temp.address,n+1));
                if (id==get) c.memory.write(second,bytes.c_str(),bytes.size()+1);
                return bytes.size();
            }
            auto text=acp::decode(c.narrow(temp.address,n+1));
            if (id==get) c.memory.write(second,text.c_str(),(text.size()+1)*2);
            return text.size();
        }
        bool label_input=(labels && (id==0x180 || id==0x181 || id==0x18c || id==0x18f || id==0x1a2)) ||
            (combo_labels && (id==0x143 || id==0x14a || id==0x14c || id==0x14d || id==0x158));
        if (second && (id==set_text || id==0xc2 || id==0x1a || id==0x1b || label_input)) {
            if (from_ansi) {
                auto text=acp::decode(c.narrow(second,1<<18));
                Scratch copy(c.memory,(text.size()+1)*2);
                c.memory.write(copy.address,text.c_str(),(text.size()+1)*2);
                return invoke(id,first,copy.address);
            }
            auto bytes=acp::encode(c.wide(second,1<<18));
            Scratch copy(c.memory,bytes.size()+1);
            c.memory.write(copy.address,bytes.c_str(),bytes.size()+1);
            return invoke(id,first,copy.address);
        }
        if (id!=text_length && id!=get_text) return invoke(id,first,second);
        const bool length=id==text_length;
        if (!length && (!second || !first)) return 0;
        // A byte count cannot be inferred from a UTF-16 length. Ask the
        // actual receiving procedure for its text, including custom controls.
        auto reported=length ? invoke(id,first,second) : 0;
        if (length && (!reported || win->destroying)) return reported;
        if (length && reported>=0x20000)
            return from_ansi && reported<=0x7fffffffu ? std::min<Va>(reported*3,0x7fffffffu) : reported;
        const auto room=length ? reported+1 : std::min<Va>(first,0x20000)*(from_ansi ? 1 : 4);
        Scratch copy(c.memory,room*(from_ansi ? 2 : 1));
        auto n=std::min(invoke(get_text,room,copy.address),room-1);
        if (length && !n) return reported;
        if (from_ansi) {
            std::u16string result(n,0);
            if (n) c.memory.read(copy.address,result.data(),n*2);
            if (auto end=result.find(u'\0');end!=result.npos) result.resize(end);
            if (length) return acp::encode(result).size();
            return narrow_text(c,second,int(first),result);
        }
        std::string result(n,0);
        if (n) c.memory.read(copy.address,result.data(),n);
        if (auto end=result.find('\0');end!=result.npos) result.resize(end);
        auto value=acp::decode(result);
        if (length) return value.size();
        if (first<=value.size() && first>=2 && acp::high(value[first-2]) && acp::low(value[first-1]))
            --first;
        return copy_text(c,second,int(first),value);
    }

    Va forward(Call& c, const Hwnd& win, Word id, Va first, Va second, Va before,bool ansi=false) {
        if (ansi && !win->subclasses.empty())
            return bridge(c,win,id,first,second,true,[&](Word message,Va w,Va l) {
                return forward(c,win,message,w,l,before);
            });
        // Use installation order as a continuation. A callback can remove
        // itself, replace data, or invoke SendMessage recursively. Never
        // retain an iterator across a transition into guest code.
        struct Restore {
            Chain& active;
            Chain saved;
            ~Restore() { active = saved; }
        } restore{active, active};
        for (auto it = win->subclasses.rbegin(); it != win->subclasses.rend(); ++it) {
            if (it->order >= before) continue;
            const auto handler = *it;
            active = {win->hwnd, handler.order};
            return c.callback(handler.proc,
                std::array<Va, 6>{win->hwnd, id, first, second, handler.key, handler.data});
        }
        active = {};
        if (const auto* system=class_table.procedures.find(win->proc))
            return control_message(c,win,system->atom,id,first,second,ansi);
        const bool native_ansi=win->ansi;
        auto invoke=[&](Word message,Va w,Va l) {
            return c.callback(win->proc,std::array<Va,4>{win->hwnd,message,w,l});
        };
        return ansi==native_ansi ? invoke(id,first,second) : bridge(c,win,id,first,second,ansi,invoke);
    }

    Va next_hook(Call& c, HookFrame frame, Word code, Va current, Va record) {
        if (!frame.hooks) return 0;
        auto& hooks = *frame.hooks;
        const auto* next = hooks.before(frame.before);
        if (!next) return 0;
        // A hook can unhook itself, install a new hook or send a nested
        // message. Continue by installation order without retaining pointers.
        const auto proc = next->proc, serial = next->serial;
        struct Restore {
            HookFrame& active;
            HookFrame saved;
            ~Restore() { active = saved; }
        } restore{observing, observing};
        observing = {&hooks, serial};
        return c.callback(proc, std::array<Va, 3>{code, current, record});
    }

    Va hooks(std::string_view name, Call& c) {
        if (name == "CallNextHookEx")
            return next_hook(c, observing, Word(c.arg(1)), c.arg(2), c.arg(3));
        if (name == "UnhookWindowsHookEx") {
            for (auto& [thread, q] : queues)
                for (auto* chain : q->chains())
                    if (std::erase_if(chain->items, [&](const Hook& hook) { return hook.id == c.arg(0); })) {
                        table.release(c.arg(0));
                        return 1;
                    }
            return fail(c, 1404);
        }
        return set_hook(c, int(std::int32_t(c.arg(0))), c.arg(1), Word(c.arg(3)));
    }

    Va set_hook(Call& c, int type, Va proc, Word thread) {
        if (!thread) return fail(c, 5); // No global hooks.
        // A thread hook may watch any thread of this process that has a
        // message queue. Its procedure runs in the hooked thread.
        self(c);
        auto* target = existing_queue(thread);
        if (!target) return fail(c, 1444);
        // WH_MSGFILTER, KEYBOARD, GETMESSAGE, CALLWNDPROC, CBT, MOUSE, DEBUG,
        // SHELL, FOREGROUNDIDLE, CALLWNDPROCRET. Journal and low-level
        // hooks are global only.
        constexpr int thread_hooks[]{-1, 2, 3, 4, 5, 7, 9, 10, 11, 12};
        if (std::find(std::begin(thread_hooks), std::end(thread_hooks), type) == std::end(thread_hooks))
            return fail(c, 1426);
        if (!proc) return fail(c, 1427);
        auto& q = *target;
        auto& chain = type == 4 ? q.before_send : type == 12 ? q.after_send : type == 3 ? q.get_message :
                      type == 5 ? q.cbt : q.dormant;
        if (chain.size() >= 256) return fail(c, 8);
        const auto id = user_handle();
        chain.items.push_back({id, proc, ++hook_serial, type});
        return id;
    }

    // UnhookWindowsHook names a hook of the calling thread by its procedure.
    Va unhook(Call& c, int type, Va proc) {
        for (auto* chain : self(c).chains())
            for (auto it = chain->items.begin(); it != chain->items.end(); ++it)
                if (it->type == type && it->proc == proc) {
                    table.release(it->id);
                    chain->items.erase(it);
                    return 1;
                }
        return fail(c, 1404);
    }

    // CallMsgFilter: WH_MSGFILTER procedures, newest first, until one
    // handles the message.
    Va filter_message(Call& c, Va message, Word code) {
        std::vector<Hook> chain;
        for (const auto& hook : self(c).dormant.items) if (hook.type == -1) chain.push_back(hook);
        if (chain.empty()) return 0;
        const auto hook = chain.back();
        return c.callback(hook.proc, std::array<Va, 3>{code, 0, message});
    }

    // Run another library's service as the guest would, on this thread.
    std::function<Va(std::string_view, std::string_view)> register_service;
    std::map<std::string, Va, std::less<>> system_services;
    Va system(Call& c, std::string_view library, std::string_view name, std::initializer_list<Va> args) {
        auto it = system_services.find(name);
        if (it == system_services.end()) {
            if (!register_service) return fail(c, 127);
            it = system_services.emplace(name, register_service(library, name)).first;
        }
        return c.callback(it->second, std::span<const Va>(args.begin(), args.size()));
    }

    user_services::State user_state;
    raw_input::State raw;
    user_services::Extra& extra(const Hwnd& win) {
        if (!win->more) win->more = std::make_unique<user_services::Extra>();
        return *win->more;
    }

    // The icon of a window: ICON_SMALL 0, ICON_BIG 1 or ICON_SMALL2 2, its
    // own or that of its class.
    Va window_icon(const Hwnd& win, Word kind) {
        const auto& own = win->icons;
        const auto [large, small] = class_table.icons(win->registration);
        if (kind == 1) return own[1] ? own[1] : large ? large : small;
        return own[0] ? own[0] : small ? small : own[1] ? own[1] : large;
    }

    // Programs with a registered shell window hear of top-level windows.
    void shell_notify(Call& c, Word code, const Hwnd& win) {
        if (user_state.shell_hooks.empty() || win->parent || win->owner || win->message_only) return;
        const auto it = registered.find(u"shellhook");
        if (it == registered.end()) return;
        for (auto id : std::vector<Va>(user_state.shell_hooks.begin(), user_state.shell_hooks.end()))
            if (window(id)) post(c, id, it->second, code, win->hwnd);
            else user_state.shell_hooks.erase(id);
    }

    // LB_DIR: add the matching files, "[directories]" and "[-drives-]" to a
    // list box. Returns the last index, or LB_ERR for an empty list.
    Va list_directory(Call& c, const Hwnd& win, Word flags, Va pattern) {
        const auto hwnd = win->hwnd;
        Scratch page(c.memory);
        auto add = [&](std::u16string text) {
            const auto target = window(hwnd);
            if (!target) return;
            Scratch copy(c.memory);
            c.memory.write(copy.address, text.c_str(), 2 * text.size() + 2);
            send(c, target, 0x180, 0, copy.address);
        };
        constexpr Word directory = 0x10, drives = 0x4000, exclusive = 0x8000;
        const auto find = system(c, "kernel32.dll", "FindFirstFileW", {pattern, page.address});
        if (find != Va(-1)) {
            do { // WIN32_FIND_DATAW: attributes first, the name at 44
                const auto kind = c.memory.read<Word>(page.address);
                const auto name = c.wide(page.address + 44, 260);
                if (kind & directory) {
                    if ((flags & directory) && name != u".") add(u'[' + name + u']');
                } else if (flags & exclusive ? kind & flags & 0x27 : !(kind & ~flags & 6)) add(name);
            } while (Word(system(c, "kernel32.dll", "FindNextFileW", {find, page.address})));
            system(c, "kernel32.dll", "FindClose", {find});
        }
        if (flags & drives) {
            const auto mask = Word(system(c, "kernel32.dll", "GetLogicalDrives", {}));
            for (int i = 0; i < 26; ++i)
                if (mask & 1u << i) add(std::u16string(u"[-") + char16_t(u'a' + i) + u"-]");
        }
        const auto target = window(hwnd);
        return target ? Word(send(c, target, 0x18b)) - 1 : Word(-1);
    }

    Va deliver(Call& c, const Hwnd& win, Word id, Va first, Va second,bool ansi=false) {
        desktop::Awareness::Scope dpi_scope(awareness, c.thread_id(), win->dpi_context);
        ++stats.messages;
        if (id == paint && std::exchange(win->frame_dirty, false)) {
            send(c, win, 0x85, 1);
            if (win->destroying) return 0;
        }
        return forward(c, win, id, first, second, std::numeric_limits<Va>::max(),ansi);
    }

    Va send(Call& c, const Hwnd& win, Word id, Va first = 0, Va second = 0,bool ansi=false) {
        // A window procedure always runs in the thread that owns the window.
        if (win->thread_id != c.thread_id() && c.has_thread()) {
            Va result{};
            transfer(c, win, id, first, second, ansi, Transfer::send, ~0u, 0, &result);
            return result;
        }
        return send_local(c, win, id, first, second, ansi);
    }

    Va send_local(Call& c, const Hwnd& win, Word id, Va first = 0, Va second = 0,bool ansi=false) {
        const Sent sent{second, first, id, 0, win->hwnd};
        auto& q = self(c);
        auto& before_send = q.before_send;
        auto& after_send = q.after_send;
        auto observe = [&](Hooks& hooks, const auto& record) {
            Scratch page(c.memory);
            c.memory.write(page.address, record);
            next_hook(c, {&hooks, std::numeric_limits<Va>::max()}, 0, 1, page.address);
        };
        if (!before_send.empty()) {
            observe(before_send, sent);
            if (!window(win->hwnd)) return 0; // Hook destroyed the receiver.
        }
        const auto result=browser && browser->hwnd==win->hwnd && id>=0x465 && id<=0x467
            ? browse_message(c,win,id,first,second) : deliver(c,win,id,first,second,ansi);
        if (!after_send.empty()) observe(after_send, Returned{result, sent});
        return result;
    }

    // SendMessageTimeout, SendNotifyMessage and SendMessageCallback. A
    // window of the calling thread runs its procedure at once; one of
    // another thread receives the message in that thread.
    Va send_variant(std::string_view name, Call& c, const Hwnd& win) {
        const bool ansi = name.ends_with('A');
        const Word id = Word(c.arg(1));
        const bool remote = win->thread_id != c.thread_id() && c.has_thread();
        if (name.starts_with("SendMessageTimeout")) {
            const auto flags = Word(c.arg(4));
            if (flags & ~0x2bu) return fail(c, 87);
            Va result{};
            if (remote) {
                if (!transfer(c, win, id, c.arg(2), c.arg(3), ansi, Transfer::send, Word(c.arg(5)), flags, &result))
                    return 0;
            } else {
                result = send_local(c, win, id, c.arg(2), c.arg(3), ansi);
                if ((flags & 0x20) && win->destroying) return fail(c, 1400);
            }
            if (c.arg(6)) c.memory.write(c.arg(6), result);
            return 1;
        }
        // System messages with pointer parameters cannot be sent
        // asynchronously, even to a window of the calling thread.
        if (acp::sync_only(id, c.arg(2))) return fail(c, 1159); // ERROR_MESSAGE_SYNC_ONLY
        if (name.starts_with("SendNotifyMessage")) {
            if (remote) return transfer(c, win, id, c.arg(2), c.arg(3), ansi, Transfer::notify, 0, 0, nullptr);
            send_local(c, win, id, c.arg(2), c.arg(3), ansi);
            return 1;
        }
        // SendMessageCallback(hwnd, message, w, l, SENDASYNCPROC, data)
        if (remote)
            return transfer(c, win, id, c.arg(2), c.arg(3), ansi, Transfer::callback, 0, 0, nullptr, c.arg(4), c.arg(5));
        const auto hwnd = win->hwnd;
        const auto result = send_local(c, win, id, c.arg(2), c.arg(3), ansi);
        if (c.arg(4)) c.callback(c.arg(4), std::array<Va, 4>{hwnd, id, c.arg(5), result});
        return 1;
    }

    // HWND_BROADCAST reaches every top-level window. SendMessage waits for
    // each; SendMessageTimeout applies its timeout to each window.
    Va broadcast(std::string_view name, Call& c) {
        const bool ansi = name.ends_with('A');
        const Word id = Word(c.arg(1));
        if (name.starts_with("SendMessageTimeout") && (Word(c.arg(4)) & ~0x2bu)) return fail(c, 87);
        if ((name.starts_with("SendNotifyMessage") || name.starts_with("SendMessageCallback")) &&
            acp::sync_only(id, c.arg(2))) return fail(c, 1159); // ERROR_MESSAGE_SYNC_ONLY
        for (const auto& target : broadcast_targets()) {
            if (!window(target->hwnd)) continue;
            const bool remote = target->thread_id != c.thread_id() && c.has_thread();
            if (name.starts_with("SendMessageTimeout")) {
                if (remote) transfer(c, target, id, c.arg(2), c.arg(3), ansi, Transfer::send,
                                     Word(c.arg(5)), Word(c.arg(4)), nullptr);
                else send_local(c, target, id, c.arg(2), c.arg(3), ansi);
            } else if (name.starts_with("SendNotifyMessage") && remote) {
                transfer(c, target, id, c.arg(2), c.arg(3), ansi, Transfer::notify, 0, 0, nullptr);
            } else if (name.starts_with("SendMessageCallback") && remote) {
                transfer(c, target, id, c.arg(2), c.arg(3), ansi, Transfer::callback, 0, 0, nullptr,
                         c.arg(4), c.arg(5));
            } else {
                const auto result = send(c, target, id, c.arg(2), c.arg(3), ansi);
                if (name.starts_with("SendMessageCallback") && c.arg(4))
                    c.callback(c.arg(4), std::array<Va, 4>{target->hwnd, id, c.arg(5), result});
            }
        }
        if (name.starts_with("SendMessageTimeout") && c.arg(6)) c.memory.write(c.arg(6), Va{0});
        return name.starts_with("SendMessage") && !name.starts_with("SendMessageTimeout") &&
               !name.starts_with("SendMessageCallback") ? 0 : 1;
    }

    // A thread ended: destroy its windows as DestroyWindow does (in the
    // ending thread, which can still run guest code), then forget its
    // timers and queue. Senders waiting on it are released with 0.
    void thread_exit(Call* c, Word thread) {
        std::vector<Hwnd> owned;
        for (auto id : order)
            if (auto w = window(id); w && w->thread_id == thread && !w->destroying &&
                !(w->parent && owned_by(w->parent, thread)))
                owned.push_back(w);
        for (const auto& w : owned) {
            if (!window(w->hwnd)) continue;
            // A visible child of another thread's window leaves a hole for
            // its parent to repaint.
            if (auto parent = window(w->parent); parent &&
                parent->thread_id != thread && shown(w)) {
                parent->invalidate(w->outer, true);
                if (auto* q = existing_queue(parent->thread_id)) wake(*q);
            }
            if (c) remove(*c, w, true);
            else forget(w);
        }
        if (c) return; // the queue goes when the thread's resources are released
        std::erase_if(timers.pending, [&](const auto& timer) { return timer.second.thread == thread; });
        auto it = queues.find(thread);
        if (it == queues.end()) return;
        auto q = std::move(it->second);
        queues.erase(it);
        for (auto* chain : q->chains())
            for (const auto& hook : chain->items) table.release(hook.id);
        for (auto& t : q->incoming) {
            t->failed = true;
            complete(t, 0);
        }
        for (auto& t : q->receiving) complete(t, 0);
        // Others' hooks into this thread and its attachment end with it.
        for (auto* links : {&attachments, &related})
            std::erase_if(*links, [&](const auto& pair) { return pair.first == thread || pair.second == thread; });
        if (foreground_thread == thread && !window(foreground)) foreground = 0;
    }

    // Its parent or owner is gone, or that window's thread is. The window
    // lives on, hidden and unusable as a parent, until its own thread next
    // looks for messages.
    void abandon(const Hwnd& win) {
        win->orphan = true;
        win->style &= ~visible;
        if (win->surface) win->surface->reparent(nullptr, win->screen.left, win->screen.top);
        if (auto* q = existing_queue(win->thread_id)) {
            q->orphans = true;
            wake(*q);
        }
    }
    void reap(Call& c) {
        auto& q = self(c);
        if (!std::exchange(q.orphans, false)) return;
        std::vector<Hwnd> lost;
        for (const auto& [id, win] : windows)
            if (win->orphan && win->thread_id == c.thread_id()) lost.push_back(win);
        for (const auto& win : lost)
            if (window(win->hwnd)) remove(c, win);
    }

    // The window is no longer active, focused or capturing, silently.
    void release_input(const Hwnd& win) {
        auto& state = input_of(win);
        for (Va* slot : {&state.active, &state.focus, &state.capture})
            if (*slot == win->hwnd) *slot = 0;
        if (foreground == win->hwnd) foreground = 0;
    }

    // Destroy a window without running guest code: its thread is gone.
    void forget(const Hwnd& win) {
        if (win->destroying && !windows.contains(win->hwnd)) return;
        win->destroying = true;
        std::vector<Hwnd> children;
        for (const auto& [id, child] : windows)
            if (child->parent == win->hwnd || child->owner == win->hwnd) children.push_back(child);
        for (const auto& child : children)
            if (child->thread_id == win->thread_id) forget(child);
            else abandon(child);
        if (update_lock == win->hwnd) update_lock = 0;
        release_input(win);
        timers.remove(win->hwnd);
        input.remove(win->hwnd);
        if (tracking.hwnd == win->hwnd) tracking = {};
        if (caret.owner == win->hwnd) caret = {};
        if (!is_child(win->style) && win->menu) menus.destroy(win->menu);
        if (win->system_menu) menus.destroy(win->system_menu);
        erase_if(dcs, [&](const auto& e) { return e.second.window == win; });
        std::lock_guard lock(queue_mutex);
        windows.erase(win->hwnd);
        for (auto& [thread, q] : queues)
            std::erase_if(q->pending_bytes,[&](const Message& event){return event.hwnd==win->hwnd;});
        win->registration.reset();
        win->shape.reset();
        win->properties.clear();
        win->allowed_messages.clear();
        Region().swap(win->dirty);
        std::erase(order, win->hwnd);
    }

    // `nonclient_only`: a window that never finished creation, or one
    // whose thread is exiting, gets WM_NCDESTROY alone; focus and capture
    // simply end without notifications.
    void remove(Call& c, const Hwnd& win, bool nonclient_only = false) {
        if (win->destroying) return;
        win->destroying = true;
        if (update_lock == win->hwnd) lock_updates(c, 0);
        if (nonclient_only) release_input(win);
        if (captured(win)) set_capture(c, 0);
        // The activation goes to the owner or another window before
        // WM_DESTROY, and the focus of a child to its parent.
        yield_activation(c, win);
        if (focused(win)) {
            const auto parent = window(win->above());
            focus_to(c, queue_of(win->thread_id).input,
                     parent && !parent->destroying && activation_root(parent) == input_of(win).active ? parent->hwnd : 0);
        }
        if (!nonclient_only) {
            shell_notify(c, 2, win); // HSHELL_WINDOWDESTROYED
            send(c, win, destroy);
        }
        if (auto client = window(win->parent); client && client->mdi && !client->destroying && (win->extended & 0x40))
            // The children are numbered without gaps.
            for (auto id : mdi_children(client))
                if (auto other = window(id); other != win && other->menu > win->menu) --other->menu;
        if (auto client = window(win->parent); client && client->mdi && client->mdi->active == win->hwnd) {
            if (!client->destroying) mdi_buttons(c, client, {});
            client->mdi->active = 0;
            for (auto id : order)
                if (auto other = window(id); other && other != win && other->parent == client->hwnd &&
                    (other->extended & 0x40) && !other->destroying) {
                    mdi_activate(c, client, id);
                    if ((win->style & maximized) && !other->destroying) mdi_maximize(c, client, other, true);
                    break;
                }
        }
        if (auto client = window(win->parent); client && client->mdi && !client->destroying && (win->extended & 0x40))
            mdi_windows(c, client);
        std::vector<Hwnd> children;
        for (const auto& [id, child] : windows)
            if (child->parent == win->hwnd || (child->owner == win->hwnd && !child->parent && !win->parent)) children.push_back(child);
        if (win->parent && std::exchange(win->style, win->style & ~visible) & visible) expose(c, win, win->outer);
        for (const auto& child : children)
            if (child->thread_id != c.thread_id()) abandon(child); // its own thread destroys it later
            else remove(c, child, nonclient_only);
        send(c, win, nc_destroy);
        if (win->combo && win->combo->inner==win->hwnd) win->combo->inner=0;
        if (win->edit) {
            auto parent=window(win->above());
            if (parent && parent->combo && parent->combo->edit==win->hwnd)
                parent->combo->edit=0;
            if (parent && parent->list && parent->list->label && parent->list->label->hwnd==win->hwnd)
                parent->list->label.reset();
        }
        if (win->list) win->list->dispose(c,bitmaps);
        if (win->header) win->header->hwnd = 0;
        timers.remove(win->hwnd);
        input.remove(win->hwnd);
        if (tracking.hwnd == win->hwnd) tracking = {};
        if (caret.owner == win->hwnd) caret = {};
        if (win->dialog && win->dialog->own_font && !selected(win->dialog->own_font))
            fonts.erase(win->dialog->own_font);
        release_input(win);
        if (!is_child(win->style) && win->menu) menus.destroy(win->menu);
        if (win->system_menu) menus.destroy(win->system_menu);
        erase_if(dcs, [&](const auto& e) { return e.second.window == win; });
        std::lock_guard lock(queue_mutex);
        windows.erase(win->hwnd);
        for (auto& [thread, q] : queues)
            std::erase_if(q->pending_bytes,[&](const Message& event){return event.hwnd==win->hwnd;});
        win->registration.reset();
        win->shape.reset();
        win->properties.clear();
        win->allowed_messages.clear();
        Region().swap(win->dirty);
        std::erase(order, win->hwnd);
    }

    Va create_window(Call& c, bool wide) {
        if (c.arg(0) & 0x40) { // WS_EX_MDICHILD
            const auto client = window(c.arg(8));
            if (!client || !client->mdi) return fail(c, 87);
            return mdi_create(c, client, {c.arg(1), c.arg(2), c.arg(10) ? c.arg(10) : c.image_base(), int(c.arg(4)), int(c.arg(5)),
                                          int(c.arg(6)), int(c.arg(7)), Word(c.arg(3)), 0, c.arg(11)}, Word(c.arg(0)), wide);
        }
        auto coordinate = [](int v, int fallback) { return v == std::numeric_limits<int>::min() ? fallback : v; };
        const bool overlapped = !(Word(c.arg(3)) & (child_style | popup_style)); // CW_USEDEFAULT is 0 for others
        CreateInfo info{c.arg(11), c.arg(10), c.arg(9), c.arg(8), coordinate(int(c.arg(7)), overlapped ? 480 : 0),
                        coordinate(int(c.arg(6)), overlapped ? 640 : 0), coordinate(int(c.arg(5)), 0),
                        coordinate(int(c.arg(4)), 0), Word(c.arg(3)), 0, c.arg(2), c.arg(1), Word(c.arg(0))};
        return create_window(c, info, wide);
    }

    // Give a window the state of a built-in class: at creation for a window
    // of that class, or at its first message for a window whose own class
    // passes messages on to the built-in procedure (superclassing).
    void attach_control(Call& c, const Hwnd& win, Word atom, Va param, int width) {
        auto parent = window(win->above());
        win->control = atom;
        if (atom == 0x80 && buttons::kind(win->style) == buttons::user) win->style &= ~15u; // BS_USERBUTTON is a push button now
        if (richedit::atom(atom)) {
            win->rich = std::make_unique<richedit::Control>(atom, win->style, win->title);
            bind_rich(win);
        }
        switch (atom) {
        case 0x8002: if (!win->dialog) win->dialog.emplace(); break;
        case 0x90: win->status.emplace().parts[0].text = win->title; break;
        case 0x93: win->tips.emplace(); break;
        case 0x94: win->list = std::make_unique<lists::View>(win->style); break;
        case 0x95:
            win->header = parent && parent->list && !parent->list->header->hwnd ?
                parent->list->header : std::make_shared<lists::Header>();
            win->header->hwnd = win->hwnd;
            break;
        case 0x96:
            win->rebar = std::make_unique<controls::Rebar>();
            win->rebar->target = win->above();
            break;
        case 0x98: win->tree = std::make_unique<controls::Tree>(win->style); break;
        case 0x99: win->progress.emplace(); break;
        case 0x9a: {
            auto& mdi = win->mdi.emplace();
            if (param) { // CLIENTCREATESTRUCT { hWindowMenu, idFirstChild }
                mdi.window_menu = c.memory.read<Va>(param);
                mdi.first_child = c.memory.read<Word>(param + 8);
            }
            mdi.bars = win->style & 0x300000;
            break;
        }
        case 0x9b: win->updown.emplace(); break;
        case 0x85: case 0x97:
            if (atom == 0x85 && parent && parent->combo && parent->combo->enhanced && !parent->combo->inner) {
                win->combo = parent->combo;
            } else if (atom == 0x85) {
                win->custom = controls::make_control(atom, win->style);
                break;
            } else {
                win->combo = std::make_shared<controls::Combo>();
                win->combo->outer = win->hwnd;
                win->combo->style = win->style;
                win->combo->enhanced = atom == 0x97;
                win->combo->field->text = win->title;
                win->combo->drop_width = width;
            }
            if (atom == 0x85) win->combo->inner = win->hwnd;
            break;
        case controls::static_atom: case controls::tabs_atom: case controls::toolbar_atom:
        case controls::trackbar_atom: case controls::link_atom: case controls::hotkey_atom: case controls::animate_atom:
        case controls::address_atom: case controls::pager_atom: case controls::month_atom: case controls::date_atom:
            win->custom = controls::make_control(atom, win->style);
            break;
        case 0x83: case controls::combo_list_atom:
            win->list_box = std::make_unique<controls::ListBox>(win->style);
            win->list_box->height = line_height(win);
            if (atom == controls::combo_list_atom)
                if (auto combo = window(param); combo && combo->custom && combo->control == controls::combo_atom)
                    win->combo_owner = combo->hwnd;
            break;
        case 0x81: {
            auto& edit = win->edit.emplace();
            edit.multiline = win->style & 4;
            edit.readonly = win->style & 0x800;
            edit.reset(std::move(win->title));
            break;
        }
        default: break;
        }
    }

    // A closed combo box is as tall as its field; the height it is created
    // with is the dropped-down one.
    static int control_height(const Hwnd& win, int height) {
        if (win->custom) return win->custom->height(height);
        return win->combo && (win->style & 3) != 1 ? std::min(height, win->combo->field_height) : height;
    }

    // Guest code called the address of a built-in window procedure.
    Va direct(std::string_view name, Call& c) {
        ++stats.messages;
        auto win = window(c.arg(0));
        if (!win) return fail(c, 1400);
        const auto klass = utf16(name.substr(0, name.find(window_classes::Procedures::suffix)));
        for (const auto& item : window_classes::standard_classes)
            if (item.name == klass)
                return control_message(c, win, item.atom, Word(c.arg(1)), c.arg(2), c.arg(3), name.ends_with('A'));
        throw std::logic_error("unknown window class procedure");
    }

    // One message for the procedure of a built-in class, from any caller.
    Va control_message(Call& c, const Hwnd& win, Word atom, Word id, Va first, Va second, bool ansi) {
        if (!win->control && !win->destroying && id != nc_destroy && id != 0x24 && // WM_GETMINMAXINFO comes first
            (atom != 0x8002 || win->extra.size() >= 30)) {
            Va param{};
            if ((id == nc_create || id == create) && second) param = c.memory.read<Va>(second);
            attach_control(c, win, atom, param, win->area.right);
            if (const int height = control_height(win, win->area.bottom); height != win->area.bottom) {
                win->area.bottom = height;
                win->screen.bottom = win->screen.top + height;
                win->outer.bottom = win->outer.top + height;
                const auto pixels = backing(win->area.right, height);
                win->surface->reframe(win->screen.left, win->screen.top, pixels.x, pixels.y);
            }
        }
        // The procedure of a class that never set this window up.
        if (win->control != atom) return default_proc(c, win, id, first, second, ansi);
        if (win->dialog) return dialog_proc(c, win, id, first, second, ansi);
        if (!ansi) return system_control(c, win, id, first, second);
        return bridge(c, win, id, first, second, true, [&](Word message, Va w, Va l) {
            return system_control(c, win, message, w, l);
        });
    }

    // WS_EX_WINDOWEDGE follows from the other styles.
    static Word window_edge(Word extended, Word style) {
        const bool raised = (extended & 1) || (!(extended & 0x20000) && (style & 0x440000));
        return raised ? extended | 0x100 : extended & ~0x100u;
    }

    Va create_window(Call& c, CreateInfo info, bool wide = true, const MdiCreate* mdi = nullptr) {
        Constructing building(constructing);
        window_classes::Binding bound;
        std::u16string title;
        std::optional<Word> ordinal;
        try {
            bound=class_table.bind(c,info.klass,info.instance,wide,common_controls);
            if (info.title>0xffff && wide && c.memory.read<char16_t>(info.title)==0xffff)
                ordinal=c.memory.read<char16_t>(info.title+2); // a resource of a dialog template
            else if (info.title>0xffff) title=window_classes::text(c,info.title,wide,32767);
        } catch (const window_classes::Invalid& e) {
            if (e.code==1407 && logs_dialogs())
                std::fprintf(stderr,"window class not registered: %s\n",info.klass<=0xffff ?
                    std::to_string(info.klass).c_str() : utf8(window_classes::text(c,info.klass,wide,256)).c_str());
            return fail(c,e.code);
        }
        catch (const MemoryFault&) { return fail(c,998); }
        catch (const FileError& e) { return fail(c,e.code); }
        // CREATESTRUCT strings follow the encoding of the registered class
        // even when a caller used the other CreateWindowEx entry point.
        std::optional<Scratch> class_copy,title_copy;
        auto convert=[&](Va& address,const std::u16string& value,std::optional<Scratch>& copy) {
            if (address<=0xffff || bound.entry->unicode==wide) return;
            if (bound.entry->unicode) {
                auto bytes=2*(value.size()+1);
                copy.emplace(c.memory,bytes);
                c.memory.write(copy->address,value.c_str(),bytes);
            } else {
                auto bytes=utf8(value);
                copy.emplace(c.memory,bytes.size()+1);
                c.memory.write(copy->address,bytes.c_str(),bytes.size()+1);
            }
            address=copy->address;
        };
        convert(info.klass,bound.entry->name,class_copy);
        if (!ordinal) convert(info.title,title,title_copy);
        else if (!bound.entry->unicode) {
            title_copy.emplace(c.memory,4);
            c.memory.write(title_copy->address,std::array<std::uint8_t,4>{0xff,std::uint8_t(*ordinal),std::uint8_t(*ordinal>>8),0});
            info.title=title_copy->address;
        }
        std::optional<Scratch> request;
        if (mdi) {
            auto copy = *mdi;
            copy.klass = info.klass;
            copy.title = info.title;
            request.emplace(c.memory, sizeof(copy));
            c.memory.write(request->address, copy);
            info.param = request->address;
        }
        const bool child = is_child(info.style);
        const bool on_desktop = info.parent == desktop::window; // also for a child: a drop-down list
        if (on_desktop) info.parent = 0;
        // HWND_MESSAGE: a message-only window, available to every thread.
        const bool message_only = !child && info.parent == Va(-3);
        if (message_only) info.parent = 0;
        auto parent = window(info.parent);
        if (child && !info.parent && !on_desktop) return fail(c, 1406); // ERROR_TLW_WITH_WSCHILD
        if (info.parent && (!parent || parent->destroying)) return fail(c, 1400);
        if (parent && parent->orphan) return fail(c, 87);
        if (!child && info.menu && !menus.contains(info.menu)) return fail(c, 1401);
        if (!child && !info.menu && bound.data.menu) info.menu = menus.load(c, info.instance, bound.data.menu);
        auto win = std::make_shared<Window>(c.process_id(),c.thread_id());
        if (!awareness.process) awareness.process = desktop::Awareness::unaware;
        win->dpi_context = awareness.current(c.thread_id());
        win->registration = bound.entry;
        win->serial = ++created;
        handles::Pending hwnd(table, handles::Kind::user);
        win->hwnd = hwnd.get();
        win->proc = bound.data.proc;
        win->ansi = !bound.entry->unicode;
        if (bound.entry->system && !wide && (bound.entry->atom < 0x90 || bound.entry->atom == 0x8002)) {
            win->ansi = true;
            win->proc = class_table.procedures.encoded(win->proc, true);
        }
        win->atom = bound.entry->atom;
        win->name = bound.entry->name;
        win->extra.resize(bound.data.window_extra);
        // A window that is neither a child nor a popup has a caption, and
        // every top-level window clips its siblings.
        const Word kind = info.style & (child_style | 0x80000000u);
        // They are added after the CBT hook, and CREATESTRUCT never shows them.
        const Word full_style = info.style | (kind ? 0 : 0xc00000u) | (kind == child_style ? 0 : 0x04000000u);
        const Word full_extended = window_edge(info.extended, full_style) | (kind ? 0 : 0x100u) |
            (bound.entry->system ? controls::control_edges(bound.entry->atom, info.style) : 0);
        info.extended = window_edge(info.extended, info.style);
        const bool show = info.style & visible; // once it is complete
        win->style = full_style & ~visible;
        win->extended = full_extended;
        win->instance = info.instance;
        win->menu = info.menu;
        if (child) win->parent = info.parent;
        else if (parent) { // the owner is not a child itself
            win->owner = parent->hwnd;
            for (auto w = parent; w && is_child(w->style) && w->parent; w = window(w->parent)) win->owner = w->parent;
        }
        win->message_only = message_only;
        if (!win->parent)
            if (const auto owner = window(win->owner)) win->extended |= owner->extended & 8; // WS_EX_TOPMOST
        win->title=std::move(title);
        if (bound.entry->system) {
            attach_control(c, win, bound.entry->atom, info.param, info.width);
            info.height = control_height(win, info.height);
        }
        win->outer = win->screen = placed(info.x, info.y, info.width, info.height);
        win->area = {0, 0, win->outer.right - win->outer.left, win->outer.bottom - win->outer.top};
        // Only the host main thread creates (hidden) AppKit views. Windows
        // of other threads and message-only windows are CoreGraphics only.
        const auto pixels = backing(win->area.right, win->area.bottom);
        win->surface = std::make_unique<offscreen::Surface>(pixels.x, pixels.y,
            child && parent ? parent->surface.get() : nullptr, info.x, info.y, message_only);
        Scratch page(c.memory);
        c.memory.write(page.address, info);
        {
            std::lock_guard lock(queue_mutex);
            windows.emplace(win->hwnd, win);
            hwnd.take();
            if (win->surface->appkit()) have_app = true;
        }
        ++stats.windows;
        relate_input(win, parent);
        if (auto& cbt = self(c).cbt; !cbt.empty()) {
            // HCBT_CREATEWND with CBT_CREATEWND { CREATESTRUCT*, hwndInsertAfter }.
            // A nonzero result prevents the window from being created.
            Scratch record(c.memory, 16);
            c.memory.write(record.address, page.address);
            c.memory.write(record.address + 8, Va{0});
            win->style = info.style & ~visible;
            win->extended = info.extended & ~0x80000u; // WS_EX_LAYERED comes later too
            if (next_hook(c, {&cbt, std::numeric_limits<Va>::max()}, 3, win->hwnd, record.address)) {
                remove(c, win, true);
                return 0;
            }
            if (win->destroying) return 0;
            win->style = full_style & ~visible;
            win->extended = full_extended;
            // The hook may move and size the window.
            const auto changed = c.memory.read<CreateInfo>(page.address);
            info.x = changed.x, info.y = changed.y, info.width = changed.width, info.height = changed.height;
            win->outer = win->screen = placed(info.x, info.y, info.width, info.height);
            win->area = {0, 0, win->outer.right - win->outer.left, win->outer.bottom - win->outer.top};
        }
        const Word state = child ? 0 : win->style & (minimized | maximized);
        if (sizable(win->style)) {
            // CREATESTRUCT keeps the size the program asked for.
            win->outer = {};
            int width = info.width, height = info.height;
            const auto l = limits(c, win);
            if (win->destroying) return 0;
            clamp_size(l, width, height);
            win->outer = placed(info.x, info.y, width, height);
        }
        if (state) {
            win->normal = win->outer;
            win->outer = state_rect(c, win, state);
            if (win->destroying) return 0;
        }
        set_client(win, win->outer);
        c.memory.write(page.address, info);
        if (!send(c, win, nc_create, 0, page.address)) {
            remove(c, win, true);
            return 0;
        }
        if (win->destroying) return 0;
        // Only now do the parent and the siblings see it. MFC's splitter takes
        // the edge from its parent during WM_NCCREATE. The parent then lays out
        // its children, and this one is not ready for a size.
        if (std::ranges::find(order, win->hwnd) == order.end())
            order.insert(child && !(win->style & maximized) ? order.end() : order.begin(), win->hwnd);
        const auto client = client_rect(c, win, win->outer);
        if (win->destroying) return 0;
        set_client(win, client);
        if (Word(send(c, win, create, 0, page.address)) == Word(-1)) {
            remove(c, win);
            return 0;
        }
        if (!win->destroying) send_size(c, win);
        if (!win->destroying) send_move(c, win);
        if (!win->destroying && show && !(win->style & visible)) {
            win->style |= visible;
            win->invalidate(win->area, true);
            send(c, win, wm_show_window, 1);
            show_activates(c, win);
        }
        if (!win->destroying) shell_notify(c, 1, win); // HSHELL_WINDOWCREATED
        if (!win->destroying && (win->extended & 0x40) && parent && parent->mdi) { // WS_EX_MDICHILD
            if (show && !(win->style & disabled)) mdi_activate(c, parent, win->hwnd);
            else mdi_windows(c, parent);
        }
        return win->destroying ? 0 : win->hwnd;
    }

    Va track(Call& c) {
        if (!c.arg(0) || c.memory.read<Word>(c.arg(0)) != sizeof(Tracking)) return fail(c, 87);
        auto request = c.memory.read<Tracking>(c.arg(0));
        if (request.flags & 0x40000000) { // TME_QUERY
            c.memory.write(c.arg(0), tracking);
            return 1;
        }
        auto win = window(request.hwnd);
        if (!win) return fail(c, 1400);
        if (request.flags & 0x80000000) { // TME_CANCEL
            if (tracking.hwnd == request.hwnd) {
                tracking.flags &= ~(request.flags & 3);
                if (!(tracking.flags & 3)) tracking = {};
            }
            return 1;
        }
        if (!(request.flags & 3) || (request.flags & ~0x13u)) return fail(c, 87);
        if (!shown(win) || !screen_rect(win).contains(pointer.x, pointer.y) || (request.flags & 0x10)) {
            if (request.flags & 2) post(c, request.hwnd, request.flags & 0x10 ? 0x2a2 : 0x2a3, 0, 0);
            tracking = {};
            return 1;
        }
        tracking = request;
        if (!tracking.hover || tracking.hover == 0xffffffff) tracking.hover = 400;
        hover_due = events::Timers::Clock::now() + events::Timers::Millis(tracking.hover);
        return 1;
    }

    // ---- Cross-thread sent messages ------------------------------------
    using Steady = std::chrono::steady_clock;

    // Wait for this thread's queue to change, without the USER lock. The
    // host main thread with AppKit waits for its (thread-safe) wakeup
    // events; every other thread waits on its queue's condition.
    void block(Call& c, ThreadQueue& q, Steady::time_point deadline) {
        if (c.stopping()) return;
        const auto now = Steady::now();
        // Always yield the lock briefly, even for a deadline already due.
        auto limit = deadline - now > wait_slice ? now + wait_slice : deadline;
        limit = std::max(limit, now + std::chrono::milliseconds(1));
        if (appkit_waits(q)) {
            receive(c, true, unsigned(std::chrono::ceil<std::chrono::milliseconds>(limit - now).count()));
            return;
        }
        const auto token = user.depth;
        user.depth = 0;
        user.owner.store({}, std::memory_order_relaxed);
        {
            std::unique_lock lock(user.mutex, std::adopt_lock);
            q.changed.wait_until(lock, limit);
            lock.release();
        }
        user.owner.store(std::this_thread::get_id(), std::memory_order_relaxed);
        user.depth = token;
    }

    // The receiver's answer. The first reply wins (ReplyMessage may give
    // it early); a SendMessageCallback result is queued for its sender.
    void complete(const TransferRef& t, Va result) {
        if (t->replied) return;
        t->result = result;
        t->replied = true;
        auto* sender = existing_queue(t->sender);
        if (!sender) return;
        if (t->kind == Transfer::callback && !t->failed) {
            sender->replies.push_back(t);
            sender->fresh |= 0x40; // QS_SENDMESSAGE
        }
        wake(*sender);
    }

    // Deliver one message that another thread sent to this one. It runs
    // the window procedure here, in the owner thread, and is never
    // returned to the GetMessage or PeekMessage caller.
    bool receive_sent(Call& c, ThreadQueue& q) {
        while (!q.incoming.empty()) {
            auto t = q.incoming.front();
            q.incoming.pop_front();
            if (t->abandoned || t->replied) continue; // the sender gave up
            if (t->kind == Transfer::activation) {
                settle_activation(c, t->hwnd);
                return true;
            }
            q.receiving.push_back(t);
            struct Pop {
                std::vector<TransferRef>& stack;
                ~Pop() { stack.pop_back(); }
            } pop{q.receiving};
            Va result{};
            auto win = window(t->hwnd);
            if (win && !win->destroying) result = send_local(c, win, t->id, t->w, t->l, t->ansi);
            else t->failed = true;
            complete(t, result);
            return true;
        }
        return false;
    }

    // SENDASYNCPROC(hwnd, message, data, result) for each completed
    // SendMessageCallback, called while this thread retrieves messages.
    bool deliver_reply(Call& c, ThreadQueue& q) {
        if (q.replies.empty()) return false;
        auto t = q.replies.front();
        q.replies.pop_front();
        if (t->proc) c.callback(t->proc, std::array<Va, 4>{t->hwnd, t->id, t->data, t->result});
        return true;
    }

    // Send to a window of another thread. SendMessage and
    // SendMessageTimeout block, answering messages sent to this thread
    // meanwhile so that two threads can send to each other (SMTO_BLOCK
    // opts out). Notifications and callbacks return at once.
    bool transfer(Call& c, const Hwnd& win, Word id, Va w, Va l, bool ansi, Transfer::Kind kind,
                  Word timeout, Word flags, Va* result, Va proc = 0, Va data = 0) {
        auto& me = self(c);
        const Word receiver = win->thread_id;
        auto t = std::make_shared<Transfer>();
        t->hwnd = win->hwnd;
        t->id = id;
        t->w = w;
        t->l = l;
        t->ansi = ansi;
        t->kind = kind;
        t->sender = me.id;
        t->proc = proc;
        t->data = data;
        auto& target = queue_of(receiver);
        target.incoming.push_back(t);
        target.fresh |= 0x40; // QS_SENDMESSAGE
        wake(target);
        if (kind != Transfer::send) return true;
        // SMTO_NOTIMEOUTIFNOTHUNG: no receiver here is ever reported hung.
        const auto deadline = timeout == ~0u || (flags & 8) ? Steady::time_point::max() :
            Steady::now() + std::chrono::milliseconds(timeout);
        for (;;) {
            if (t->replied) {
                if (result) *result = t->result;
                if (t->failed) {
                    c.error(1400);
                    return false;
                }
                return true;
            }
            if (!(flags & 1) && receive_sent(c, me)) continue;
            if (c.stopping() || Steady::now() >= deadline) {
                t->abandoned = true;
                if (auto* q = existing_queue(receiver)) std::erase(q->incoming, t);
                if (result) *result = 0;
                c.error(1460); // ERROR_TIMEOUT
                return false;
            }
            block(c, me, deadline);
        }
    }

    // ---- Posted messages ------------------------------------------------
    Va post_to(Call& c, ThreadQueue& q, Va hwnd, Word id, Va w, Va l, bool ansi) {
        if (acp::sync_only(id, w)) return fail(c,1159); // ERROR_MESSAGE_SYNC_ONLY
        if (q.posted.size() >= 10000) return fail(c, 1816);
        q.posted.emplace_back(Message{hwnd,id,0,w,l,now_ms(),pointer.x,pointer.y},ansi && acp::character(id));
        q.fresh |= queue_class(id);
        wake(q);
        return 1;
    }

    // Top-level windows that HWND_BROADCAST reaches (not message-only).
    std::vector<Hwnd> broadcast_targets() {
        std::vector<Hwnd> result;
        for (auto id : order)
            if (auto w = window(id); w && !w->destroying && !w->message_only && !w->parent) result.push_back(w);
        return result;
    }

    // A window's messages go to the queue of the thread that created it.
    // A null window posts a thread message to the calling thread.
    Va post(Call& c, Va hwnd, Word id, Va w, Va l,bool ansi=false) {
        if (hwnd == 0xffff) { // HWND_BROADCAST
            if (acp::sync_only(id, w)) return fail(c,1159);
            for (const auto& target : broadcast_targets())
                post_to(c, queue_of(target->thread_id), target->hwnd, id, w, l, ansi);
            return 1;
        }
        if (!hwnd) return post_to(c, self(c), 0, id, w, l, ansi);
        auto win = window(hwnd);
        if (!win) return fail(c, 1400);
        return post_to(c, queue_of(win->thread_id), hwnd, id, w, l, ansi);
    }

    bool check_list_row(Call& c,const GuiCommand& check) {
        Hwnd win;
        for (auto id : order) {
            auto candidate = window(id);
            if (candidate && candidate->list && !candidate->destroying && shown(candidate) &&
                enabled(candidate) && folded(candidate->name)==check.class_name) {
                win=std::move(candidate);
                break;
            }
        }
        if (!win) return false;
        // A subclass can re-enter GetMessage from LVM_GETITEMTEXTW. Keep
        // subsequent script actions pending until this observation finishes.
        Constructing observing(constructing);
        const int index=int(check.wparam);
        if (int(send(c,win,0x1004))<=index || win->destroying)
            throw std::runtime_error("list row missing at index "+std::to_string(index));
        constexpr int capacity=32768;
        Scratch page(c.memory,sizeof(lists::Item)+2*capacity);
        lists::Item item{};
        item.mask=1;
        item.index=index;
        item.text=page.address+sizeof(item);
        item.capacity=capacity;
        c.memory.write(page.address,item);
        c.memory.write(item.text,char16_t(0xffff));
        // LVM_GETITEMTEXTW is unavailable in LVS_OWNERDATA. In that case
        // use LVM_GETITEMW, which asks the parent via LVN_GETDISPINFOW.
        bool valid{};
        if (win->list->owner) {
            valid=send(c,win,0x104b,0,page.address)!=0;
            item.text=c.memory.read<lists::Item>(page.address).text;
        } else {
            auto n=send(c,win,0x1073,check.wparam,page.address);
            valid=n==check.expected_row->size();
        }
        if (!valid || win->destroying || !item.text || c.wide(item.text,capacity)!=*check.expected_row)
            throw std::runtime_error("list row text mismatch at index "+std::to_string(index));
        return true;
    }

    // An ANSI pump sees one byte per WM_CHAR. A no-remove peek must
    // neither consume the UTF-16 source nor enqueue its continuation bytes.
    bool copy_event(Call& c,ThreadQueue& q,Va output,Message m,bool ansi,bool remove,Va following) {
        if (!ansi || !acp::character(m.id)) {
            c.memory.write(output,m);
            return false;
        }
        std::u16string text(1,char16_t(m.w));
        bool pair=acp::high(text[0]) && acp::low(char16_t(following));
        if (pair) text.push_back(char16_t(following));
        auto bytes=acp::encode(text);
        m.w=std::uint8_t(bytes.front());
        c.memory.write(output,m);
        if (remove) for (std::size_t n=1;n<bytes.size();++n) {
            m.w=std::uint8_t(bytes[n]);
            q.pending_bytes.push_back(m);
        }
        return pair;
    }

    bool script_eligible(const GuiCommand& item, const Hwnd& win) {
        return win && !win->destroying && shown(win) && enabled(win) &&
               (item.target != GuiCommand::Target::Class || folded(win->name) == item.class_name);
    }

    // Notification area icons, by owner window and identifier or by GUID.
    struct TrayIcon {
        Va hwnd{};
        Word id{};
        std::array<std::byte,16> guid{};
        bool by_guid{};
        Word callback{}, version{};
    };
    std::vector<TrayIcon> tray;

    TrayIcon* tray_icon() {
        for (auto& icon : tray)
            if (auto win = window(icon.hwnd); win && !win->destroying && icon.callback) return &icon;
        return nullptr;
    }

    // What the shell posts when a mouse button is clicked on an icon.
    // Version 4 icons get the position and a combined event and identifier.
    void click_tray(Word release) {
        const auto icon = *tray_icon();
        auto notify = [&](Word event) {
            if (icon.version >= 4)
                enqueue(icon.hwnd, icon.callback, packed(pointer), Va(event) | Va(icon.id & 0xffff) << 16);
            else enqueue(icon.hwnd, icon.callback, icon.id, event);
        };
        notify(release - 1); // WM_LBUTTONDOWN, WM_RBUTTONDOWN
        notify(release);
        if (release == 0x202 && icon.version >= 3) notify(0x400);      // NIN_SELECT
        if (release == 0x205 && icon.version >= 4) notify(0x7b);       // WM_CONTEXTMENU
    }

    // The window a script action would be delivered to now, if any.
    Va script_target(const GuiCommand& item) {
        if (item.target == GuiCommand::Target::Tray) {
            const auto* icon = tray_icon();
            return icon ? icon->hwnd : 0;
        }
        if (item.target == GuiCommand::Target::Title) {
            for (const auto& [id, win] : windows)
                if (!is_child(win->style) && win->title == item.class_name && script_eligible(item, win)) return id;
            return 0;
        }
        if (item.target == GuiCommand::Target::Focus)
        {
            const Va focus = input_of(foreground_thread).focus;
            return script_eligible(item, window(focus)) ? focus : 0;
        }
        if (item.target == GuiCommand::Target::Class) {
            for (auto id : order) if (script_eligible(item, window(id))) return id;
            return 0;
        }
        // Windows are visited in creation order. Prefer the oldest visible
        // unowned top-level window over any transient popup.
        const auto all = by_age();
        for (const auto& win : all) {
            if (win->parent || win->owner || win->message_only) continue;
            if (script_eligible(item, win)) return win->hwnd;
            // A window disabled by a modal dialog it owns: input goes to
            // the newest enabled popup it owns, as a click on it would.
            if (!win->destroying && shown(win) && !enabled(win))
                for (auto it = all.rbegin(); it != all.rend(); ++it)
                    if ((*it)->owner == win->hwnd && script_eligible(item, *it)) return (*it)->hwnd;
        }
        return 0;
    }

    // GetQueueStatus classes of a queued message.
    static Word queue_class(Word id) {
        if (id >= 0x100 && id <= 0x109) return 0x1;    // QS_KEY
        if (id == 0x200) return 0x2;                   // QS_MOUSEMOVE
        if (id >= 0x201 && id <= 0x20e) return 0x4;    // QS_MOUSEBUTTON
        if (id == 0x113) return 0x10;                  // QS_TIMER
        if (id == 0x312) return 0x80;                  // QS_HOTKEY
        if (id == raw_input::wm_input) return 0x400;   // QS_RAWINPUT
        return 0x108;                                  // QS_POSTMESSAGE | QS_ALLPOSTMESSAGE
    }

    // Classes of messages already in a thread's posted queue.
    Word posted_classes(const ThreadQueue& q) {
        Word bits = q.pending_bytes.empty() ? 0 : 0x1u;
        for (const auto& m : q.posted) bits |= queue_class(m.id);
        return bits;
    }

    // A window timer set by a control without naming a thread fires in
    // the thread that owns its window.
    Word timer_thread(const events::Timers::Key& key, const events::Timers::Timer& timer) {
        if (timer.thread) return timer.thread;
        auto win = window(key.first);
        return win ? win->thread_id : 0;
    }

    // A window of the calling thread, or of a thread whose input it is
    // attached to (AttachThreadInput), in either direction.
    bool shares_input(Call& c, const Hwnd& win) {
        return !c.has_thread() || win->thread_id == c.thread_id() ||
               queue_of(win->thread_id).input == queue_of(c.thread_id()).input;
    }

    void share_input(ThreadQueue& source, ThreadQueue& target) {
        const auto old = source.input, shared = target.input;
        if (old == shared) return;
        auto keep = *shared, other = *old;
        if (queue_of(foreground_thread).input == old || !keep.active) std::swap(keep, other);
        *shared = keep;
        for (auto& [id, q] : queues) if (q->input == old) q->input = shared;
    }

    // A window whose parent or owner belongs to another thread attaches the
    // two threads to each other. SDL draws in such a child window.
    void relate_input(const Hwnd& win, const Hwnd& other) {
        if (!other || win->thread_id == other->thread_id || win->message_only || other->message_only) return;
        auto* source = existing_queue(win->thread_id);
        auto* target = existing_queue(other->thread_id);
        if (!source || !target) return;
        related.insert({win->thread_id, other->thread_id});
        share_input(*source, *target);
    }

    // AttachThreadInput. Attached threads share one input state. The
    // foreground thread's windows stay active in it.
    Va attach_input(Call& c, Word from, Word to, bool attach) {
        auto* source = existing_queue(from);
        auto* target = existing_queue(to);
        if (!source || !target || from == to) return fail(c, 87);
        if (attach) {
            attachments.insert({from, to});
            share_input(*source, *target);
            return 1;
        }
        if (!attachments.erase({from, to})) return fail(c, 87);
        // Threads that no pair links to `from` any more keep the old state.
        std::set<Word> reached{from};
        for (bool grew = true; grew;) {
            grew = false;
            for (auto* links : {&attachments, &related})
                for (const auto& [a, b] : *links) {
                    if (reached.contains(a) && reached.insert(b).second) grew = true;
                    if (reached.contains(b) && reached.insert(a).second) grew = true;
                }
        }
        if (reached.contains(to)) return 1;
        const auto shared = source->input;
        auto own = std::make_shared<InputState>();
        for (auto member : {&InputState::active, &InputState::focus, &InputState::capture})
            if (auto win = window((*shared).*member); win && reached.contains(win->thread_id))
                std::swap((*shared).*member, (*own).*member);
        for (auto id : reached) if (auto* q = existing_queue(id)) q->input = own;
        return 1;
    }

    bool owned_by(Va hwnd, Word thread) {
        auto win = window(hwnd);
        return win && win->thread_id == thread;
    }

    // The next script action is for this window or one inside it.
    bool awaits_script(Va hwnd) {
        if (commands.empty() || commands.front().expected_row || commands.front().target == GuiCommand::Target::Tray) return false;
        for (auto win = window(staged ? staged->hwnd : script_target(commands.front())); win; win = window(win->parent))
            if (win->hwnd == hwnd) return true;
        return false;
    }

    // The window a pending script action would go to, if `thread` owns it.
    bool script_ready(Word thread) {
        if (constructing || commands.empty() || script_gated()) return false;
        auto& item = commands.front();
        if (item.expected_row && !item.delay) return true;
        if (staged) return owned_by(staged->hwnd, thread);
        const auto target = script_target(item);
        if (!target || !owned_by(target, thread)) return false;
        if (!item.delay) return true;
        const auto now = std::chrono::steady_clock::now();
        if (!script_due) script_due = now + std::chrono::milliseconds(item.delay);
        if (now < *script_due) return false;
        script_due.reset();
        item.delay = 0;
        return true;
    }

    // Paint, due timers and deliverable script actions are generated on
    // demand by GetMessage, so they are reported while they are pending.
    // Each belongs to the thread that owns the window or set the timer.
    Word level_classes(Word thread) {
        Word bits = 0;
        for (const auto& [id, win] : windows)
            if (win->thread_id == thread && shown(win) && !locked(win) &&
                (!win->dirty.empty() || win->internal_paint || win->frame_dirty)) {
                bits |= 0x20; // QS_PAINT
                break;
            }
        const auto now = events::Timers::Clock::now();
        for (const auto& [key, timer] : timers.pending)
            if (timer.due <= now && timer_thread(key, timer) == thread) { bits |= 0x10; break; }
        if (script_ready(thread)) {
            const auto& item = commands.front();
            const bool key = item.message >= 0x100 && item.message <= 0x109;
            bits |= key ? 0x1u : 0x108u;
        }
        if (auto* q = existing_queue(thread); q && (!q->incoming.empty() || !q->replies.empty()))
            bits |= 0x40; // QS_SENDMESSAGE
        return bits;
    }

    // The earliest time a timer or hover notification of this thread is due.
    events::Timers::Clock::time_point next_due(Word thread) {
        auto wake = events::Timers::Clock::time_point::max();
        for (const auto& [key, timer] : timers.pending)
            if (timer_thread(key, timer) == thread) wake = std::min(wake, timer.due);
        if ((tracking.flags & 1) && owned_by(tracking.hwnd, thread)) wake = std::min(wake, hover_due);
        return wake;
    }

    // MsgWaitForMultipleObjects(Ex). `poll` waits for the kernel handles
    // for a number of milliseconds and returns the Win32 wait result.
    // Messages sent by other threads are reported (QS_SENDMESSAGE), not
    // delivered: the caller's next PeekMessage or GetMessage does that.
    Va wait_for_input(Call& c, Word count, Word mask, Word flags, Word timeout,
                      const std::function<Va(Word)>& poll) {
        constexpr Va failed = 0xffffffff, timed_out = 258;
        if ((mask & ~0x1dffu) || (flags & ~7u)) return fail(c, 87, failed);
        using Clock = events::Timers::Clock;
        auto& q = self(c);
        const Word me = q.id;
        const bool all = flags & 1, available = flags & 4;
        const auto start = Clock::now();
        const auto deadline = timeout == ~0u ? Clock::time_point::max() : start + std::chrono::milliseconds(timeout);
        auto step = std::chrono::milliseconds(1);
        // Kernel waits (and the APCs an alertable one runs) never hold USER.
        auto polled = [&](Word milliseconds) {
            Unlocked outside(user);
            return poll(milliseconds);
        };
        for (;;) {
            if (poll && !all) {
                const auto result = polled(0);
                if (result != timed_out) return result;
            }
            if (appkit_waits(q)) receive(c, false);
            Word input = level_classes(me) | q.fresh;
            if (available) input |= posted_classes(q);
            if (input & mask) {
                // MWMO_WAITALL needs every handle signalled at the same time.
                if (!all || !poll) return count;
                const auto result = polled(0);
                if (result < count) return count;
                if (result != timed_out) return result;
            }
            const auto now = Clock::now();
            if (now >= deadline || c.stopping()) return timed_out;
            auto wake = std::min(deadline, next_due(me));
            if (poll) {
                wake = std::min(wake, now + step);
                step = std::min(step * 2, std::chrono::milliseconds(16));
            } else if (wake == Clock::time_point::max() && !appkit_waits(q) && commands.empty() && !others_alive()) {
                // Nothing in this process can produce input: no handles,
                // timers, script or other thread remain (GetMessage fails
                // the same way).
                return fail(c, 1444, failed);
            } else if (!commands.empty()) wake = std::min(wake, now + std::chrono::milliseconds(16));
            if (script_idle(q)) continue;
            block(c, q, wake);
        }
    }

    std::function<void(const InputEvent&)> observe_input;
    void observed(InputEvent event) {
        event.foreground = foreground;
        event.system = event.key == 0x12 || event.key == 0xa4 || event.key == 0xa5 || (keyboard.keys[0x12] & 128 && !(keyboard.keys[0x11] & 128));
        raw.publish(*this, event);
        if (observe_input) observe_input(event);
    }
    // No message is made of input that a program reads from the device.
    // What the services say about keys and buttons still follows it.
    bool silenced(Word id, Va w) {
        if (!raw.silences(id, foreground)) return false;
        keyboard.consume(id, w);
        if (id >= 0x200 && id <= 0x20e) hold_buttons(Word(w));
        return true;
    }
    void hold_buttons(Word state) {
        keyboard.keys[1] = state & 1 ? 128 : 0;
        keyboard.keys[2] = state & 2 ? 128 : 0;
        keyboard.keys[4] = state & 16 ? 128 : 0;
    }
    void forget_movement() {
        for (auto& [id, q] : queues)
            std::erase_if(q->posted, [](const Posted& m) { return m.id == 0x200 || m.id == 0xa0; });
    }
    void observed_key(Word vk, bool up) {
        const auto scan = events::Keyboard::map(vk, 4);
        observed({.kind = InputEvent::Kind::Key, .key = vk, .scan = scan & 255, .extended = scan > 255, .up = up});
    }

    // SendInput, keybd_event and mouse_event inject into the GUI queue.
    void inject_key(Word vk, Word scan, Word flags) {
        last_input = now_ms();
        if (!(flags & 4))
            observed({.kind = InputEvent::Kind::Key, .key = flags & 8 ? events::Keyboard::map(scan, 1) : vk & 255,
                      .scan = scan & 255, .extended = bool(flags & 1), .up = bool(flags & 2), .injected = true});
        auto win = window(input_of(foreground_thread).focus);
        if (!win || win->destroying) win = window(foreground);
        if (!win || win->destroying) return;
        const bool up = flags & 2;                     // KEYEVENTF_KEYUP
        if (flags & 4) {                               // KEYEVENTF_UNICODE
            const Word bits = 1 | (scan << 16) | (up ? 0xc0000000u : 0);
            return enqueue(win->hwnd, 0x100 + unsigned(up), 0xe7, bits); // VK_PACKET
        }
        if (flags & 8) vk = events::Keyboard::map(scan, 1); // KEYEVENTF_SCANCODE: MAPVK_VSC_TO_VK
        else if (!scan) scan = events::Keyboard::map(vk, 0); // MAPVK_VK_TO_VSC
        vk &= 0xff;
        if (!vk) return;
        const bool system = vk == 0x12 || vk == 0xa4 || vk == 0xa5 || (keyboard.keys[0x12] & 128);
        Word bits = 1 | ((scan & 255) << 16) | ((flags & 1) ? 1u << 24 : 0); // KEYEVENTF_EXTENDEDKEY
        if (system && !(keyboard.keys[0x11] & 128)) bits |= 1u << 29;
        if (up || (keyboard.keys[vk] & 128)) bits |= 1u << 30;
        if (up) bits |= 1u << 31;
        enqueue(win->hwnd, ((bits & (1u << 29)) ? 0x104 : 0x100) + unsigned(up), vk, bits);
    }

    // The window that receives mouse input at the pointer.
    Va pointer_target() {
        const Va held = input_of(foreground_thread).capture;
        return held ? held : hit_test(pointer.x, pointer.y);
    }

    void inject_mouse(int dx, int dy, Word data, Word flags) {
        last_input = now_ms();
        const auto before = pointer;
        bool moved = false;
        if (flags & 1) { // MOUSEEVENTF_MOVE
            Point target{pointer.x + dx, pointer.y + dy};
            if (flags & 0x8000) { // MOUSEEVENTF_ABSOLUTE: 0..65535 over the primary screen
                const auto screen = screen_bounds();
                target = {int(std::int64_t(dx) * (screen.right - screen.left) / 65536) + screen.left,
                          int(std::int64_t(dy) * (screen.bottom - screen.top) / 65536) + screen.top};
            }
            moved = update_pointer(target);
            if (flags & 0x8000) { dx = pointer.x - before.x; dy = pointer.y - before.y; }
        } else dx = dy = 0;
        const auto mask = [&](Word left) { // from the flag for the left button
            return Word(bool(flags & left)) | Word(bool(flags & left << 2)) << 1 | Word(bool(flags & left << 4)) << 2 |
                   (flags & left << 6 ? (data & 3) << 3 : 0);
        };
        observed({.kind = InputEvent::Kind::Mouse, .dx = dx, .dy = dy, .wheel = flags & 0x800 ? int(data) : 0,
                  .tilt = flags & 0x1000 ? int(data) : 0, .injected = true, .pressed = mask(2), .released = mask(4)});
        if (moved) announce_move();
        auto win = window(pointer_target());
        if (!win || win->destroying) return;
        const Word modifiers = (keyboard.keys[0x10] & 128 ? 4u : 0u) | (keyboard.keys[0x11] & 128 ? 8u : 0u);
        struct Button { Word down, up, mask, message; };
        constexpr Button buttons[]{{2, 4, 1, 0x201}, {8, 0x10, 2, 0x204}, {0x20, 0x40, 16, 0x207}};
        for (const auto& b : buttons) {
            if (flags & b.down) {
                mouse_buttons |= b.mask;
                enqueue_mouse(win, b.message, mouse_buttons | modifiers);
            }
            if (flags & b.up) {
                mouse_buttons &= ~b.mask;
                enqueue_mouse(win, b.message + 1, mouse_buttons | modifiers);
            }
        }
        if (flags & 0x800) enqueue(win->hwnd, 0x20a, mouse_buttons | modifiers | (data << 16), packed(pointer));
        if (flags & 0x1000) enqueue(win->hwnd, 0x20e, mouse_buttons | modifiers | (data << 16), packed(pointer));
    }

    Va queue_request(std::string_view name, Call& c) {
        auto& q = self(c);
        if (name == "GetQueueStatus") {
            const Word wanted = Word(c.arg(0));
            if (wanted & ~0x1dffu) return fail(c, 1004); // ERROR_INVALID_FLAGS
            const Word level = level_classes(q.id);
            Word now = posted_classes(q) | level;
            Word added = q.fresh | (level & ~q.reported_levels);
            q.fresh = 0;
            q.reported_levels = level;
            return ((now & wanted) << 16) | (added & wanted);
        }
        if (name == "GetInputState") return ((posted_classes(q) | level_classes(q.id)) & 0x5) != 0;
        if (name == "ReplyMessage") {
            // Answer the message another thread sent, which this thread is
            // processing now; the sender continues with this result. A
            // notification has no waiting sender but is answered alike.
            if (q.receiving.empty()) return 0;
            const auto t = q.receiving.back();
            if (t->replied) return 0;
            complete(t, c.arg(0));
            return 1;
        }
        if (name == "InSendMessageEx" || name == "InSendMessage") {
            // ISMEX_SEND 1, ISMEX_NOTIFY 2, ISMEX_CALLBACK 4, ISMEX_REPLIED 8.
            Word state = 0;
            if (!q.receiving.empty()) {
                const auto& t = *q.receiving.back();
                state = t.kind == Transfer::send ? 1 : t.kind == Transfer::notify ? 2 : 4;
                if (t.replied) state |= 8;
            }
            // InSendMessage: any message another thread sent, answered or not.
            return name == "InSendMessage" ? state != 0 : state;
        }
        if (name == "AttachThreadInput") {
            return attach_input(c, Word(c.arg(0)), Word(c.arg(1)), Word(c.arg(2)) != 0);
        }
        if (name == "keybd_event") {
            inject_key(Word(c.arg(0)) & 0xff, Word(c.arg(1)) & 0xff, Word(c.arg(2)));
            return 0;
        }
        if (name == "mouse_event") {
            inject_mouse(int(c.arg(1)), int(c.arg(2)), Word(c.arg(3)), Word(c.arg(0)));
            return 0;
        }
        // SendInput(count, INPUT*, cbSize): INPUT is a type tag and a union.
        const Word count = Word(c.arg(0));
        if (Word(c.arg(2)) != 40 || (count && !c.arg(1))) return fail(c, 87);
        Word sent = 0;
        for (Word i = 0; i < count; ++i) {
            const Va at = c.arg(1) + Va(i) * 40;
            const Word type = c.memory.read<Word>(at);
            if (type == 0) {
                struct Mouse { int dx, dy; Word data, flags, time, pad; Va extra; };
                const auto m = c.memory.read<Mouse>(at + 8);
                inject_mouse(m.dx, m.dy, m.data, m.flags);
            } else if (type == 1) {
                struct Key { std::uint16_t vk, scan; Word flags, time, pad; Va extra; };
                const auto k = c.memory.read<Key>(at + 8);
                inject_key(k.vk, k.scan, k.flags);
            } else if (type != 2) return sent ? sent : fail(c, 87); // INPUT_HARDWARE has no effect
            ++sent;
        }
        return sent;
    }

    // TRANSMUTE_LOG_DIALOGS also shows which window each scripted action
    // reached, with the text of its visible children.
    static bool logs_dialogs() {
        static const bool enabled = std::getenv("TRANSMUTE_LOG_DIALOGS") != nullptr;
        return enabled;
    }
    void log_script(const GuiCommand& item, Va hwnd) {
        auto win = window(hwnd);
        if (!logs_dialogs() || !win) return;
        std::fprintf(stderr, "script: message %#x to %#llx %s \"%s\" %dx%d\n", item.message,
                     static_cast<unsigned long long>(hwnd), utf8(win->name).c_str(), utf8(win->title).c_str(),
                     win->area.right, win->area.bottom);
        for (const auto& child : children_of(hwnd))
            if (shown(child))
                std::fprintf(stderr, "script:   %s id %u \"%s\"\n", utf8(child->name).c_str(), Word(child->menu),
                             utf8(child->edit ? child->edit->state.text : child->title).c_str());
    }

    bool script_observed{}; // the devices know of the key in front
    bool scripted_message(Call& c, Va output, bool remove,bool ansi) {
        // A script action goes to the thread that owns its target window.
        auto& q = self(c);
        if (!script_ready(q.id)) return false;
        // Assertions are observations, not input. Never enqueue the guest
        // pointer to a temporary LVITEM or alter a staged PM_NOREMOVE event.
        while (!commands.empty() && commands.front().expected_row && !commands.front().delay) {
            if (!check_list_row(c,commands.front())) return false;
            commands.pop_front();
        }
        if (commands.empty() || commands.front().delay) return false;
        const auto& item = commands.front();
        if (item.target == GuiCommand::Target::Tray) {
            log_script(item, script_target(item));
            click_tray(item.message);
            commands.pop_front();
            return false; // the caller finds the posted messages
        }
        // A PM_NOREMOVE observation retains the same target and time unless
        // the application destroys or hides the target before removal.
        if (staged && !script_eligible(item, window(staged->hwnd))) staged.reset();
        if (!staged) {
            const Va hwnd = script_target(item);
            if (!hwnd || !owned_by(hwnd, q.id)) return false;
            const Va flags = item.message == 0x101 ? 0xc0000001u :
                             item.message == 0x100 || item.message == 0x102 ? 1 : 0;
            staged = Message{hwnd, item.message, 0, item.wparam, flags, now_ms()};
            log_script(item, hwnd);
            // Whoever reads the device learns of a key first.
            if (item.message == 0x100 || item.message == 0x101) {
                const auto waiting = q.posted.size();
                if (!std::exchange(script_observed, true)) observed_key(Word(item.wparam), item.message == 0x101);
                if (silenced(item.message, item.wparam)) {
                    staged.reset();
                    script_observed = false;
                    commands.pop_front();
                    return false;
                }
                if (q.posted.size() != waiting) return false; // WM_INPUT comes before the message
            }
        }
        Va following{};
        if (commands.size()>1 && commands[1].target==item.target &&
            commands[1].class_name==item.class_name && commands[1].message==item.message && !commands[1].delay)
            following=commands[1].wparam;
        auto pair=copy_event(c,q,output,*staged,ansi,remove,following);
        q.message_time = staged->time;
        if (remove) {
            if (staged->id == 0x10) {
                script_gate = q.id;
                script_gate_until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            }
            keyboard.consume(staged->id, staged->w);
            script_observed = false;
            staged.reset();
            commands.pop_front();
            if (pair) commands.pop_front();
        }
        return true;
    }

    Hwnd presented_root() {
        auto eligible = [](const Hwnd& win) {
            return win && !win->destroying && !win->area.empty() && !win->message_only &&
                   !win->parent && (win->style & (visible|minimized|disabled)) == visible;
        };
        if (auto active = window(foreground); eligible(active)) return active;
        for (const auto& win : by_age())
            if (!win->owner && eligible(win)) return win;
        // A modal dialog may disable its owner.
        for (auto id : order) if (auto win = window(id); eligible(win)) return win;
        return {};
    }

    void publish() {
        if (!endpoint || constructing) return;
        auto top = presented_root();
        if (!top) {
            if (!composition.empty()) {
                composition.clear();
                mirror_title.clear();
                std::vector<std::byte>().swap(mirror_frame);
                endpoint->publish({});
            }
            return;
        }
        // Compose each subtree from back to front and clip it to every
        // ancestor. Reuse this exact ordering for front-to-back hit tests.
        std::map<Va, std::vector<Hwnd>> children;
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            const auto win = window(*it);
            if (win && !win->destroying && win->parent && (win->style & visible))
                children[win->parent].push_back(win);
        }
        std::vector<Layer> layers;
        auto collect = [&](auto&& visit, const Hwnd& win, Rect bounds, Rect clip) -> void {
            layers.push_back({win->hwnd, win->surface->revision(), bounds, clip});
            auto found = children.find(win->hwnd);
            if (found == children.end()) return;
            for (const auto& child : found->second) {
                const auto area = shifted(child->screen, bounds.left, bounds.top);
                const auto visible_area = intersection(area, clip);
                if (!visible_area.empty()) visit(visit, child, area, visible_area);
            }
        };
        collect(collect, top, top->area, top->area);
        const bool pointing = pointer_visible();
        if (composition == layers && mirror_title == top->title && mirror_pointer == pointing) return;
        mirror_pointer = pointing;
        const auto width = unsigned(top->area.right), height = unsigned(top->area.bottom);
        const auto stride = std::size_t(width)*4;
        const auto needed = stride*height;
        if (mirror_frame.capacity() > std::max<std::size_t>(needed * 4, 256 * 1024))
            std::vector<std::byte>(needed).swap(mirror_frame);
        else mirror_frame.resize(needed);
        for (const auto& layer : layers) {
            const auto origin = layer.clip.top*stride + layer.clip.left*4;
            const auto source = shifted(layer.clip, -layer.bounds.left, -layer.bounds.top);
            window(layer.hwnd)->surface->read_rgba(source, std::span(mirror_frame).subspan(origin), stride);
        }
        composition = std::move(layers);
        mirror_title = top->title;
        endpoint->publish({top->hwnd, width, height, mirror_title, mirror_frame, pointing});
    }

    static Word packed(Point pt) { return (Word(pt.x) & 0xffff) | (Word(pt.y) << 16); }

    // Input goes to the queue of the thread that owns the target window.
    // Coalesce only adjacent moves to one HWND.
    void enqueue(Va hwnd, Word id, Va w, Va l) {
        auto win = window(hwnd);
        if (!win || silenced(id, w)) return;
        auto& q = queue_of(win->thread_id);
        auto& queue = q.posted;
        Message event{hwnd, id, 0, w, l, now_ms(), pointer.x, pointer.y};
        if (id == 0x200 && !queue.empty() && queue.back().hwnd == hwnd && queue.back().id == id)
            queue.back() = event;
        else if (queue.size() < 10000) queue.push_back(event);
        q.fresh |= queue_class(id);
        // The main thread injecting its own input is not waiting for it.
        wake(q, !(q.main && offscreen::main_thread()));
    }

    Point local_pointer(Rect bounds) const {
        return {int(Word(pointer.x) - Word(bounds.left)), int(Word(pointer.y) - Word(bounds.top))};
    }

    // The WM_NCHITTEST code for a screen position.
    Word hit_code(const Hwnd& win, Point at) {
        const auto whole = window_rect(win), client = screen_rect(win);
        if (!whole.contains(at.x, at.y)) return 0;                  // HTNOWHERE
        if (client.contains(at.x, at.y)) return 1;                  // HTCLIENT
        const auto edge = border(win);
        const bool left = at.x < whole.left + edge.left, right = at.x >= whole.right - edge.right;
        const bool top = at.y < whole.top + edge.top, bottom = at.y >= whole.bottom - edge.bottom;
        if (left || right || top || bottom) {
            if (!(win->style & 0x40000) || (win->style & maximized)) return 18; // HTBORDER
            if (top) return left ? 13 : right ? 14 : 12;            // HTTOPLEFT, HTTOPRIGHT, HTTOP
            if (bottom) return left ? 16 : right ? 17 : 15;         // HTBOTTOMLEFT, HTBOTTOMRIGHT, HTBOTTOM
            return left ? 10 : 11;                                  // HTLEFT, HTRIGHT
        }
        const bool tool = win->extended & 0x80; // a small caption with only a close button
        const int caption = int(desktop::system_metric(tool ? 51 : 4, screen_bounds()));
        if ((win->style & 0xc00000) == 0xc00000 && at.y < whole.top + edge.top + caption) {
            if (!(win->style & 0x80000)) return 2;                  // HTCAPTION
            const int button = int(desktop::system_metric(tool ? 52 : 30, screen_bounds()));
            const int from_right = (whole.right - edge.right - 1 - at.x) / button;
            if (!tool && at.x < whole.left + edge.left + caption) return 3; // HTSYSMENU
            if (!from_right) return 20;                             // HTCLOSE
            if (tool) return 2;
            if (from_right == 1 && (win->style & 0x30000)) return 9; // HTMAXBUTTON
            if (from_right == 2 && (win->style & 0x30000)) return 8; // HTMINBUTTON
            return 2;
        }
        if (at.y < client.top) return 5;                            // HTMENU
        if (at.y >= client.bottom && at.x >= client.right) return 4; // HTGROWBOX
        return at.y >= client.bottom ? 6 : 7;                       // HTHSCROLL, HTVSCROLL
    }

    // A mouse message for the window under the pointer. Outside the client
    // area it takes the WM_NC* form with a hit-test code and screen position.
    void enqueue_mouse(const Hwnd& win, Word id, Word keys) {
        const auto client = screen_rect(win);
        if (captured(win) || client.contains(pointer.x, pointer.y))
            enqueue(win->hwnd, id, keys, packed(local_pointer(client)));
        else enqueue(win->hwnd, id - 0x160, hit_code(win, pointer), packed(pointer));
    }

    Rect pointer_bounds() { return pointer_limit ? *pointer_limit : screen_bounds(); }

    bool update_pointer(Point desired) {
        const auto limit = pointer_bounds();
        desired.x = std::clamp(desired.x, limit.left, limit.right - 1);
        desired.y = std::clamp(desired.y, limit.top, limit.bottom - 1);
        if (desired.x == pointer.x && desired.y == pointer.y) return false;
        {
            std::lock_guard lock(queue_mutex); // A worker's PostMessage snapshots the pointer.
            pointer = desired;
        }
        if (auto win = window(tracking.hwnd)) {
            if (!shown(win) || !screen_rect(win).contains(pointer.x, pointer.y)) {
                if (tracking.flags & 2) enqueue(win->hwnd, 0x2a3, 0, 0); // WM_MOUSELEAVE
                tracking = {};
            } else if (tracking.flags & 1) {
                hover_due = events::Timers::Clock::now() + events::Timers::Millis(tracking.hover);
            }
        }
        return true;
    }

    void move_pointer(Point desired) {
        if (update_pointer(desired)) announce_move();
    }
    void announce_move() {
        auto win = window(pointer_target());
        if (!win || win->destroying) return;
        const Word modifiers = (keyboard.keys[0x10] & 128 ? 4u : 0u) | (keyboard.keys[0x11] & 128 ? 8u : 0u);
        enqueue_mouse(win, 0x200, mouse_buttons | modifiers);
    }

    Va cursor_request(std::string_view name, Call& c) {
        try {
            if (name == "SetCursorPos" || name == "SetPhysicalCursorPos") {
                move_pointer({int(c.arg(0)), int(c.arg(1))});
                return 1;
            }
            auto address = c.arg(0);
            if (name == "ClipCursor") {
                if (!address) pointer_limit.reset();
                else {
                    auto limit = intersection(c.memory.read<Rect>(address), screen_bounds());
                    if (limit.empty()) return fail(c, 87);
                    pointer_limit = limit;
                    move_pointer(pointer);
                }
                return 1;
            }
            if (!address) return fail(c, 87);
            if (name == "GetClipCursor") c.memory.write(address, pointer_bounds());
            else if (name == "GetCursorInfo") {
                struct CursorInfo { Word size, flags; Va handle; Point position; };
                static_assert(sizeof(CursorInfo) == 24);
                if (c.memory.read<Word>(address) != sizeof(CursorInfo)) return fail(c, 87);
                auto cursor = bitmaps.dispatch("GetCursor", c, {}).value();
                c.memory.write(address, CursorInfo{sizeof(CursorInfo), Word(cursor && pointer_visible()), cursor, pointer});
            } else c.memory.write(address, pointer);
            return 1;
        } catch (const MemoryFault&) { return fail(c, 998); }
    }

    bool pointer_visible() const { return cursor_shown && !(raw.own_mouse && raw.own_mouse == foreground); }

    void route(Call& c, const presentation::Input& input) {
        using presentation::Kind;
        if (composition.empty() || input.window != composition.front().hwnd) return;
        auto top = window(input.window);
        if (!top || top->destroying || !shown(top) || !enabled(top)) return;
        if (input.kind == Kind::Close) return enqueue(top->hwnd, close, 0, 0);
        if (input.kind == Kind::KeyDown || input.kind == Kind::KeyUp || input.kind == Kind::Character) {
            auto win = window(input_of(foreground_thread).focus);
            if (!win || win->destroying || !shown(win) || !enabled(win) || root(win) != top->hwnd) win = top;
            if (input.kind == Kind::Character) return enqueue(win->hwnd, 0x102, input.code & 0xffff, 1);
            if (!input.code || input.code > 255) return;
            const Word scan = events::Keyboard::map(input.code, 4);
            const bool up = input.kind == Kind::KeyUp;
            const bool system = input.code == 0x12 || (keyboard.keys[0x12] & 128);
            Word bits = 1 | ((scan & 255) << 16) | (scan > 255 ? 1u << 24 : 0);
            if (system) bits |= 1u << 29;
            if (up || input.repeat) bits |= 1u << 30;
            if (up) bits |= 1u << 31;
            observed_key(input.code, up);
            return enqueue(win->hwnd, (system ? 0x104 : 0x100) + unsigned(up), input.code, bits);
        }
        const auto before = pointer;
        update_pointer({int(Word(top->screen.left)+Word(input.x)), int(Word(top->screen.top)+Word(input.y))});
        const Word button = input.code < 3 ? 1u << input.code : 0;
        // At the edge of the screen a device still moves.
        const bool moved = input.dx || input.dy;
        observed({.kind = InputEvent::Kind::Mouse, .dx = moved ? input.dx : pointer.x - before.x, .dy = moved ? input.dy : pointer.y - before.y,
                  .wheel = input.kind == Kind::Wheel ? int(input.delta) : 0,
                  .tilt = input.kind == Kind::HorizontalWheel ? int(input.delta) : 0, .pressed = input.kind == Kind::Down ? button : 0,
                  .released = input.kind == Kind::Up ? button : 0});
        auto win = window(input_of(top).capture);
        if (!win || root(win) != top->hwnd) {
            win.reset();
            const auto pt = local_pointer(top->screen);
            for (auto it = composition.rbegin(); it != composition.rend(); ++it) {
                if (!it->clip.contains(pt.x, pt.y)) continue;
                auto candidate = window(it->hwnd);
                if (candidate && enabled(candidate) && shown(candidate) && !transparent(c, candidate, pointer.x, pointer.y)) {
                    win = candidate;
                    break;
                }
            }
        }
        if (!win || win->destroying) return;
        const auto modifiers = input.modifiers & 12u;
        if (input.kind == Kind::Wheel || input.kind == Kind::HorizontalWheel) {
            const auto flags = mouse_buttons | modifiers | (Word(input.delta) << 16);
            return enqueue(win->hwnd, input.kind == Kind::Wheel ? 0x20a : 0x20e, flags, packed(pointer));
        }
        Word id = 0x200;
        if (input.kind == Kind::Down || input.kind == Kind::Up) {
            constexpr Word masks[] = {1, 2, 16};
            if (input.code >= std::size(masks)) return;
            const auto mask = masks[input.code];
            id = 0x201 + input.code*3;
            if (input.kind == Kind::Down) {
                mouse_buttons |= mask;
                if (queue_of(top->thread_id).input != input_of_shared(c)) set_foreground(c, top, 2);
                else set_focus(c, win->hwnd);
                if (win->destroying) return;
            } else {
                mouse_buttons &= ~mask;
                ++id;
            }
        }
        enqueue(win->hwnd, id, mouse_buttons | modifiers, packed(local_pointer(screen_rect(win))));
    }

    void receive(Call& c, bool wait, unsigned timeout = ~0u) {
        if (!endpoint || constructing) {
            unsigned events;
            if (wait) {
                Unlocked outside(user);
                events = offscreen::receive(true, timeout);
            } else events = offscreen::receive(false, timeout);
            stats.appkit_events += events;
            return;
        }
        publish();
        std::vector<presentation::Input> inputs;
        unsigned events;
        if (wait) {
            Unlocked outside(user);
            events = endpoint->receive(true, timeout, inputs);
        } else events = endpoint->receive(false, timeout, inputs);
        stats.appkit_events += events;
        for (const auto& event : inputs) route(c, event);
    }

    Va next(Call& c, bool peek,bool ansi=false) {
        return retrieve(c, peek, ansi, c.arg(0), c.arg(1), Word(c.arg(2)), Word(c.arg(3)), peek ? c.arg(4) : 0);
    }

    Va retrieve(Call& c, bool peek, bool ansi, Va output, Va hwnd, Word first, Word last, Va flags) {
        const auto result = next(c, peek, ansi, false, output, hwnd, first, last, flags);
        // WH_GETMESSAGE sees each retrieved message (and may edit it) before
        // GetMessage or PeekMessage returns: HC_ACTION, PM_REMOVE or not.
        auto& q = self(c);
        if (result && result != Va(-1) && !q.get_message.empty())
            next_hook(c, {&q.get_message, std::numeric_limits<Va>::max()}, 0,
                      !peek || (flags & 1) ? 1 : 0, output);
        return result;
    }

    // WaitMessage blocks like GetMessage but leaves the message queued
    // (PM_NOREMOVE), writing the observation into private scratch.
    // Only the calling thread's queue, windows and timers are visible.
    Va next(Call& c, bool peek, bool ansi, bool wait, Va output, Va hwnd, Word first, Word last,
            Va flags) {
        if (hwnd && hwnd != Va(-1) && !window(hwnd)) return fail(c, 1400, peek ? 0 : Va(-1));
        auto& q = self(c);
        const Word me = q.id;
        auto match = [&](const Message& event) {
            if (event.id == quit) return true;
            if (first || last) if (event.id < first || event.id > last) return false;
            if (!hwnd) return true;
            if (hwnd == Va(-1)) return !event.hwnd;
            for (auto win = window(event.hwnd); win; win = window(win->parent))
                if (win->hwnd == hwnd) return true;
            return false;
        };
        q.fresh = 0;
        for (;;) {
            if (appkit_waits(q)) receive(c, false);
            // Messages sent by other threads, and SendMessageCallback
            // results, are delivered here before any posted message.
            if (receive_sent(c, q) || deliver_reply(c, q)) continue;
            if (q.orphans) { reap(c); continue; }
            {
                bool remove=!peek || (flags&1);
                auto& queue = q.posted;
                auto& pending_bytes = q.pending_bytes;
                if (ansi) {
                    auto byte=std::find_if(pending_bytes.begin(),pending_bytes.end(),match);
                    if (byte!=pending_bytes.end()) {
                        c.memory.write(output,*byte);
                        q.message_time=byte->time;
                        last_position={byte->x,byte->y};
                        if (remove) pending_bytes.erase(byte);
                        return 1;
                    }
                }
                auto found = std::find_if(queue.begin(), queue.end(), match);
                if (found != queue.end()) {
                    Message event=*found;
                    auto next=std::next(found);
                    auto adjacent=[&] {
                        return next!=queue.end() && next->id==event.id && next->hwnd==event.hwnd;
                    };
                    if (found->ansi && !ansi) {
                        acp::Decoder decoder;
                        auto units=decoder.take(std::uint8_t(event.w));
                        while (decoder.remaining && adjacent() && next->ansi &&
                               decoder.continuation(std::uint8_t(next->w))) {
                            decoder.append(units,std::uint8_t(next->w));
                            ++next;
                        }
                        event.w=units.empty() ? 0xfffd : units[0];
                        c.memory.write(output,event);
                        if (remove && units.size()==2) {
                            // Return the trailing UTF-16 unit on the next
                            // retrieval, at the same queue position.
                            auto trail=event;
                            trail.w=units[1];
                            *--next=Posted(trail);
                        }
                    } else {
                        Va following=adjacent() && !next->ansi ? next->w : 0;
                        if (copy_event(c,q,output,event,ansi && !found->ansi,remove,following)) ++next;
                    }
                    q.message_time = event.time;
                    last_input = now_ms();
                    last_position = {event.x, event.y};
                    if (remove) {
                        keyboard.consume(event.id, event.w);
                        if (event.id >= 0x200 && event.id <= 0x20e) hold_buttons(Word(event.w));
                        if (event.id == raw_input::wm_input) raw.taken(q.id, event.l);
                        queue.erase(found,next);
                    }
                    return peek || event.id != quit;
                }
            }
            // WM_PAINT has lower priority than posted messages. It remains
            // pending until BeginPaint or ValidateRect consumes the region.
            for (const auto& [id, win] : windows) {
                if (win->thread_id != me) continue;
                Message event{id, paint, 0, 0, 0, now_ms()};
                if (shown(win) && !locked(win) && (!win->dirty.empty() || win->internal_paint || win->frame_dirty) && match(event)) {
                    if (!peek || (flags & 1)) win->internal_paint = false;
                    c.memory.write(output, event);
                    q.message_time = event.time;
                    last_input = now_ms();
                    return 1;
                }
            }
            // WM_TIMER is generated on demand, after posted and paint
            // messages. A PM_NOREMOVE observation materializes a queued
            // message which survives a subsequent KillTimer.
            using Clock = events::Timers::Clock;
            auto deadline = Clock::time_point::max();
            auto candidate = timers.pending.end();
            for (auto it = timers.pending.begin(); it != timers.pending.end(); ++it) {
                if (it->second.due < deadline && timer_thread(it->first, it->second) == me &&
                    match({it->first.first, 0x113})) {
                    candidate = it;
                    deadline = it->second.due;
                }
            }
            auto now = Clock::now();
            if ((tracking.flags & 1) && owned_by(tracking.hwnd, me) && match({tracking.hwnd, 0x2a1})) {
                if (hover_due <= now) {
                    if (auto win = window(tracking.hwnd)) {
                        enqueue(tracking.hwnd, 0x2a1, mouse_buttons, packed(local_pointer(screen_rect(win))));
                    }
                    tracking.flags &= ~1u;
                    if (!(tracking.flags & 2)) tracking = {};
                    continue;
                }
                if (hover_due < deadline) { deadline = hover_due; candidate = timers.pending.end(); }
            }
            if (candidate != timers.pending.end() && deadline <= now) {
                auto& timer = candidate->second;
                Message event{candidate->first.first, 0x113, 0, candidate->first.second,
                              timer.callback, now_ms()};
                // Keep the period from the due time; a late timer fires
                // once, not once per missed period.
                timer.due += timer.interval;
                if (timer.due <= now) timer.due = now + timer.interval;
                if (peek && !(flags & 1)) {
                    q.posted.push_back(event);
                    q.fresh |= 0x10; // QS_TIMER
                }
                c.memory.write(output, event);
                q.message_time = event.time;
                return 1;
            }
            // Deliver at most one scalar guest message at an idle, unfiltered
            // pump. A filtered query must never materialize or consume input.
            // A thread that waits for one window gets what is meant for it.
            if ((!hwnd || (!peek && awaits_script(hwnd))) && !first && !last && (!peek || !(Word(flags) >> 16)) &&
                scripted_message(c,output,!peek || (flags&1),ansi)) return 1;
            if (!hwnd && !first && !last && !q.posted.empty()) continue; // a scripted tray click
            if (peek && !wait) return 0;
            if (c.stopping()) return peek ? 0 : fail(c, 1444, Va(-1));
            if (!appkit_waits(q) && deadline == Clock::time_point::max() && commands.empty() &&
                q.incoming.empty() && !others_alive()) return fail(c, 1444, Va(-1));
            if (script_idle(q)) continue;
            if (script_gate) deadline = std::min(deadline, script_gate_until);
            block(c, q, deadline);
        }
    }

    // The single-user prefix stores only the requested width and height.
    // Files serializes updates with other runners and atomically replaces
    // the record. Never use a host display identifier, path or preference.
    Word display_preference(std::optional<Rect> change = {}) {
        Rect value = files ? desktop::screen : display_state.saved;
        if (files) {
            try {
                using Dimensions = std::array<Word, 2>;
                files->update_state("display-v1", sizeof(Dimensions), [&](std::vector<std::byte>& bytes) {
                    if (!bytes.empty()) {
                        if (bytes.size() != sizeof(Dimensions)) throw FileError(1009, "invalid display record");
                        Dimensions dims;
                        std::memcpy(dims.data(), bytes.data(), bytes.size());
                        value = {0, 0, int(dims[0]), int(dims[1])};
                        if (!desktop::Display::valid(value)) throw FileError(1009, "invalid display dimensions");
                    }
                    if (!change) return false;
                    const Dimensions dims{Word(change->right), Word(change->bottom)};
                    bytes.resize(sizeof(dims));
                    std::memcpy(bytes.data(), dims.data(), sizeof(dims));
                    return true;
                });
            } catch (const FileError& e) { return e.code; }
        }
        display_state.saved = change.value_or(value);
        return 0;
    }

    Rect screen_bounds() {
        if (!display_state.initialized) {
            display_state.initialized = true;
            if (!display_preference()) display_state.active = display_state.saved;
        }
        return display_state.active;
    }

    Va change_display(Call& c, Rect target, Word flags) {
        using Display = desktop::Display;
        if (flags & Display::test) return 0;
        const bool resized = target != display_state.active && !(flags & Display::no_reset);
        // Prepare the new bitmap and clips before committing the preference.
        // No running application can observe a partially switched desktop.
        struct Clip { Dc* dc; Region system, visible; };
        std::vector<Clip> clips;
        std::unique_ptr<offscreen::Surface> bitmap;
        if (resized && desktop_dc) {
            try {
                bitmap = std::make_unique<offscreen::Surface>(target.right, target.bottom, nullptr, 0, 0, true);
                for (auto& [id, dc] : dcs) {
                    if (dc.window != desktop_dc) continue;
                    Region system{target};
                    if (dc.desktop_constraint) system = regions::combine(system, *dc.desktop_constraint, 1);
                    auto visible = dc.application ? regions::combine(system, *dc.application, 1) : system;
                    if (dc.meta) visible = regions::combine(visible, *dc.meta, 1);
                    clips.push_back({&dc, std::move(system), std::move(visible)});
                }
            } catch (const regions::Limit&) { return fail(c, 8, Display::failed); }
            catch (const std::bad_alloc&) { return fail(c, 8, Display::failed); }
            catch (const std::runtime_error&) { return fail(c, 8, Display::failed); }
        }
        if (flags & Display::update) {
            if (auto error = display_preference(target)) return fail(c, error, Display::not_updated);
        }
        if (!resized && !(flags & Display::reset)) return 0;
        if (bitmap) {
            desktop_dc->surface = std::move(bitmap);
            desktop_dc->area = target;
            for (auto& clip : clips) {
                clip.dc->system = std::move(clip.system);
                clip.dc->clip = std::move(clip.visible);
            }
        }
        display_state.active = target;
        if (resized) {
            pointer_limit.reset();
            move_pointer(pointer);
        }
        // WM_DISPLAYCHANGE is synchronous for top-level HWNDs and posted
        // to children. A callback can destroy windows or switch modes again.
        const auto revision = ++display_revision;
        const auto recipients = order;
        const auto dimensions = packed({target.right, target.bottom});
        for (auto id : recipients) {
            if (revision != display_revision) break;
            auto win = window(id);
            if (!win || win->destroying) continue;
            if (win->style & child_style) enqueue(id, 0x7e, desktop::depth, dimensions);
            else send(c, win, 0x7e, desktop::depth, dimensions);
        }
        return 0;
    }

    Va display_request(std::string_view name, Call& c) {
        using Display = desktop::Display;
        const bool wide = name.ends_with('W');
        const bool change = name.starts_with("Change");
        const bool extended = name.starts_with("ChangeDisplaySettingsEx");
        if (!name.starts_with("EnumDisplayDevices")) screen_bounds();
        Rect target;
        Word options{};
        try {
            if (!change) {
                if (name.starts_with("EnumDisplaySettings") && Word(c.arg(1)) == Word(-2))
                    if (auto error = display_preference()) return fail(c, error);
                if (wide ? display_state.enumerate<char16_t>(name, c) : display_state.enumerate<char>(name, c))
                    return 1;
                return fail(c, 87);
            }
            options = Word(c.arg(extended ? 3 : 1));
            const auto result = wide ? display_state.requested<char16_t>(c, extended, options, target)
                                     : display_state.requested<char>(c, extended, options, target);
            if (result) return result;
            if (!c.arg(extended ? 1 : 0)) {
                if (auto error = display_preference()) return fail(c, error, Display::failed);
                target = display_state.saved;
            }
        } catch (const MemoryFault&) { return fail(c, 998, change ? Display::bad_parameter : 0); }
        return change_display(c, target, options);
    }

    Hwnd desktop() {
        if (!desktop_dc) {
            desktop_dc = std::make_shared<Window>();
            desktop_dc->area = screen_bounds();
            desktop_dc->surface = std::make_unique<offscreen::Surface>(
                desktop_dc->area.right, desktop_dc->area.bottom, nullptr, 0, 0, true);
        }
        return desktop_dc;
    }

    // Window queries, shell integration and input-state requests that
    // need no further dispatch.
    bool window_request(std::string_view name, Call& c, Va& result) {
        auto done = [&](Va value) { result = value; return true; };
        auto failed = [&](Word error, Va value = 0) { result = fail(c, error, value); return true; };
        if (name == "GetTopWindow") {
            // The child at the top of the Z order, or the topmost
            // top-level window for NULL or the desktop.
            Va parent = c.arg(0) == desktop::window ? 0 : c.arg(0);
            if (parent && !window(parent)) return failed(1400);
            for (auto id : order) if (window(id)->parent == parent) return done(id);
            return done(0);
        }
        if (name == "WindowFromDC") {
            auto it = dcs.find(c.arg(0));
            if (it == dcs.end() || !it->second.window) return done(0);
            if (it->second.window == desktop_dc) return done(desktop::window);
            return done(it->second.window->hwnd);
        }
        if (name == "GetShellWindow") return done(0); // no shell process runs on this desktop
        if (name == "AllowSetForegroundWindow") return done(1); // the guest owns the foreground
        if (name == "LockSetForegroundWindow") return done(1);
        if (name == "GetMessageExtraInfo") return done(0); // scripted input carries no extra information
        if (name == "SetMessageExtraInfo") return done(0);
        if (name == "NotifyWinEvent") {
            // Deliver to this process's matching hooks on the calling thread.
            // WINEVENT_SKIPOWNTHREAD (1) and SKIPOWNPROCESS (2) filter them.
            const auto event = Word(c.arg(0));
            std::vector<std::pair<Va, Va>> targets;
            for (const auto& [id, hook] : win_events) {
                if (event < hook.first || event > hook.last) continue;
                if (hook.thread && hook.thread != c.thread_id()) continue;
                if (hook.process && hook.process != c.process_id()) continue;
                if ((hook.flags & 2) || ((hook.flags & 1) && hook.owner == c.thread_id())) continue;
                targets.emplace_back(id, hook.proc);
            }
            const auto time = Word(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
            for (const auto& [id, proc] : targets) {
                if (!win_events.contains(id)) continue; // an earlier callback unhooked it
                c.callback(proc, std::array<Va, 7>{id, event, c.arg(1), Va(std::int64_t(std::int32_t(c.arg(2)))),
                                                   Va(std::int64_t(std::int32_t(c.arg(3)))), c.thread_id(), time});
            }
            return done(0);
        }
        if (name == "SetWinEventHook") {
            // (eventMin, eventMax, hmod, proc, process, thread, flags)
            const auto first = Word(c.arg(0)), last = Word(c.arg(1)), flags = Word(c.arg(6));
            if (!c.arg(3)) return failed(1427);               // ERROR_INVALID_FILTER_PROC
            if (first > last) return failed(1426);            // ERROR_INVALID_HOOK_FILTER
            if ((flags & 4) && !c.arg(2)) return failed(1428); // WINEVENT_INCONTEXT needs ERROR_HOOK_NEEDS_HMOD
            const auto id = user_handle();
            win_events.emplace(id, WinEventHook{first, last, Word(c.arg(4)), Word(c.arg(5)), flags,
                                                c.thread_id(), c.arg(3)});
            return done(id);
        }
        if (name == "UnhookWinEvent") return win_events.erase(c.arg(0)) ? done(1) : failed(6);
        if (name == "IsWinEventHookInstalled") {
            const auto event = Word(c.arg(0));
            for (const auto& [id, hook] : win_events)
                if (event >= hook.first && event <= hook.last) return done(1);
            return done(0);
        }
        if (name == "BlockInput") return failed(5); // needs a high-integrity process
        if (name == "ExitWindowsEx") return failed(Word(c.arg(0)) & 0xf ? 1314 : 5); // ERROR_PRIVILEGE_NOT_HELD
        if (name == "WaitForInputIdle") return done(0); // WAIT_OBJECT_0
        if (name == "GetProcessDefaultLayout") {
            if (!c.arg(0)) return failed(87);
            c.memory.write(c.arg(0), default_layout);
            return done(1);
        }
        if (name == "SetProcessDefaultLayout") {
            if (Word(c.arg(0)) & ~1u) return failed(87); // only LAYOUT_RTL
            default_layout = Word(c.arg(0));
            return done(1);
        }
        if (name == "GetLastInputInfo") {
            if (!c.arg(0) || c.memory.read<Word>(c.arg(0)) != 8) return failed(87);
            c.memory.write(c.arg(0) + 4, last_input);
            return done(1);
        }
        if (name == "GetGuiResources") {
            // GR_GDIOBJECTS 0, GR_USEROBJECTS 1, and their peaks 2 and 4.
            const Word flags = Word(c.arg(1));
            if (flags == 0 || flags == 2) return done(table.live(handles::Kind::gdi));
            if (flags == 1 || flags == 4) return done(table.live(handles::Kind::user));
            return failed(87);
        }
        if (name == "SetCaretBlinkTime") {
            if (!Word(c.arg(0))) return failed(87);
            desktop::set_caret_blink(Word(c.arg(0)));
            return done(1);
        }
        if (name == "SetSysColors") {
            const int count = int(c.arg(0));
            if (count < 0 || (count && (!c.arg(1) || !c.arg(2)))) return failed(87);
            for (int i = 0; i < count; ++i) {
                const Word index = c.memory.read<Word>(c.arg(1) + 4 * i);
                if (index < desktop::color_count) desktop::set_color(index, c.memory.read<Word>(c.arg(2) + 4 * i) & 0xffffff);
            }
            // WM_SYSCOLORCHANGE reaches every top-level window, which repaints.
            std::vector<Va> tops;
            for (auto id : order) if (!window(id)->parent) tops.push_back(id);
            for (auto id : tops)
                if (auto w = window(id)) {
                    send(c, w, 0x15);
                    if (auto again = window(id)) again->invalidate(again->area, true);
                }
            return done(1);
        }
        if (name == "GetGUIThreadInfo") {
            // GUITHREADINFO: size, flags, six windows and the caret rectangle.
            const Word thread = Word(c.arg(0));
            if (!c.arg(1) || c.memory.read<Word>(c.arg(1)) != 72) return failed(87);
            if (thread && thread != c.thread_id() && !existing_queue(thread)) return failed(87);
            struct { Word size, flags; Va active, focus, capture, menu, move, caret; Rect area; } info{};
            info.size = 72;
            const auto& state = input_of(thread ? thread : foreground_thread);
            info.active = state.active;
            info.focus = state.focus;
            info.capture = state.capture;
            if (caret.owner && window(caret.owner)) {
                info.caret = caret.owner;
                info.area = {caret.x, caret.y, caret.x + caret.width, caret.y + caret.height};
                if (!caret.hidden) info.flags |= 1; // GUI_CARETBLINKING
            }
            c.memory.write(c.arg(1), info);
            return done(1);
        }
        if (name == "RegisterDeviceNotificationW" || name == "RegisterDeviceNotificationA") {
            // DEV_BROADCAST_HDR: size, device type. Interfaces (5) and
            // handles (6) can be watched; no device arrives offscreen.
            const Word flags = Word(c.arg(2));
            if (!c.arg(0) || !c.arg(1) || (flags & ~5u)) return failed(87);
            if (!(flags & 1) && !window(c.arg(0))) return failed(1400);
            const Word type = c.memory.read<Word>(c.arg(1) + 4);
            if (type != 5 && type != 6) return failed(13); // ERROR_INVALID_DATA
            const auto id = user_handle();
            notifications.insert(id);
            return done(id);
        }
        if (name == "RegisterPowerSettingNotification") {
            if (!c.arg(0) || !c.arg(1) || Word(c.arg(2)) > 1) return failed(87);
            if (!Word(c.arg(2)) && !window(c.arg(0))) return failed(1400);
            const auto id = user_handle();
            notifications.insert(id);
            return done(id);
        }
        if (name == "UnregisterDeviceNotification" || name == "UnregisterPowerSettingNotification")
{
            if (!notifications.erase(c.arg(0))) return failed(6);
            table.release(c.arg(0));
            return done(1);
        }
        if (name == "GetTouchInputInfo" || name == "CloseTouchInputHandle") return failed(6); // no touch input exists
        if (name == "WinHelpW" || name == "WinHelpA") {
            // Windows Help (.hlp) is not installed. HELP_QUIT has nothing to close.
            if (Word(c.arg(2)) == 2) return done(1);
            return failed(2);
        }
        constexpr std::string_view per_window[]{
            "GetWindowInfo", "RealGetWindowClassW", "RealGetWindowClassA", "ShowWindowAsync", "ShowOwnedPopups",
            "IsHungAppWindow", "GetLayeredWindowAttributes", "RegisterTouchWindow", "UnregisterTouchWindow",
            "IsTouchWindow", "SetWindowDisplayAffinity", "GetWindowDisplayAffinity", "DragDetect",
            "EnumPropsW", "EnumPropsA", "EnumPropsExW", "EnumPropsExA"};
        if (std::ranges::find(per_window, name) == std::end(per_window)) return false;
        auto win = window(c.arg(0));
        if (name == "IsHungAppWindow") return done(0);
        if (!win) return failed(1400);
        if (name == "GetWindowInfo") {
            // WINDOWINFO
            if (!c.arg(1)) return failed(87);
            struct { Word size; Rect window, client; Word style, extended, status, border_x, border_y;
                     std::uint16_t type, version; } info{};
            info.size = 60;
            info.window = window_rect(win);
            info.client = screen_rect(win);
            const auto edge = border(win);
            info.border_x = Word(edge.left);
            info.border_y = Word(edge.top);
            info.style = win->style;
            info.extended = win->extended;
            info.status = win->hwnd == input_of(win).active ? 1 : 0; // WS_ACTIVECAPTION
            info.type = std::uint16_t(win->atom);
            info.version = 0x0400;
            c.memory.write(c.arg(1), &info, 60);
            return done(1);
        }
        if (name == "RealGetWindowClassW") return done(copy_text(c, c.arg(1), int(c.arg(2)), win->name));
        if (name == "RealGetWindowClassA") return done(narrow_text(c, c.arg(1), int(c.arg(2)), win->name));
        if (name == "ShowWindowAsync") {
            display(c, win, Word(c.arg(1)));
            return done(1);
        }
        if (name == "ShowOwnedPopups") {
            std::vector<Va> owned;
            for (auto id : order) {
                auto w = window(id);
                if (w->owner == win->hwnd) owned.push_back(id);
            }
            for (auto id : owned) {
                auto w = window(id);
                if (!w) continue;
                if (!c.arg(1) && (w->style & visible)) {
                    w->hidden_by_owner = true;
                    display(c, w, 0); // SW_HIDE
                } else if (c.arg(1) && w->hidden_by_owner) {
                    w->hidden_by_owner = false;
                    display(c, w, 8); // SW_SHOWNA
                }
            }
            return done(1);
        }
        if (name == "GetLayeredWindowAttributes") {
            // Only after SetLayeredWindowAttributes on a layered window.
            const auto* t = win->theme_if();
            if (!(win->extended & 0x80000) || !t || !t->layered) return failed(87);
            if (c.arg(1)) c.memory.write(c.arg(1), t->color_key);
            if (c.arg(2)) c.memory.write<std::uint8_t>(c.arg(2), std::uint8_t(t->alpha));
            if (c.arg(3)) c.memory.write(c.arg(3), t->layer_flags);
            return done(1);
        }
        if (name == "RegisterTouchWindow") {
            if (Word(c.arg(1)) & ~3u) return failed(87);
            win->touch = Word(c.arg(1));
            return done(1);
        }
        if (name == "UnregisterTouchWindow") {
            win->touch.reset();
            return done(1);
        }
        if (name == "IsTouchWindow") {
            if (c.arg(1)) c.memory.write(c.arg(1), win->touch.value_or(0));
            return done(win->touch.has_value());
        }
        if (name == "SetWindowDisplayAffinity") {
            const Word affinity = Word(c.arg(1));
            if ((affinity != 0 && affinity != 1 && affinity != 0x11) || (win->style & child_style)) return failed(87);
            win->affinity = affinity;
            return done(1);
        }
        if (name == "GetWindowDisplayAffinity") {
            if (!c.arg(1)) return failed(87);
            c.memory.write(c.arg(1), win->affinity);
            return done(1);
        }
        if (name == "DragDetect") {
            // A drag begins when queued input moves the pointer outside the
            // SM_CXDRAG x SM_CYDRAG rectangle before the left button rises.
            if (!(mouse_buttons & 1)) return done(0);
            const auto start = c.arg(1);
            const int x = int(start), y = int(start >> 32);
            const auto origin = screen_rect(win);
            for (const auto& m : self(c).posted) {
                if (m.id == 0x202) return done(0);
                if (m.id != 0x200) continue;
                auto source = window(m.hwnd);
                if (!source) continue;
                const auto at = screen_rect(source);
                const int px = std::int16_t(m.l & 0xffff) + at.left - origin.left;
                const int py = std::int16_t((m.l >> 16) & 0xffff) + at.top - origin.top;
                if (std::abs(px - x) > 4 || std::abs(py - y) > 4) return done(1);
            }
            return done(0);
        }
        // EnumProps(Ex): (hwnd, string, data[, lParam]) per property; the
        // result is the last callback value, or -1 without properties.
        const bool ex = name.starts_with("EnumPropsEx"), ansi = name.ends_with('A');
        if (!c.arg(1)) return failed(87);
        std::vector<std::pair<std::pair<Word, std::u16string>, Va>> entries(win->properties.begin(), win->properties.end());
        if (entries.empty()) return done(Va(-1));
        Va last = Va(-1);
        Scratch scratch(c.memory);
        for (auto& [key, data] : entries) {
            Va label = key.first;
            if (!key.first) {
                label = scratch.address;
                if (ansi) {
                    std::string bytes;
                    for (auto ch : key.second) bytes += char(ch < 0x80 ? ch : '?');
                    c.memory.write(label, bytes.c_str(), bytes.size() + 1);
                } else c.memory.write(label, key.second.c_str(), (key.second.size() + 1) * 2);
            }
            last = ex ? c.callback(c.arg(1), std::array<Va, 4>{win->hwnd, label, data, c.arg(2)})
                      : c.callback(c.arg(1), std::array<Va, 3>{win->hwnd, label, data});
            if (!Word(last) || !window(c.arg(0))) break;
        }
        return done(Word(last));
    }

    // A thread-less nested call into this dispatcher; its error code, if
    // any, becomes the caller's.
    // Paths and font queries live in gdi_paths.hpp and gdi_text_info.hpp.
    // Their nested GDI calls get arrays staged in guest scratch memory.
    bool extension_request(std::string_view name, Call& c, Va& result) {
        if (richedit::supports(name)) { result = richedit::dispatch(name, c).value_or(0); return true; }
        if (richedit::Services::supports(name)) { result = rich_services.dispatch(name, c); return true; }
        if (gdi::extras::supports(name)) {
            result = gdi::extras::dispatch(name, c, [&](std::string_view other) { return invoke(other, c); },
                                           [this](Va dc) { return dcs.contains(dc); });
            return true;
        }
        if (gdi::paths::supports(name)) {
            gdi::paths::Host host{
                [this](Va dc) -> gdi::DrawingState* {
                    auto it = dcs.find(dc);
                    if (it != dcs.end()) target(dc); // the mapping knows the device width
                    return it == dcs.end() ? nullptr : &it->second.drawing;
                },
                [this](std::string_view op, Call& c, const gdi::Path& path) -> Va {
                    auto& dc = dcs.at(c.arg(0));
                    const auto area = bitmaps.shape(op, c, target(c.arg(0)), dc.drawing, stroke(dc), &path);
                    if (area) attempted(dc, *area);
                    return area.has_value();
                },
                [this](Va dc) { return stroke(dcs.at(dc)); },
                [this](Region shape) {
                    const auto id = gdi_handle();
                    shapes.emplace(id, std::move(shape));
                    return id;
                },
                [this](Call&, Va dc, Region shape, unsigned mode) -> Va {
                    auto& state = dcs.at(dc);
                    return state.select(mode == 5 ? std::move(shape)
                        : regions::combine(state.application ? *state.application : state.system, shape, mode));
                }};
            result = gdi::paths::dispatch(name, c, host);
            return true;
        }
        if (gdi::text_info::supports(name)) {
            gdi::text_info::Host host{
                [this](Va dc) { return dcs.contains(dc); },
                [this](std::string_view op, Call& c, std::vector<Va> args) {
                    Call inner(c.memory, args);
                    const auto value = invoke(op, inner);
                    if (inner.error()) c.error(inner.error());
                    return value;
                }};
            result = gdi::text_info::dispatch(name, c, host);
            return true;
        }
        return false;
    }

    // Runs one of these services from another, for the same guest thread.
    Va nested(std::string_view name, Call& c, std::initializer_list<Va> values) {
        const std::vector<Va> args(values);
        Call inner(c, args);
        return invoke(name, inner);
    }

    // Font enumeration, charset tables, font resources and the USER32 text
    // helpers built on the DC text primitives.
    bool text_request(std::string_view name, Call& c, Va& result) {
        constexpr std::string_view entries[]{
            "EnumFontFamiliesW", "EnumFontFamiliesA", "EnumFontFamiliesExA", "TranslateCharsetInfo",
            "TabbedTextOutW",
            "TabbedTextOutA", "GetTabbedTextExtentW", "GetTabbedTextExtentA", "GrayStringW", "GrayStringA",
            "DrawStateW", "DrawStateA", "DrawIcon", "InvertRect"};
        auto done = [&](Va value) { result = value; return true; };
        if (gdi::font_resource(name))
            return done(gdi::font_resources(name, c, [this](Call& call, std::string_view service, std::initializer_list<Va> args) {
                return rich_services.system(call, service, args);
            }));
        if (std::ranges::find(entries, name) == std::end(entries)) return false;
        auto failed = [&](Word error, Va value = 0) { result = fail(c, error, value); return true; };
        if (name == "TranslateCharsetInfo") {
            // Charset, ANSI code page and fsCsb bit of each Windows charset.
            struct Entry { Word charset, page, bit; };
            constexpr Entry table[]{
                {0, 1252, 0}, {238, 1250, 1}, {204, 1251, 2}, {161, 1253, 3}, {162, 1254, 4}, {177, 1255, 5},
                {178, 1256, 6}, {186, 1257, 7}, {163, 1258, 8}, {222, 874, 16}, {128, 932, 17}, {134, 936, 18},
                {129, 949, 19}, {136, 950, 20}, {130, 1361, 21}, {2, 42, 31}};
            const Va source = c.arg(0), output = c.arg(1);
            const Word flags = Word(c.arg(2));
            if (!output) return failed(87);
            const Entry* match = nullptr;
            for (const auto& e : table) {
                if (flags == 1 && e.charset == Word(source)) match = &e;              // TCI_SRCCHARSET
                else if (flags == 2 && e.page == Word(source)) match = &e;           // TCI_SRCCODEPAGE
                else if (flags == 3 && source) {                                       // TCI_SRCFONTSIG
                    const Word csb = c.memory.read<Word>(source);
                    if (csb & (1u << e.bit)) match = &e;
                } else if (flags == 0x1000 && Word(source) == 0x409 && e.page == 1252) match = &e; // TCI_SRCLOCALE
                if (match) break;
            }
            if (!match) return done(0);
            struct { Word charset, page; Word usb[4], csb[2]; } info{match->charset, match->page, {}, {1u << match->bit, 0}};
            c.memory.write(output, info);
            return done(1);
        }
        if (name == "EnumFontFamiliesW" || name == "EnumFontFamiliesA" || name == "EnumFontFamiliesExA") {
            if (!dcs.contains(c.arg(0))) return failed(6);
            if (!c.arg(2)) return failed(87);
            const bool ansi = name.ends_with('A'), ex = name == "EnumFontFamiliesExA";
            std::optional<std::u16string> family;
            unsigned charset = 1; // DEFAULT_CHARSET
            if (ex) {
                if (c.arg(1)) {
                    const auto query = c.memory.read<gdi::AnsiFont>(c.arg(1));
                    charset = query.attr.charset;
                    if (query.family[0]) family = acp::decode(gdi::family(query));
                }
            } else if (c.arg(1)) family = ansi ? acp::decode(c.narrow(c.arg(1), 64)) : c.wide(c.arg(1), 64);
            Scratch page(c.memory);
            return done(gdi::enumerate_fonts(c, page.address, family, charset, !ex && family, c.arg(2), c.arg(3), ansi));
        }
        if (name == "InvertRect") {
            if (!c.arg(1)) return failed(87);
            const auto id = gdi_handle();
            shapes.emplace(id, regions::rectangle(c.memory.read<Rect>(c.arg(1))));
            const auto value = nested("InvertRgn", c, {c.arg(0), id});
            shapes.erase(id);
            return done(value);
        }
        if (name == "DrawIcon")
            return done(nested("DrawIconEx", c, {c.arg(0), c.arg(1), c.arg(2), c.arg(3), 0, 0, 0, 0, 0xb})); // DI_NORMAL|DI_DEFAULTSIZE
        auto it = dcs.find(c.arg(0));
        if (it == dcs.end()) return failed(6);
        target(it->first); // the mapping knows the device width
        const auto frame = gdi::frame(fonts.at(it->second.font), it->second.drawing.mapping);
        const auto metrics = gdi::metrics(fonts.at(it->second.font), frame);
        const int line_height = metrics.height;
        auto read_text = [&](Va address, int count, bool ansi) {
            if (!address) return std::u16string{};
            if (ansi) {
                if (count < 0) return acp::decode(c.narrow(address, 65536));
                std::string bytes(std::size_t(count), '\0');
                c.memory.read(address, bytes.data(), bytes.size());
                return acp::decode(bytes);
            }
            if (count < 0) return c.wide(address, 65536);
            std::u16string text(std::size_t(count), u'\0');
            c.memory.read(address, text.data(), text.size() * 2);
            return text;
        };
        auto width_of = [&](std::u16string_view text) { return frame.across(offscreen::fonts::layout(text, frame.style).width); };
        if (name.starts_with("TabbedTextOut") || name.starts_with("GetTabbedTextExtent")) {
            const bool draw = name.starts_with("TabbedTextOut"), ansi = name.ends_with('A');
            const unsigned base = draw ? 3 : 1;
            const int count = int(c.arg(base + 1));
            if (count < 0) return failed(87);
            if (!count) return done(0);
            const auto text = read_text(c.arg(base), count, ansi);
            const int stops = int(c.arg(base + 2));
            const Va positions = c.arg(base + 3);
            const int origin = draw ? int(c.arg(7)) : 0, x = draw ? int(c.arg(1)) : 0, y = draw ? int(c.arg(2)) : 0;
            // No stops: every eight average characters; one: that interval.
            std::vector<int> table;
            int interval = 8 * metrics.average;
            if (stops == 1 && positions) interval = c.memory.read<int>(positions);
            else if (stops > 1 && positions)
                for (int i = 0; i < stops; ++i) table.push_back(c.memory.read<int>(positions + 4 * Va(i)));
            if (!interval) interval = 1;
            int pen = 0;
            std::size_t start = 0;
            for (std::size_t i = 0; i <= text.size(); ++i) {
                if (i < text.size() && text[i] != u'\t') continue;
                const auto piece = std::u16string_view(text).substr(start, i - start);
                if (draw && !piece.empty()) {
                    const std::u16string copy(piece);
                    Scratch page(c.memory, (copy.size() + 1) * 2);
                    c.memory.write(page.address, copy.c_str(), (copy.size() + 1) * 2);
                    nested("TextOutW", c, {c.arg(0), Va(Word(x + pen)), Va(Word(y)), page.address, Va(copy.size())});
                }
                pen += width_of(piece);
                if (i < text.size()) {
                    // Stops are measured from the tab origin. Text ends at
                    // a negative stop and begins at a positive one.
                    const auto following = std::u16string_view(text).substr(i + 1);
                    const int width = width_of(following.substr(0, following.find(u'\t')));
                    const int at = x + pen - origin;
                    int next = at + width_of(u" ");
                    if (!table.empty()) {
                        for (int stop : table) {
                            const int start = stop < 0 ? -stop - width : stop;
                            if (start > at) { next = start; break; }
                        }
                    } else {
                        const int size = std::abs(interval), taken = interval < 0 ? width : 0;
                        next = ((at + taken) / size + 1) * size - taken;
                    }
                    pen = next + origin - x;
                }
                start = i + 1;
            }
            return done(Word(pen & 0xffff) | Word(line_height & 0xffff) << 16);
        }
        if (name.starts_with("GrayString")) {
            // (dc, brush, output function, data, count, x, y, width, height)
            const bool ansi = name.ends_with('A');
            Color gray = desktop::color(17); // COLOR_GRAYTEXT
            if (auto brush = brushes.find(c.arg(1)); brush != brushes.end()) gray = brush->second;
            const auto previous = nested("SetTextColor", c, {c.arg(0), gray});
            Va value = 1;
            if (c.arg(2)) {
                int count = int(c.arg(4));
                if (!count && c.arg(3)) count = int(read_text(c.arg(3), -1, ansi).size());
                value = c.callback(c.arg(2), std::array<Va, 3>{c.arg(0), c.arg(3), Va(count)}) != 0;
            } else {
                const int count = int(c.arg(4));
                const auto text = read_text(c.arg(3), count ? count : -1, ansi);
                Scratch page(c.memory, (text.size() + 1) * 2);
                c.memory.write(page.address, text.c_str(), (text.size() + 1) * 2);
                value = nested("TextOutW", c, {c.arg(0), c.arg(5), c.arg(6), page.address, Va(text.size())}) != 0;
            }
            nested("SetTextColor", c, {c.arg(0), previous});
            return done(value);
        }
        // DrawState(dc, brush, callback, lData, wData, x, y, cx, cy, flags)
        const Word flags = Word(c.arg(9)), kind = flags & 15;
        const int x = int(c.arg(5)), y = int(c.arg(6));
        int cx = int(c.arg(7)), cy = int(c.arg(8));
        const bool ansi = name.ends_with('A');
        if (kind == 0) { // DST_COMPLEX
            if (!c.arg(2)) return failed(87);
            return done(c.callback(c.arg(2), std::array<Va, 5>{c.arg(0), c.arg(3), c.arg(4), Va(Word(cx)), Va(Word(cy))}) != 0);
        }
        if (kind == 1 || kind == 2) { // DST_TEXT, DST_PREFIXTEXT
            const int count = int(c.arg(4));
            const auto text = read_text(c.arg(3), count ? count : -1, ansi);
            if (!cx || !cy) {
                std::u16string shown;
                for (std::size_t i = 0; i < text.size(); ++i) {
                    if (kind == 2 && text[i] == u'&' && i + 1 < text.size()) ++i;
                    shown += text[i];
                }
                if (!cx) cx = width_of(shown);
                if (!cy) cy = line_height;
            }
            Scratch page(c.memory, (text.size() + 1) * 2 + 16);
            const Va rect = page.address, string = page.address + 16;
            c.memory.write(string, text.c_str(), (text.size() + 1) * 2);
            Word format = (kind == 1 ? 0x800u : 0u) | 0x100u | 0x20u; // DT_NOPREFIX?, DT_NOCLIP, DT_SINGLELINE
            if (flags & 0x200) format |= 0x100000; // DSS_HIDEPREFIX: DT_HIDEPREFIX
            if (flags & 0x400) format |= 0x200000; // DSS_PREFIXONLY: DT_PREFIXONLY
            if (flags & 0x8000) format |= 2;       // DSS_RIGHT: DT_RIGHT
            const auto old_mode = nested("SetBkMode", c, {c.arg(0), 1});
            auto paint = [&](int dx, Color ink) {
                const auto old_ink = nested("SetTextColor", c, {c.arg(0), ink});
                c.memory.write(rect, Rect{x + dx, y + dx, x + dx + cx, y + dx + cy});
                nested("DrawTextW", c, {c.arg(0), string, Va(text.size()), rect, format});
                nested("SetTextColor", c, {c.arg(0), old_ink});
            };
            if (flags & 0x20) { // DSS_DISABLED: embossed highlight and shadow
                paint(1, desktop::color(20));
                paint(0, desktop::color(16));
            } else if (flags & 0x80) { // DSS_MONO: drawn in the brush colour
                auto brush = brushes.find(c.arg(1));
                paint(0, brush != brushes.end() ? brush->second : desktop::color(18));
            } else paint(0, it->second.ink);
            nested("SetBkMode", c, {c.arg(0), old_mode});
            return done(1);
        }
        if (kind == 3) // DST_ICON
            return done(nested("DrawIconEx", c, {c.arg(0), Va(Word(x)), Va(Word(y)), c.arg(3), Va(Word(cx)), Va(Word(cy)), 0, 0,
                                                 Va(cx && cy ? 3 : 0xb)}));
        if (kind == 4) { // DST_BITMAP: copied through a memory DC
            const auto area = bitmaps.area(c.arg(3));
            if (!area) return failed(6);
            if (!cx) cx = area->right - area->left;
            if (!cy) cy = area->bottom - area->top;
            const auto memory = nested("CreateCompatibleDC", c, {c.arg(0)});
            const auto old = nested("SelectObject", c, {memory, c.arg(3)});
            const auto copied = nested("BitBlt", c, {c.arg(0), Va(Word(x)), Va(Word(y)), Va(Word(cx)), Va(Word(cy)), memory, 0, 0, 0xcc0020});
            nested("SelectObject", c, {memory, old});
            nested("DeleteDC", c, {memory});
            return done(copied != 0);
        }
        return failed(87);
    }

    // MDI children of a client in Z order.
    std::vector<Va> mdi_children(const Hwnd& client) {
        std::vector<Va> ids;
        for (auto id : order)
            if (auto w = window(id); w && w->parent == client->hwnd && (w->extended & 0x40) && !w->destroying) ids.push_back(id);
        return ids;
    }

    // WM_MDIACTIVATE reaches the deactivated child (wParam = it, lParam =
    // the new one) and then the activated child, which takes the focus.
    void mdi_activate(Call& c, const Hwnd& client, Va target) {
        auto& mdi = *client->mdi;
        auto next = window(target);
        if (!next || next->parent != client->hwnd || mdi.active == target) return;
        const auto previous = mdi.active;
        const auto old = window(previous);
        // A maximized child passes that state on to the next one.
        const bool zoomed = old && old != next && (old->style & maximized) && !(next->style & maximized);
        if (old && !old->destroying) { // still the active child while it hears about it
            send(c, old, 0x86, 0);     // WM_NCACTIVATE
            send(c, old, 0x222, previous, target);
        }
        if (next->destroying || client->destroying) return;
        mdi.active = target;
        std::erase(order, target);
        order.insert(order.begin(), target);
        if (zoomed) {
            mdi_maximize(c, client, next, true);
            if (!old->destroying && (old->style & maximized)) mdi_maximize(c, client, old, false);
        }
        if (next->destroying || client->destroying) return;
        mdi_buttons(c, client, {});
        if (next->style & maximized) mdi_buttons(c, client, next);
        mdi_windows(c, client);
        if (!next->destroying) send(c, next, 0x86, 1);
        if (!next->destroying) send(c, next, 0x222, previous, target);
        if (!next->destroying && root(next) == input_of(next).active) set_focus(c, target);
    }

    // The frame's menu bar holds the maximized child's system menu and its
    // minimize, restore and close buttons.
    void mdi_buttons(Call& c, const Hwnd& client, const Hwnd& child) {
        auto& mdi = *client->mdi;
        auto frame = window(client->parent);
        const Va wanted = child && frame && menus.contains(frame->menu) ? frame->menu : 0;
        if (mdi.augmented == wanted) return;
        constexpr Word commands[]{0xf020, 0xf120, 0xf060}; // SC_MINIMIZE, SC_RESTORE, SC_CLOSE
        if (const Va old = std::exchange(mdi.augmented, wanted); menus.contains(old)) {
            nested("RemoveMenu", c, {old, 0, 0x400}); // the child still owns its system menu
            for (Va i = nested("GetMenuItemCount", c, {old}); i--;)
                if (std::ranges::find(commands, Word(nested("GetMenuItemID", c, {old, i}))) != std::end(commands))
                    nested("DeleteMenu", c, {old, i, 0x400});
        }
        if (wanted) {
            // MF_BYPOSITION | MF_BITMAP | MF_POPUP, then MF_BITMAP | MF_RIGHTJUSTIFY, with the HBMMENU images.
            nested("InsertMenuW", c, {wanted, 0, 0x414, window_menu(c, child), 1});
            nested("AppendMenuW", c, {wanted, 0x4004, commands[0], 3});
            nested("AppendMenuW", c, {wanted, 0x4004, commands[1], 2});
            nested("AppendMenuW", c, {wanted, 0x4004, commands[2], 5});
        }
        if (frame && !frame->destroying) nested("DrawMenuBar", c, {frame->hwnd});
    }

    // The window menu ends with a separator and the first nine children.
    void mdi_windows(Call& c, const Hwnd& client) {
        auto& mdi = *client->mdi;
        const Va menu = mdi.window_menu;
        if (!menus.contains(menu)) return;
        for (Va i = nested("GetMenuItemCount", c, {menu}); i--;) {
            const Word id = Word(nested("GetMenuItemID", c, {menu, i}));
            if (id == Word(-1) || id < mdi.first_child || id >= mdi.first_child + 9) continue;
            nested("DeleteMenu", c, {menu, i, 0x400});
            if (id == mdi.first_child && i) nested("DeleteMenu", c, {menu, i - 1, 0x400});
        }
        auto ids = mdi_children(client);
        std::ranges::sort(ids, {}, [&](Va id) { return window(id)->menu; });
        for (std::size_t i = 0; i < std::min<std::size_t>(ids.size(), 9); ++i) {
            if (!i) nested("AppendMenuW", c, {menu, 0x800, 0, 0});
            const auto text = u"&" + std::u16string(1, char16_t(u'1' + i)) + u" " + window(ids[i])->title;
            Scratch page(c.memory, (text.size() + 1) * 2);
            c.memory.write(page.address, text.c_str(), (text.size() + 1) * 2);
            nested("AppendMenuW", c, {menu, ids[i] == mdi.active ? 8u : 0u, Va(mdi.first_child + i), page.address});
        }
    }

    // Children beyond the edges give the client area scroll ranges.
    void mdi_ranges(Call& c, const Hwnd& client) {
        auto& mdi = *client->mdi;
        if (!mdi.bars) return; // created without WS_HSCROLL and WS_VSCROLL; either one enables both
        Rect all = client->area;
        bool zoomed{};
        for (auto id : mdi_children(client)) {
            const auto w = window(id);
            if (!(w->style & visible)) continue;
            zoomed |= bool(w->style & maximized);
            const Rect r{w->outer.left, w->outer.top, w->outer.right, w->outer.bottom};
            all = {std::min(all.left, r.left), std::min(all.top, r.top), std::max(all.right, r.right), std::max(all.bottom, r.bottom)};
        }
        Scratch page(c.memory, 28);
        for (Word bar = 0; bar < 2; ++bar) {
            events::Scroll::Info info{28, 7, bar ? all.top : all.left, (bar ? all.bottom : all.right) - 1,
                              Word(bar ? client->area.bottom : client->area.right), 0, 0};
            if (zoomed) info.low = info.high = 0;
            c.memory.write(page.address, info);
            nested("SetScrollInfo", c, {client->hwnd, bar, page.address, 1});
        }
    }

    void mdi_scroll(Call& c, const Hwnd& client, Word bar, Word code) {
        Scratch page(c.memory, 28);
        c.memory.write(page.address, events::Scroll::Info{28, 0x17, 0, 0, 0, 0, 0});
        if (!nested("GetScrollInfo", c, {client->hwnd, bar, page.address})) return;
        const auto info = c.memory.read<events::Scroll::Info>(page.address);
        const int line = desktop::frame(0xcf0000, 0, false).top, last = std::max(info.low, info.high - int(info.page) + 1);
        int to = info.pos;
        switch (code & 0xffff) {
        case 0: to -= line; break;
        case 1: to += line; break;
        case 2: to -= std::max(1, int(info.page) - line); break;
        case 3: to += std::max(1, int(info.page) - line); break;
        case 4: to = info.track; break; // SB_THUMBPOSITION
        case 6: to = info.low; break;
        case 7: to = last; break;
        default: return;
        }
        const int by = info.pos - std::clamp(to, info.low, last);
        // SW_SCROLLCHILDREN | SW_INVALIDATE | SW_ERASE
        if (by) nested("ScrollWindowEx", c, {client->hwnd, Va(std::int64_t(bar ? 0 : by)), Va(std::int64_t(bar ? by : 0)), 0, 0, 0, 0, 7});
        mdi_ranges(c, client);
    }

    void mdi_maximize(Call& c, const Hwnd& client, const Hwnd& child, bool maximize) {
        if (!maximize) return set_state(c, child, 0);
        // The client area fills the MDI client; the frame is outside it.
        if (!(child->style & (minimized | maximized))) child->normal = child->outer;
        child->style = (child->style & ~minimized) | maximized;
        const auto edge = nonclient(child);
        position(c, child, {child->hwnd, 0, -edge.left, -edge.top, client->area.right + edge.left + edge.right,
                            client->area.bottom + edge.top + edge.bottom, 0x8034});
    }

    // WM_MDICREATE, and CreateWindowEx with WS_EX_MDICHILD. The new window
    // gets the request as its creation parameter.
    Va mdi_create(Call& c, const Hwnd& client, const MdiCreate& request, Word extended, bool wide) {
        const auto count = int(mdi_children(client).size());
        auto pick = [&](int value, int fallback) { return Word(value) == 0x80000000u ? fallback : value; };
        const int width = client->area.right * 3 / 4, height = client->area.bottom * 3 / 4;
        if ((client->style & 1) && (request.style & popup_style)) return fail(c, 87);
        // Without MDIS_ALLCHILDSTYLES every child is visible, captioned and sizable.
        const Word style = client->style & 1 ? request.style | child_style | 0x04000000u :
                           (request.style & ~popup_style) | child_style | visible | 0x04cf0000u;
        CreateInfo info{0, request.owner, Va(client->mdi->first_child + Word(count)), client->hwnd,
                        pick(request.height, height), pick(request.width, width), pick(request.y, 24 * (count % 8)),
                        pick(request.x, 24 * (count % 8)), style, 0, request.title, request.klass, extended | 0x40};
        const auto hwnd = create_window(c, info, wide, &request);
        if (auto w = window(hwnd)) w->normal = w->outer;
        if (auto w = window(hwnd); w && (request.style & maximized)) mdi_maximize(c, client, w, true);
        return hwnd;
    }

    // The MDIClient window procedure.
    Va mdi_message(Call& c, const Hwnd& client, Word id, Va first, Va second) {
        auto& mdi = *client->mdi;
        auto child = [&](Va hwnd) {
            auto w = window(hwnd);
            return w && w->parent == client->hwnd && (w->extended & 0x40) ? w : Hwnd{};
        };
        switch (id) {
        case 0x220: { // WM_MDICREATE(0, MDICREATESTRUCT*)
            if (!second) return 0;
            return mdi_create(c, client, c.memory.read<MdiCreate>(second), 0, true);
        }
        case 0x221: // WM_MDIDESTROY
            if (auto w = child(first)) remove(c, w);
            return 0;
        case 0x222: // WM_MDIACTIVATE
            if (child(first)) mdi_activate(c, client, first);
            return 0;
        case 0x223: // WM_MDIRESTORE
            if (auto w = child(first)) mdi_maximize(c, client, w, false);
            return 0;
        case 0x224: { // WM_MDINEXT(child or NULL, previous)
            auto ids = mdi_children(client);
            if (ids.size() < 2) return 0;
            const Va from = first ? first : mdi.active;
            auto at = std::ranges::find(ids, from);
            if (at == ids.end()) return 0;
            // Next moves the given child to the bottom; previous raises the one before it.
            const auto index = std::size_t(at - ids.begin());
            const Va target = ids[(index + (second ? ids.size() - 1 : 1)) % ids.size()];
            if (!second) {
                std::erase(order, from);
                order.push_back(from);
            }
            mdi_activate(c, client, target);
            return 0;
        }
        case 0x225: // WM_MDIMAXIMIZE
            if (auto w = child(first)) mdi_maximize(c, client, w, true);
            return 0;
        case 0x226: case 0x227: { // WM_MDITILE, WM_MDICASCADE
            auto ids = mdi_children(client);
            const int n = int(ids.size());
            for (int i = 0; i < n; ++i) {
                auto w = window(ids[std::size_t(i)]);
                if (!w || (w->style & minimized)) continue;
                w->style &= ~maximized;
                WindowPos p{w->hwnd, 0, 0, 0, 0, 0, 0x14};
                if (id == 0x227) {
                    p.x = p.y = 24 * i;
                    p.width = client->area.right * 3 / 4;
                    p.height = client->area.bottom * 3 / 4;
                } else {
                    const bool vertical = !(first & 1); // MDITILE_HORIZONTAL is 1
                    const int span = (vertical ? client->area.right : client->area.bottom) / std::max(1, n);
                    p.x = vertical ? span * i : 0;
                    p.y = vertical ? 0 : span * i;
                    p.width = vertical ? span : client->area.right;
                    p.height = vertical ? client->area.bottom : span;
                }
                position(c, w, p);
            }
            return n != 0;
        }
        case 0x228: return 0; // WM_MDIICONARRANGE: no minimized children are laid out
        case 0x229: { // WM_MDIGETACTIVE(0, BOOL* maximized)
            auto w = window(mdi.active);
            if (second) c.memory.write<Word>(second, w && (w->style & maximized) ? 1 : 0);
            return mdi.active;
        }
        case 0x230: { // WM_MDISETMENU(frame menu, window menu)
            const auto previous = mdi.frame_menu;
            const auto active = window(mdi.active);
            if (first) {
                mdi_buttons(c, client, {});
                mdi.frame_menu = first;
                if (auto frame = window(client->parent)) {
                    frame->menu = first;
                    frame_changed(c, frame);
                }
            }
            if (second) mdi.window_menu = second;
            if (first && active && (active->style & maximized)) mdi_buttons(c, client, active);
            mdi_windows(c, client);
            return previous;
        }
        case 0x234: mdi_windows(c, client); return mdi.frame_menu; // WM_MDIREFRESHMENU
        case 0x3f: // sent by a child that moved: recompute the scroll ranges
            mdi.measuring = false;
            mdi_ranges(c, client);
            return 0;
        case 0x114: case 0x115: // WM_HSCROLL, WM_VSCROLL
            mdi_scroll(c, client, id - 0x114, Word(first));
            return 0;
        case 0x05: // WM_SIZE: a maximized child follows the client area
            if (auto w = window(mdi.active); w && (w->style & maximized)) mdi_maximize(c, client, w, true);
            return 0;
        case 0x07: // WM_SETFOCUS: the active child takes the focus
            if (window(mdi.active)) set_focus(c, mdi.active);
            return 0;
        default: return default_proc(c, client, id, first, second);
        }
    }

    // DefFrameProc, DefMDIChildProc and TranslateMDISysAccel.
    // Combo box geometry, menu bar geometry, window animation, layered
    // window updates and cursor files.
    bool frame_request(std::string_view name, Call& c, Va& result) {
        constexpr std::string_view names[]{"GetComboBoxInfo", "GetMenuBarInfo", "GetMenuItemRect", "AnimateWindow",
            "UpdateLayeredWindow", "UpdateLayeredWindowIndirect", "LoadCursorFromFileW", "LoadCursorFromFileA"};
        if (std::ranges::find(names, name) == std::end(names)) return false;
        auto done = [&](Va value) { result = value; return true; };
        auto failed = [&](Word error, Va value = 0) { result = fail(c, error, value); return true; };
        // Guest-supplied file paths are never loaded.
        if (name.starts_with("LoadCursorFromFile")) return failed(c.arg(0) ? 50 : 87);
        auto win = window(c.arg(0));
        if (!win) return failed(1400);
        if (name == "GetComboBoxInfo") {
            if (!c.arg(1) || c.memory.read<Word>(c.arg(1)) != 64) return failed(87);
            return done(send(c, win, 0x164, 0, c.arg(1)) ? 1 : fail(c, 87)); // CB_GETCOMBOBOXINFO
        }
        if (name == "GetMenuBarInfo" || name == "GetMenuItemRect") {
            // Menu bars take space above the client area but are not drawn.
            // The items have no layout, so each has an empty rectangle.
            const auto origin = screen_rect(win);
            const int height = int(desktop::system_metric(15, screen_bounds()));
            const bool present = !(win->style & (child_style | minimized)) && menus.contains(win->menu);
            const Rect empty{origin.left, origin.top - (present ? height : 0), origin.left,
                             origin.top - (present ? height : 0)};
            const Rect whole = present ? Rect{origin.left, origin.top - height, origin.right, origin.top - 1} : empty;
            if (name == "GetMenuItemRect") {
                const Va menu = c.arg(1) ? c.arg(1) : win->menu;
                if (!menus.contains(menu) || !c.arg(3) || (menu != win->menu && menu != win->system_menu)) return failed(87);
                if (std::int64_t(Word(c.arg(2))) >= std::int64_t(std::int32_t(Word(nested("GetMenuItemCount", c, {menu}))))) return failed(87);
                c.memory.write(c.arg(3), empty);
                return done(1);
            }
            struct Bar { Word size; Rect bar; Word pad; Va menu, window; Word focus, tail; };
            static_assert(sizeof(Bar) == 48);
            const auto object = std::int32_t(Word(c.arg(1)));
            const auto item = std::int32_t(Word(c.arg(2)));
            if (!c.arg(3) || c.memory.read<Word>(c.arg(3)) != sizeof(Bar)) return failed(87);
            Va menu{};
            if (object == -3) menu = is_child(win->style) ? 0 : win->menu;       // OBJID_MENU
            else if (object == -1) menu = win->system_menu;                         // OBJID_SYSMENU
            else return failed(1401); // OBJID_CLIENT names a popup menu window; none is open
            if (!menus.contains(menu)) return failed(1401);
            if (item < 0 || item > std::int32_t(Word(nested("GetMenuItemCount", c, {menu})))) return failed(87);
            c.memory.write(c.arg(3), Bar{sizeof(Bar), object == -3 && !item ? whole : empty, 0, menu, 0, 0, 0});
            return done(1);
        }
        if (name == "AnimateWindow") {
            // (hwnd, milliseconds, flags): the final state is shown at once.
            const Word flags = Word(c.arg(2));
            constexpr Word hide = 0x10000, activate_flag = 0x20000, center = 0x10, blend = 0x80000;
            if ((flags & blend) && (flags & center)) return failed(87);
            const bool visible = shown(win);
            if (bool(flags & hide) != visible) return failed(87); // already in the requested state
            if (flags & hide) {
                display(c, win, 0);
                return done(1);
            }
            display(c, win, (flags & activate_flag) ? 5 : 8);
            if ((flags & activate_flag) && window(win->hwnd)) activate(c, win);
            return done(1);
        }
        // UpdateLayeredWindow(hwnd, dst dc, dst point, size, src dc, src point, key, blend, flags)
        Va args[9];
        if (name == "UpdateLayeredWindowIndirect") {
            const auto info = c.arg(1);
            if (!info || c.memory.read<Word>(info) != 80) return failed(87);
            constexpr unsigned offsets[]{8, 16, 24, 32, 40, 48, 56, 64};
            args[0] = c.arg(0);
            for (int i = 0; i < 8; ++i) args[i + 1] = c.memory.read<Va>(info + offsets[i]);
            args[6] = Word(args[6]);
            args[8] = Word(args[8]);
        } else {
            for (int i = 0; i < 9; ++i) args[i] = c.arg(i);
        }
        const Word flags = Word(args[8]);
        const bool indirect = name == "UpdateLayeredWindowIndirect"; // knows ULW_EX_NORESIZE
        if (!(win->extended & 0x80000) || (flags & (indirect ? ~15u : ~7u)) ||
            (win->theme_if() && win->theme_if()->layered)) return failed(87);
        auto bounds = window_rect(win);
        int x = bounds.left, y = bounds.top, width = bounds.right - bounds.left, height = bounds.bottom - bounds.top;
        if (args[2]) { x = c.memory.read<int>(args[2]); y = c.memory.read<int>(args[2] + 4); }
        if (args[3]) { width = c.memory.read<int>(args[3]); height = c.memory.read<int>(args[3] + 4); }
        if (width <= 0 || height <= 0) return failed(87);
        if ((flags & 8) && (width != bounds.right - bounds.left || height != bounds.bottom - bounds.top)) return failed(1462);
        if (args[2] || args[3]) {
            position(c, win, WindowPos{win->hwnd, 0, x, y, width, height, 0x14}); // NOZORDER | NOACTIVATE
            if (!window(win->hwnd)) return failed(1400);
        }
        if (flags & 1) win->theme().color_key = Word(args[6]);
        if (args[7] && (flags & 2)) win->theme().alpha = (c.memory.read<Word>(args[7]) >> 16) & 255;
        if (args[4]) {
            // The window shows the source bitmap; there is no desktop
            // behind an offscreen frame to blend with.
            Point source{};
            if (args[5]) source = c.memory.read<Point>(args[5]);
            const auto dc = acquire(c, win, false);
            const auto copied = nested("BitBlt", c, {dc, 0, 0, Va(Word(width)), Va(Word(height)), args[4],
                                                     Va(Word(source.x)), Va(Word(source.y)), 0xcc0020});
            if (auto it = dcs.find(dc); it != dcs.end()) {
                win->surface->present();
                ++stats.paints;
                dcs.erase(it);
            }
            if (!copied) return failed(87);
        }
        return done(1);
    }

    static bool metafile_name(std::string_view name) {
        constexpr std::string_view names[]{
            "CreateEnhMetaFileW", "CreateEnhMetaFileA", "CloseEnhMetaFile", "DeleteEnhMetaFile",
            "GetEnhMetaFileHeader", "GetEnhMetaFileBits", "SetEnhMetaFileBits", "GetEnhMetaFileDescriptionW",
            "GetEnhMetaFileDescriptionA", "GetEnhMetaFilePaletteEntries", "CopyEnhMetaFileW", "CopyEnhMetaFileA",
            "GetEnhMetaFileW", "GetEnhMetaFileA", "PlayEnhMetaFile", "EnumEnhMetaFile", "PlayEnhMetaFileRecord",
            "GetWinMetaFileBits", "SetWinMetaFileBits", "CreateMetaFileW", "CreateMetaFileA", "CloseMetaFile",
            "DeleteMetaFile", "GetMetaFileBitsEx", "SetMetaFileBitsEx", "CopyMetaFileW", "CopyMetaFileA",
            "PlayMetaFile", "GetMetaFileW", "GetMetaFileA"};
        return std::ranges::find(names, name) != std::end(names);
    }

    // Draws metafile transfers through StretchDIBits with a coordinate map.
    bool play_blits(Call& c, Va dc, const std::vector<metafiles::Blit>& blits, const EnumMapping& map) {
        for (const auto& b : blits) {
            Staging staging(c.memory, b.info.size() + b.bits.size());
            c.memory.write(staging.address, b.info.data(), b.info.size());
            c.memory.write(staging.address + b.info.size(), b.bits.data(), b.bits.size());
            const auto x = std::lround(map.x + b.x * map.scale_x), y = std::lround(map.y + b.y * map.scale_y);
            const auto right = std::lround(map.x + (b.x + b.width) * map.scale_x);
            const auto bottom = std::lround(map.y + (b.y + b.height) * map.scale_y);
            if (right == x || bottom == y) continue;
            const auto drawn = nested("StretchDIBits", c, {dc, Va(Word(int(x))), Va(Word(int(y))), Va(Word(int(right - x))),
                Va(Word(int(bottom - y))), Va(Word(b.source_x)), Va(Word(b.source_y)), Va(Word(b.source_width)),
                Va(Word(b.source_height)), staging.address + b.info.size(), staging.address, Va(b.usage), Va(b.rop)});
            if (!drawn) return false;
        }
        return true;
    }

    // The picture frame of an EMF mapped onto a destination rectangle.
    static EnumMapping frame_mapping(const metafiles::EmfPlay& play, Rect target) {
        const double left = play.frame.left / 100. * play.pixels_per_mm_x, top = play.frame.top / 100. * play.pixels_per_mm_y;
        const double right = play.frame.right / 100. * play.pixels_per_mm_x, bottom = play.frame.bottom / 100. * play.pixels_per_mm_y;
        EnumMapping map;
        map.scale_x = right > left ? (target.right - target.left) / (right - left) : 1;
        map.scale_y = bottom > top ? (target.bottom - target.top) / (bottom - top) : 1;
        map.x = target.left - left * map.scale_x;
        map.y = target.top - top * map.scale_y;
        return map;
    }

    bool metafile_request(std::string_view name, Call& c, Va& result) {
        if (!metafile_name(name)) return false;
        auto done = [&](Va value) { result = value; return true; };
        auto failed = [&](Word error, Va value = 0) { result = fail(c, error, value); return true; };
        auto store = [&](bool enhanced, metafiles::Bytes bytes) {
            const auto id = gdi_handle();
            metafile_objects[id] = {enhanced, std::move(bytes)};
            return id;
        };
        auto find = [&](Va id, bool enhanced) -> Metafile* {
            auto it = metafile_objects.find(id);
            return it == metafile_objects.end() || it->second.enhanced != enhanced ? nullptr : &it->second;
        };
        const auto screen = screen_bounds();
        const int screen_width = screen.right - screen.left, screen_height = screen.bottom - screen.top;

        if (name.starts_with("CreateEnhMetaFile") || name.starts_with("CreateMetaFile")) {
            // (reference dc, file, frame, description) or (file). Disk metafiles
            // would write guest-named files, which this runtime does not do.
            const bool enhanced = name.starts_with("CreateEnh"), ansi = name.ends_with('A');
            if (c.arg(enhanced ? 1 : 0)) return failed(50);
            Recording rec;
            rec.enhanced = enhanced;
            rec.width = std::max(1, screen_width);
            rec.height = std::max(1, screen_height);
            if (enhanced && c.arg(2)) {
                const auto frame = c.memory.read<Rect>(c.arg(2));
                if (frame.right <= frame.left || frame.bottom <= frame.top) return failed(87);
                rec.framed = true;
                rec.frame = {frame.left, frame.top, frame.right, frame.bottom};
                auto floor_px = [](int v) { return int(std::floor(v * 96.0 / 2540)); };
                auto ceil_px = [](int v) { return int(std::ceil(v * 96.0 / 2540)); };
                rec.left = floor_px(frame.left);
                rec.top = floor_px(frame.top);
                rec.width = std::max(1, ceil_px(frame.right) - rec.left);
                rec.height = std::max(1, ceil_px(frame.bottom) - rec.top);
                if (rec.width > 8192 || rec.height > 8192) return failed(8);
            }
            if (enhanced && c.arg(3)) {
                // "application\0picture\0\0"
                for (int zeros = 0, i = 0; i < 512 && zeros < 2; ++i) {
                    const char16_t ch = ansi ? char16_t(c.memory.read<std::uint8_t>(c.arg(3) + Va(i)))
                                             : c.memory.read<char16_t>(c.arg(3) + 2 * Va(i));
                    zeros = ch ? 0 : zeros + 1;
                    rec.description.push_back(ch);
                }
                if (rec.description.size() >= 2 && rec.description.back() == 0) rec.description.pop_back();
                if (rec.description.size() >= 1 && rec.description.back() != 0) rec.description.push_back(0);
            }
            Scratch page(c.memory, 64);
            const std::array<Word, 10> header{40, Word(rec.width), Word(-rec.height), 1 | (32u << 16), 0, 0, 0, 0, 0, 0};
            c.memory.write(page.address, header.data(), sizeof(header));
            const auto dc = nested("CreateCompatibleDC", c, {0});
            if (!dc) return failed(8);
            rec.bitmap = nested("CreateDIBSection", c, {0, page.address, 0, page.address + 48, 0, 0});
            if (!rec.bitmap) { nested("DeleteDC", c, {dc}); return failed(8); }
            rec.bits = c.memory.read<Va>(page.address + 48);
            // Unpainted pixels hold a marker colour until the recording closes.
            const std::vector<Word> blank(std::size_t(rec.width), 0x00fe01fd);
            for (int y = 0; y < rec.height; ++y)
                c.memory.write(rec.bits + Va(y) * Va(rec.width) * 4, blank.data(), blank.size() * 4);
            bitmaps.prepare(rec.bitmap, {0, 0, rec.width, rec.height});
            rec.old = nested("SelectObject", c, {dc, rec.bitmap});
            if (rec.left || rec.top) nested("SetViewportOrgEx", c, {dc, Va(Word(-rec.left)), Va(Word(-rec.top)), 0});
            recordings[dc] = std::move(rec);
            return done(dc);
        }
        if (name == "CloseEnhMetaFile" || name == "CloseMetaFile") {
            auto it = recordings.find(c.arg(0));
            if (it == recordings.end() || it->second.enhanced != (name == "CloseEnhMetaFile")) return failed(6);
            auto rec = std::move(it->second);
            recordings.erase(it);
            bitmaps.publish(rec.bitmap, {0, 0, rec.width, rec.height});
            std::vector<Word> pixels(std::size_t(rec.width) * std::size_t(rec.height));
            c.memory.read(rec.bits, pixels.data(), pixels.size() * 4);
            nested("SelectObject", c, {c.arg(0), rec.old});
            nested("DeleteObject", c, {rec.bitmap});
            nested("DeleteDC", c, {c.arg(0)});
            int left = rec.width, top = rec.height, right = -1, bottom = -1;
            for (int y = 0; y < rec.height; ++y)
                for (int x = 0; x < rec.width; ++x) {
                    auto& p = pixels[std::size_t(y) * std::size_t(rec.width) + std::size_t(x)];
                    if ((p & 0xffffff) == 0xfe01fd) { p = 0xffffff; continue; }
                    p &= 0xffffff;
                    left = std::min(left, x); top = std::min(top, y);
                    right = std::max(right, x); bottom = std::max(bottom, y);
                }
            metafiles::Picture picture;
            picture.device_width = std::max(1, screen_width);
            picture.device_height = std::max(1, screen_height);
            picture.description = rec.description;
            const bool drawn = right >= left;
            // A framed EMF keeps its whole frame raster; otherwise only the drawing.
            const int cx = rec.framed ? 0 : (drawn ? left : 0), cy = rec.framed ? 0 : (drawn ? top : 0);
            const int cw = rec.framed ? rec.width : (drawn ? right - left + 1 : 0);
            const int ch = rec.framed ? rec.height : (drawn ? bottom - top + 1 : 0);
            if (drawn) picture.bounds = {rec.left + left, rec.top + top, rec.left + right, rec.top + bottom};
            if (cw && ch && (drawn || rec.framed)) {
                metafiles::Blit blit;
                blit.x = rec.left + cx;
                blit.y = rec.top + cy;
                blit.width = blit.source_width = cw;
                blit.height = blit.source_height = ch;
                const std::array<Word, 10> info{40, Word(cw), Word(ch), 1 | (32u << 16), 0, Word(cw * ch * 4), 0, 0, 0, 0};
                blit.info.resize(40);
                std::memcpy(blit.info.data(), info.data(), 40);
                blit.bits.resize(std::size_t(cw) * std::size_t(ch) * 4);
                for (int row = 0; row < ch; ++row) // bottom-up rows
                    std::memcpy(blit.bits.data() + std::size_t(row) * std::size_t(cw) * 4,
                                &pixels[std::size_t(cy + ch - 1 - row) * std::size_t(rec.width) + std::size_t(cx)],
                                std::size_t(cw) * 4);
                picture.blits.push_back(std::move(blit));
            }
            if (rec.framed) picture.frame = rec.frame;
            else if (drawn) {
                auto to_mm = [](int px) { return int(std::lround(px * 2540.0 / 96)); };
                picture.frame = {to_mm(rec.left + left), to_mm(rec.top + top), to_mm(rec.left + right + 1),
                                 to_mm(rec.top + bottom + 1)};
            }
            if (rec.enhanced) return done(store(true, metafiles::build_emf(picture)));
            return done(store(false, metafiles::build_wmf(picture.blits, 0, 0, drawn ? right + 1 : 0, drawn ? bottom + 1 : 0)));
        }
        if (name == "DeleteEnhMetaFile" || name == "DeleteMetaFile") {
            if (!find(c.arg(0), name == "DeleteEnhMetaFile")) return failed(6);
            metafile_objects.erase(c.arg(0));
            return done(1);
        }
        if (name.starts_with("GetEnhMetaFile") && name.size() <= 16) return failed(50); // GetEnhMetaFileW/A: guest files
        if (name.starts_with("GetMetaFile") && name.size() <= 13) return failed(50);
        if (name.starts_with("CopyEnhMetaFile") || name.starts_with("CopyMetaFile")) {
            const bool enhanced = name.starts_with("CopyEnh");
            auto* source = find(c.arg(0), enhanced);
            if (!source) return failed(6);
            if (c.arg(1)) return failed(50);
            return done(store(enhanced, source->bytes));
        }
        if (name == "GetEnhMetaFileBits" || name == "GetMetaFileBitsEx") {
            auto* meta = find(c.arg(0), name == "GetEnhMetaFileBits");
            if (!meta) return failed(6);
            if (!c.arg(2)) return done(meta->bytes.size());
            if (Word(c.arg(1)) < meta->bytes.size()) return failed(122);
            c.memory.write(c.arg(2), meta->bytes.data(), meta->bytes.size());
            return done(meta->bytes.size());
        }
        if (name == "SetEnhMetaFileBits" || name == "SetMetaFileBitsEx") {
            const Word size = Word(c.arg(0));
            if (!c.arg(1) || !size || size > (256u << 20)) return failed(87);
            metafiles::Bytes bytes(size);
            c.memory.read(c.arg(1), bytes.data(), size);
            const bool enhanced = name == "SetEnhMetaFileBits";
            if (enhanced ? !metafiles::valid_emf(bytes) : !metafiles::valid_wmf(bytes)) return failed(13);
            return done(store(enhanced, std::move(bytes)));
        }
        if (name == "GetEnhMetaFileHeader") {
            auto* meta = find(c.arg(0), true);
            if (!meta) return failed(6);
            Word size = 0;
            std::memcpy(&size, meta->bytes.data() + 4, 4);
            const Word header = std::min<Word>(size, 108);
            if (!c.arg(2)) return done(header);
            const Word n = std::min<Word>(header, Word(c.arg(1)));
            c.memory.write(c.arg(2), meta->bytes.data(), n);
            return done(n);
        }
        if (name.starts_with("GetEnhMetaFileDescription")) {
            auto* meta = find(c.arg(0), true);
            if (!meta) return failed(6, Va(Word(-1)));
            Word count = 0, offset = 0;
            std::memcpy(&count, meta->bytes.data() + 60, 4);
            std::memcpy(&offset, meta->bytes.data() + 64, 4);
            if (!count || !offset || std::size_t(offset) + 2 * count > meta->bytes.size()) return done(0);
            if (!c.arg(2)) return done(count);
            const Word n = std::min<Word>(count, Word(c.arg(1)));
            for (Word i = 0; i < n; ++i) {
                char16_t ch;
                std::memcpy(&ch, meta->bytes.data() + offset + 2 * i, 2);
                if (name.ends_with('W')) c.memory.write<char16_t>(c.arg(2) + 2 * i, ch);
                else c.memory.write<char>(c.arg(2) + i, ch < 0x80 ? char(ch) : '?');
            }
            return done(n);
        }
        if (name == "GetEnhMetaFilePaletteEntries") {
            auto* meta = find(c.arg(0), true);
            if (!meta) return failed(6, Va(Word(-1)));
            return done(0); // recorded pictures carry no palette
        }
        if (name == "PlayEnhMetaFile" || name == "EnumEnhMetaFile") {
            const bool enumerate = name == "EnumEnhMetaFile";
            auto* meta = find(c.arg(1), true);
            if (!meta) return failed(6);
            const Va rect_ptr = enumerate ? c.arg(4) : c.arg(2);
            if (!enumerate && !rect_ptr) return failed(87);
            if (enumerate && !c.arg(2)) return failed(87);
            auto bytes = meta->bytes; // the callback may delete the metafile
            Rect target{};
            metafiles::EmfPlay frame_only;
            std::memcpy(&frame_only.frame, bytes.data() + 24, 16);
            Word dx = 0, dy = 0, mx = 0, my = 0;
            std::memcpy(&dx, bytes.data() + 72, 4); std::memcpy(&dy, bytes.data() + 76, 4);
            std::memcpy(&mx, bytes.data() + 80, 4); std::memcpy(&my, bytes.data() + 84, 4);
            if (dx && dy && mx && my) { frame_only.pixels_per_mm_x = double(dx) / mx; frame_only.pixels_per_mm_y = double(dy) / my; }
            EnumMapping map;
            if (rect_ptr) {
                target = c.memory.read<Rect>(rect_ptr);
                map = frame_mapping(frame_only, target);
            }
            if (!enumerate) {
                auto play = metafiles::emf_blits(bytes);
                if (!play) return failed(13);
                return done(play_blits(c, c.arg(0), play->blits, map));
            }
            // EnumEnhMetaFile(dc, metafile, proc, data, rect)
            std::uint16_t handles = 1;
            std::memcpy(&handles, bytes.data() + 56, 2);
            handles = std::max<std::uint16_t>(handles, 1);
            Staging staging(c.memory, bytes.size() + 8 * handles);
            c.memory.write(staging.address, bytes.data(), bytes.size());
            const Va table = staging.address + ((bytes.size() + 7) & ~std::size_t(7));
            c.memory.write<Va>(table, c.arg(1));
            enum_mappings.push_back(map);
            Va outcome = 1;
            for (std::size_t at = 0; at < bytes.size();) {
                Word size = 0;
                std::memcpy(&size, bytes.data() + at + 4, 4);
                if (!c.callback(c.arg(2), std::array<Va, 5>{c.arg(0), table, staging.address + at, handles, c.arg(3)})) {
                    outcome = 0;
                    break;
                }
                at += size;
            }
            enum_mappings.pop_back();
            return done(outcome);
        }
        if (name == "PlayEnhMetaFileRecord") {
            // (dc, handle table, record, handles): within EnumEnhMetaFile its frame map applies.
            if (!c.arg(2)) return failed(87);
            const auto size = c.memory.read<Word>(c.arg(2) + 4);
            if (size < 8 || size > (256u << 20)) return failed(13);
            metafiles::Bytes record(size);
            c.memory.read(c.arg(2), record.data(), size);
            std::optional<metafiles::Blit> blit;
            if (!metafiles::emf_record(record, blit)) return failed(50);
            if (!blit) return done(1);
            const auto map = enum_mappings.empty() ? EnumMapping{} : enum_mappings.back();
            return done(play_blits(c, c.arg(0), {*blit}, map));
        }
        if (name == "PlayMetaFile") {
            auto* meta = find(c.arg(1), false);
            if (!meta) return failed(6);
            auto play = metafiles::wmf_blits(meta->bytes);
            if (!play) return failed(13);
            EnumMapping map;
            map.x = -play->origin_x;
            map.y = -play->origin_y;
            return done(play_blits(c, c.arg(0), play->blits, map));
        }
        if (name == "GetWinMetaFileBits") {
            // (emf, bytes, buffer, map mode, reference dc)
            auto* meta = find(c.arg(0), true);
            if (!meta) return failed(6);
            auto play = metafiles::emf_blits(meta->bytes);
            if (!play) return failed(50);
            int left = 0, top = 0, right = 0, bottom = 0;
            std::memcpy(&left, meta->bytes.data() + 8, 4); std::memcpy(&top, meta->bytes.data() + 12, 4);
            std::memcpy(&right, meta->bytes.data() + 16, 4); std::memcpy(&bottom, meta->bytes.data() + 20, 4);
            const auto bytes = metafiles::build_wmf(play->blits, left, top, std::max(0, right - left + 1), std::max(0, bottom - top + 1));
            if (!c.arg(2)) return done(bytes.size());
            if (Word(c.arg(1)) < bytes.size()) return failed(122);
            c.memory.write(c.arg(2), bytes.data(), bytes.size());
            return done(bytes.size());
        }
        // SetWinMetaFileBits(bytes, buffer, reference dc, METAFILEPICT)
        const Word size = Word(c.arg(0));
        if (!c.arg(1) || !size || size > (256u << 20)) return failed(87);
        metafiles::Bytes wmf(size);
        c.memory.read(c.arg(1), wmf.data(), size);
        auto play = metafiles::wmf_blits(wmf);
        if (!play) return failed(13);
        metafiles::Picture picture;
        picture.device_width = std::max(1, screen_width);
        picture.device_height = std::max(1, screen_height);
        int left = INT32_MAX, top = INT32_MAX, right = INT32_MIN, bottom = INT32_MIN;
        for (auto& b : play->blits) {
            b.x -= play->origin_x;
            b.y -= play->origin_y;
            left = std::min(left, b.x); top = std::min(top, b.y);
            right = std::max(right, b.x + b.width - 1); bottom = std::max(bottom, b.y + b.height - 1);
        }
        if (!play->blits.empty()) picture.bounds = {left, top, right, bottom};
        auto to_mm = [](int px) { return int(std::lround(px * 2540.0 / 96)); };
        if (c.arg(3)) {
            // METAFILEPICT { mode, x extent, y extent, HMETAFILE } in .01 mm for the scalable modes
            const auto mode = c.memory.read<std::int32_t>(c.arg(3));
            const auto ex = c.memory.read<std::int32_t>(c.arg(3) + 4), ey = c.memory.read<std::int32_t>(c.arg(3) + 8);
            if ((mode == 7 || mode == 8) && ex > 0 && ey > 0) picture.frame = {0, 0, ex, ey};
        }
        if (!picture.frame.right && !play->blits.empty())
            picture.frame = {to_mm(left), to_mm(top), to_mm(right + 1), to_mm(bottom + 1)};
        picture.blits = std::move(play->blits);
        return done(store(true, metafiles::build_emf(picture)));
    }

    // Property sheet pages: the PROPSHEETPAGE (with any application data
    // after it) is copied to guest memory, which is what the page callback
    // and the HPROPSHEETPAGE refer to.
    bool page_request(std::string_view name, Call& c, Va& result) {
        if (name != "CreatePropertySheetPageW" && name != "CreatePropertySheetPageA" && name != "DestroyPropertySheetPage")
            return false;
        auto done = [&](Va value) { result = value; return true; };
        auto failed = [&](Word error, Va value = 0) { result = fail(c, error, value); return true; };
        constexpr Word use_ref_parent = 0x40, use_callback = 0x80;
        if (name == "DestroyPropertySheetPage") {
            auto it = property_pages.find(c.arg(0));
            if (it == property_pages.end()) return failed(6);
            const auto page = it->first;
            const Word flags = c.memory.read<Word>(page + 4);
            if (flags & use_callback)
                if (const auto callback = c.memory.read<Va>(page + 56))
                    c.callback(callback, std::array<Va, 3>{0, 1, page}); // PSPCB_RELEASE
            if (flags & use_ref_parent)
                if (const auto parent = c.memory.read<Va>(page + 64))
                    c.memory.write<Word>(parent, c.memory.read<Word>(parent) - 1);
            c.memory.unmap(page, it->second.bytes);
            property_pages.erase(page);
            return done(1);
        }
        if (!c.arg(0)) return failed(87);
        const Word size = c.memory.read<Word>(c.arg(0));
        if (size < 72 || size > 65536) return failed(87); // PROPSHEETPAGE_V1 is the smallest
        const bool ansi = name.ends_with('A');
        // The strings that the page uses later are copied too.
        const Word wanted = c.memory.read<Word>(c.arg(0) + 4);
        std::vector<std::pair<Va, std::string>> strings;
        Va total = (Va(size) + 7) & ~Va(7);
        auto keep = [&](Va offset, bool used) {
            const auto text = used ? c.memory.read<Va>(c.arg(0) + offset) : 0;
            if (text <= 0xffff) return;
            std::string bytes;
            if (ansi) bytes = c.narrow(text) + '\0';
            else {
                const auto wide = c.wide(text);
                bytes.assign(reinterpret_cast<const char*>(wide.c_str()), 2 * (wide.size() + 1));
            }
            total += (bytes.size() + 7) & ~std::size_t(7);
            strings.emplace_back(offset, std::move(bytes));
        };
        keep(16, !(wanted & 1));            // pszTemplate without PSP_DLGINDIRECT
        keep(24, (wanted & 4) != 0);        // pszIcon with PSP_USEICONID
        keep(32, (wanted & 8) != 0);        // pszTitle with PSP_USETITLE
        keep(72, size >= 80 && (wanted & 0x1000)); // PSP_USEHEADERTITLE
        keep(80, size >= 88 && (wanted & 0x2000)); // PSP_USEHEADERSUBTITLE
        const Va length = (total + page_size - 1) & ~(page_size - 1);
        Va page = 0x62200010000; // programs test handles as 32-bit values
        while (page <= 0x62300000000 - length) {
            const auto part = c.memory.region(page);
            if (!part.allocation_base && part.end - page >= length) break;
            page = part.end;
        }
        if (page > 0x62300000000 - length) return failed(8);
        c.memory.map(page, length, Read | Write);
        std::vector<std::uint8_t> copy(size);
        c.memory.read(c.arg(0), copy.data(), size);
        c.memory.write(page, copy.data(), size);
        auto at = page + ((Va(size) + 7) & ~Va(7));
        for (const auto& [offset, bytes] : strings) {
            c.memory.write(at, bytes.data(), bytes.size());
            c.memory.write(page + offset, at);
            at += (bytes.size() + 7) & ~std::size_t(7);
        }
        property_pages[page] = {length, ansi};
        const Word flags = c.memory.read<Word>(page + 4);
        if (flags & use_ref_parent)
            if (const auto parent = c.memory.read<Va>(page + 64))
                c.memory.write<Word>(parent, c.memory.read<Word>(parent) + 1);
        if ((flags & use_callback) && size > 72)
            if (const auto callback = c.memory.read<Va>(page + 56))
                c.callback(callback, std::array<Va, 3>{0, 0, page}); // PSPCB_ADDREF
        return done(page);
    }

    // PropertySheet(PROPSHEETHEADER).
    Va property_sheet(Call& c, bool ansi) {
        using sheets::Sheet;
        const auto header = c.arg(0);
        if (!header || c.memory.read<Word>(header) < 72) return fail(c, 87, Va(-1)); // PROPSHEETHEADER_V1_SIZE
        auto pointer = [&](Va offset) { return c.memory.read<Va>(header + offset); };
        const Word flags = c.memory.read<Word>(header + 4), count = c.memory.read<Word>(header + 40);
        const Va module = pointer(16);
        // The owner of a sheet is never a child window.
        auto owner = window(pointer(8));
        while (owner && is_child(owner->style) && owner->parent) owner = window(owner->parent);
        sheets::Site site;
        const auto load_string = [this, &memory = c.memory](Va instance, Va id) {
            Scratch page(memory);
            const std::array<Va, 4> args{instance, id, page.address, 0};
            Call query(memory, args);
            const auto n = resources ? resources->dispatch("LoadStringW", query).value() : 0;
            std::u16string text(n, 0);
            if (n) memory.read(memory.read<Va>(page.address), text.data(), 2 * n);
            return text;
        };
        site.string = load_string;
        site.dialog = [this, &memory = c.memory](Va instance, Va name, bool narrow) {
            Call query(memory, std::span<const Va>{});
            return dialogs::resource(query, resources, instance, name, narrow);
        };
        site.known = [this](Va page) {
            const auto it = property_pages.find(page);
            return it == property_pages.end() ? std::nullopt : std::optional(it->second.ansi);
        };
        // The sheet belongs to the window, and these functions to the sheet.
        const auto self = std::make_shared<std::weak_ptr<Window>>();
        site.first = [this](Va dialog) {
            const auto page = window(dialog);
            return page ? next_control(page, 0, false, false) : 0;
        };
        site.settle = [this, self, base = owner ? std::optional(owner->outer) : std::nullopt](Call& c, controls::Extent client) {
            const auto dialog = self->lock();
            if (!dialog) return;
            const int width = dialog->outer.right - dialog->outer.left - dialog->area.right + client.width;
            const int height = dialog->outer.bottom - dialog->outer.top - dialog->area.bottom + client.height;
            // Beside the owner, or a little into the screen.
            const auto area = desktop::work_area(screen_bounds());
            const int x = base ? base->left : area.left + 26, y = base ? base->top : area.top + 26;
            position(c, dialog, {dialog->hwnd, 0, std::max(area.left, std::min(x, area.right - width)),
                                 std::max(area.top, std::min(y, area.bottom - height)), width, height, 0x14}); // NOZORDER | NOACTIVATE
        };
        site.keys = [this, self](Call& c, Va message) {
            const auto dialog = self->lock();
            return dialog && !dialog->destroying && dialog_key(c, dialog, message);
        };
        auto sheet = std::make_shared<Sheet>(std::move(site), flags, ansi);
        const Va callback = flags & Sheet::use_callback ? pointer(64) : 0;
        const bool modal = !(flags & Sheet::modeless);

        Hwnd win;
        bool enable_owner{};
        {
            Constructing building(constructing);
            Scratch layout(c.memory, Sheet::template_bytes);
            sheet->frame(c.memory, layout.address);
            if (callback) c.callback(callback, std::array<Va, 3>{0, 2, layout.address}); // PSCB_PRECREATE
            win = window(nested("CreateDialogIndirectParamW", c, {module, layout.address, owner ? owner->hwnd : pointer(8), 0, 0}));
            if (!win) return Va(-1);
            win->sheet = sheet;
            *self = win;
            ControlHost host(*this, c, win);
            Va icon = flags & Sheet::use_icon ? pointer(24) : 0;
            if (flags & Sheet::use_icon_id) icon = host.service(ansi ? "LoadIconA" : "LoadIconW", {module, pointer(24)});
            sheet->build(host, win->dialog->units, icon);
            const auto title = pointer(32);
            sheet->caption(host, !title ? std::u16string{} : title <= 0xffff ? load_string(module, title) :
                                 ansi ? acp::decode(c.narrow(title)) : c.wide(title), flags & Sheet::proptitle);
            if (modal && owner && !win->destroying && !(owner->style & disabled)) {
                enable_owner = true;
                nested("EnableWindow", c, {owner->hwnd, 0});
            }
            if (callback && !win->destroying) c.callback(callback, std::array<Va, 3>{win->hwnd, 1, 0}); // PSCB_INITIALIZED
            Va entry = pointer(56);
            for (Word i = 0; i < count && !win->destroying; ++i) {
                sheet->add(host, flags & Sheet::pages_inline ? entry : c.memory.read<Va>(entry), i);
                entry += flags & Sheet::pages_inline ? c.memory.read<Word>(entry) : 8;
            }
            int first = int(c.memory.read<Word>(header + 48));
            if (flags & Sheet::start_by_name) {
                const auto name = pointer(48);
                first = name <= 0xffff ? sheet->find(host, Word(name)) : 0;
            }
            if (!win->destroying) sheet->start(host, first);
            if (!win->destroying && (!modal || !sheet->empty())) {
                const auto focus = input_of(c).focus;
                show(c, win, true);
                show_activates(c, win);
                if (!win->destroying && window(focus) && dialog_member(win, window(focus))) set_focus(c, focus);
            }
        }
        if (!modal) return win->destroying ? 0 : win->hwnd;
        if (!sheet->empty()) modal_pump(c, win);
        const auto answer = sheet->result.value_or(win->dialog->result.value_or(0));
        // The owner is enabled first: it is to become the active window.
        if (enable_owner && !owner->destroying) nested("EnableWindow", c, {owner->hwnd, 1});
        if (!win->destroying) remove(c, win);
        return answer;
    }

    bool mdi_request(std::string_view name, Call& c, Va& result) {
        if (name != "TranslateMDISysAccel" && !name.starts_with("DefFrameProc") && !name.starts_with("DefMDIChildProc"))
            return false;
        auto done = [&](Va value) { result = value; return true; };
        auto failed = [&](Word error, Va value = 0) { result = fail(c, error, value); return true; };
        if (name == "TranslateMDISysAccel") {
            auto client = window(c.arg(0));
            if (!client || !client->mdi || !c.arg(1)) return done(0);
            const auto m = c.memory.read<Message>(c.arg(1));
            if (m.id != 0x100 && m.id != 0x104) return done(0);
            if (!(keyboard.keys[0x11] & 128) || (keyboard.keys[0x12] & 128)) return done(0);
            auto active = window(client->mdi->active);
            if (!active) return done(0);
            const bool shift = keyboard.keys[0x10] & 128;
            if (m.w == 0x73) { send(c, active, 0x112, 0xf060, 0); return done(1); } // Ctrl+F4: SC_CLOSE
            if (m.w == 0x75 || m.w == 0x09) { // Ctrl+F6 or Ctrl+Tab
                send(c, client, 0x224, active->hwnd, shift);
                return done(1);
            }
            return done(0);
        }
        const bool frame = name.starts_with("DefFrameProc");
        const bool ansi = name.ends_with('A');
        auto win = window(c.arg(0));
        if (!win) return failed(1400);
        const unsigned base = frame ? 2 : 1;
        const Word id = Word(c.arg(base));
        const Va first = c.arg(base + 1), second = c.arg(base + 2);
        if (frame) {
            auto client = window(c.arg(1));
            if (client && client->mdi) {
                if (id == 0x05) { // WM_SIZE: the client fills the frame's client area
                    position(c, client, {client->hwnd, 0, win->area.left, win->area.top, win->area.right - win->area.left,
                                         win->area.bottom - win->area.top, 0x14});
                    return done(0);
                }
                if (id == 0x07) { set_focus(c, client->hwnd); return done(0); } // WM_SETFOCUS
                if (id == 0x111) { // WM_COMMAND: window-menu items activate children
                    const Word command = Word(first & 0xffff);
                    if (auto active = window(client->mdi->active); active && client->mdi->augmented &&
                        command >= 0xf000 && command <= 0xf190) { // from the maximized child's buttons or system menu
                        send(c, active, 0x112, command, second);
                        return done(0);
                    }
                    for (auto child_id : mdi_children(client))
                        if (auto child = window(child_id); child && Word(child->menu) == command) {
                            mdi_activate(c, client, child_id);
                            return done(0);
                        }
                }
            }
            return done(default_proc(c, win, id, first, second, ansi));
        }
        auto client = window(win->parent);
        if (client && client->mdi) {
            switch (id) {
            case 0x22: // WM_CHILDACTIVATE
                mdi_activate(c, client, win->hwnd);
                return done(0);
            case 0x24: { // WM_GETMINMAXINFO: the client area fills the MDI client
                default_proc(c, win, id, first, second, ansi);
                auto l = c.memory.read<Limits>(second);
                const auto edge = desktop::frame(win->style, win->extended, false);
                l.size = {client->area.right + edge.left + edge.right, client->area.bottom + edge.top + edge.bottom};
                l.position = {-edge.left, -edge.top};
                c.memory.write(second, l);
                return done(0);
            }
            case 0x03: case 0x05: // WM_MOVE, WM_SIZE
                if (!(win->extended & 0x40)) break; // not created through WM_MDICREATE or WS_EX_MDICHILD
                if (id == 5 && client->mdi->active == win->hwnd) {
                    if (first == 2) mdi_buttons(c, client, win);
                    else if (!(win->style & maximized)) mdi_buttons(c, client, {});
                }
                if (!std::exchange(client->mdi->measuring, true))
                    nested("PostMessageW", c, {client->hwnd, 0x3f, 0, 0});
                break;
            case 0x0c: // WM_SETTEXT
                result = default_proc(c, win, id, first, second, ansi);
                if (!client->destroying) mdi_windows(c, client);
                return true;
            case 0x07: // WM_SETFOCUS
                if (client->mdi->active != win->hwnd) mdi_activate(c, client, win->hwnd);
                break;
            case 0x10: // WM_CLOSE: the client destroys the child
                send(c, client, 0x221, win->hwnd);
                return done(0);
            case 0x112: { // WM_SYSCOMMAND
                const Word command = Word(first) & 0xfff0;
                if (command == 0xf030) { mdi_maximize(c, client, win, true); return done(0); }  // SC_MAXIMIZE
                if (command == 0xf120) { mdi_maximize(c, client, win, false); return done(0); } // SC_RESTORE
                if (command == 0xf040) { send(c, client, 0x224, win->hwnd, 0); return done(0); } // SC_NEXTWINDOW
                if (command == 0xf060) { send(c, win, 0x10); return done(0); }                    // SC_CLOSE
                break;
            }
            default: break;
            }
        }
        return done(default_proc(c, win, id, first, second, ansi));
    }

    // Moves client pixels by (dx, dy) inside `area`, changing only bits in
    // `clip`. Returns the uncovered part of area & clip, which needs paint.
    Region scroll_pixels(offscreen::Surface& surface, Rect area, Rect clip, int dx, int dy) {
        const auto bounds = intersection(area, clip);
        const auto destination = intersection(shifted(area, dx, dy), bounds);
        if (!destination.empty()) {
            const auto source = shifted(destination, -dx, -dy);
            std::vector<Color> pixels(std::size_t(destination.right - destination.left) * std::size_t(destination.bottom - destination.top));
            surface.read(source, pixels);
            surface.write(destination, pixels);
        }
        Region uncovered = bounds.empty() ? Region{} : Region{bounds};
        if (!destination.empty()) subtract(uncovered, destination);
        return uncovered;
    }

    void show_bars(Call& c, const Hwnd& win, Word mask, bool visible_bars) {
        const Word style = visible_bars ? win->style | mask : win->style & ~mask;
        if (style == win->style) return;
        win->style = style;
        frame_changed(c, win);
    }

    Va scroll_request(std::string_view name, Call& c) {
        if (name == "ScrollDC") {
            // (dc, dx, dy, scroll rect, clip rect, update region, update rect)
            auto it = dcs.find(c.arg(0));
            if (it == dcs.end()) return fail(c, 6);
            auto& dc = it->second;
            auto& target = surface(dc);
            const Rect all = bounds(dc.clip);
            const Rect area = c.arg(3) ? c.memory.read<Rect>(c.arg(3)) : all;
            Rect clip = c.arg(4) ? intersection(c.memory.read<Rect>(c.arg(4)), all) : all;
            if (dc.bitmap) bitmaps.prepare(dc.bitmap, clip);
            auto uncovered = scroll_pixels(target, area, clip, int(c.arg(1)), int(c.arg(2)));
            bitmaps.publish(dc.bitmap, clip);
            if (c.arg(5)) {
                auto shape = shapes.find(c.arg(5));
                if (shape == shapes.end()) return fail(c, 6);
                shape->second = uncovered;
            }
            if (c.arg(6)) c.memory.write(c.arg(6), bounds(uncovered));
            return 1;
        }
        if (name == "EnableScrollBar") {
            auto win = window(c.arg(0));
            if (!win) return fail(c, 1400);
            const Word bar = Word(c.arg(1)), arrows = Word(c.arg(2));
            if (bar > 3 || arrows > 3) return fail(c, 87);
            bool changed = false;
            for (Word index : {0u, 1u}) {
                if (bar == 2) { if (index) break; } // SB_CTL: the control's own bar
                else if (bar != 3 && bar != index) continue;
                auto& scroll = win->scroll[bar == 2 ? (win->style & 1 ? 1 : 0) : index];
                changed |= scroll.arrows != arrows;
                scroll.arrows = arrows;
            }
            return changed;
        }
        // ScrollWindow(hwnd, dx, dy, scroll, clip) and
        // ScrollWindowEx(hwnd, dx, dy, scroll, clip, region, update, flags).
        auto win = window(c.arg(0));
        if (!win) return fail(c, 1400);
        const bool extended = name == "ScrollWindowEx";
        const int dx = int(c.arg(1)), dy = int(c.arg(2));
        const Rect area = c.arg(3) ? c.memory.read<Rect>(c.arg(3)) : win->area;
        const Rect clip = c.arg(4) ? intersection(c.memory.read<Rect>(c.arg(4)), win->area) : win->area;
        // ScrollWindow invalidates and erases; without a scroll rectangle
        // it also moves the children.
        const Word flags = extended ? Word(c.arg(7)) : (c.arg(3) ? 6u : 7u);
        if (caret.owner == win->hwnd && !caret.hidden) { caret.x += dx; caret.y += dy; }
        auto uncovered = scroll_pixels(*win->surface, area, clip, dx, dy);
        win->surface->present();
        // The pending update region moves with the scrolled pixels.
        Region moved;
        for (auto r : win->dirty) {
            auto inside = intersection(r, area);
            if (inside.empty()) { moved.push_back(r); continue; }
            auto shifted_part = intersection(shifted(inside, dx, dy), clip);
            if (!shifted_part.empty()) moved.push_back(shifted_part);
            Region rest{r};
            subtract(rest, inside);
            moved.insert(moved.end(), rest.begin(), rest.end());
        }
        win->dirty = std::move(moved);
        if (flags & 1) { // SW_SCROLLCHILDREN
            std::vector<Va> ids;
            for (auto id : order)
                if (auto w = window(id); w && w->parent == win->hwnd &&
                    (!c.arg(3) || !intersection(w->outer, area).empty())) ids.push_back(id);
            for (auto id : ids)
                if (auto w = window(id))
                    position(c, w, {w->hwnd, 0, w->outer.left + dx, w->outer.top + dy, 0, 0, 0x15}); // NOSIZE|NOZORDER|NOACTIVATE
        }
        if (flags & 2) for (auto r : uncovered) win->invalidate(r, flags & 4); // SW_INVALIDATE, SW_ERASE
        if (extended) {
            if (c.arg(5)) {
                auto shape = shapes.find(c.arg(5));
                if (shape == shapes.end()) return fail(c, 6);
                shape->second = uncovered;
            }
            if (c.arg(6)) c.memory.write(c.arg(6), bounds(uncovered));
            return uncovered.empty() ? 1 : uncovered.size() == 1 ? 2 : 3;
        }
        return 1;
    }

    // The 20 static colours of the default and system palettes.
    static constexpr Word static_colors[]{
        0x000000, 0x000080, 0x008000, 0x008080, 0x800000, 0x800080, 0x808000, 0xc0c0c0, 0xc0dcc0, 0xf0caa6,
        0xf0fbff, 0xa4a0a0, 0x808080, 0x0000ff, 0x00ff00, 0x00ffff, 0xff0000, 0xff00ff, 0xffff00, 0xffffff,
    };

    static std::vector<Word> halftone() {
        std::vector<Word> entries(std::begin(static_colors), std::begin(static_colors) + 10);
        for (Word b = 0; b < 6; ++b) for (Word g = 0; g < 6; ++g) for (Word r = 0; r < 6; ++r)
            entries.push_back(r * 51 | (g * 51) << 8 | (b * 51) << 16);
        for (Word i = 1; i <= 20; ++i) { const Word v = i * 255 / 21; entries.push_back(v | v << 8 | v << 16); }
        entries.insert(entries.end(), std::begin(static_colors) + 10, std::end(static_colors));
        return entries;
    }

    // Palette objects and the palette, document and escape operations of
    // a true-colour display DC. There are no printer DCs.
    bool palette_request(std::string_view name, Call& c, Va& result) {
        auto done = [&](Va value) { result = value; return true; };
        auto failed = [&](Word error, Va value = 0) { result = fail(c, error, value); return true; };
        if (name == "CreatePalette") {
            if (!c.arg(0)) return failed(87);
            const auto version = c.memory.read<std::uint16_t>(c.arg(0));
            const auto count = c.memory.read<std::uint16_t>(c.arg(0) + 2);
            if (version != 0x300 || !count) return failed(87);
            std::vector<Word> entries(count);
            c.memory.read(c.arg(0) + 4, entries.data(), entries.size() * 4);
            const auto id = gdi_handle();
            palettes.emplace(id, std::move(entries));
            return done(id);
        }
        if (name == "CreateHalftonePalette") {
            if (c.arg(0) && !dcs.contains(c.arg(0))) return failed(6);
            const auto id = gdi_handle();
            palettes.emplace(id, halftone());
            return done(id);
        }
        if (name == "GetPaletteEntries" || name == "SetPaletteEntries" || name == "AnimatePalette" ||
            name == "ResizePalette" || name == "GetNearestPaletteIndex") {
            auto it = palettes.find(c.arg(0));
            if (it == palettes.end()) return failed(6, name == "GetNearestPaletteIndex" ? 0xffffffff : 0);
            auto& entries = it->second;
            if (name == "ResizePalette") {
                const Word size = Word(c.arg(1));
                if (!size || size > 1024 || gdi::is_stock(c.arg(0))) return failed(87);
                entries.resize(size);
                return done(1);
            }
            if (name == "GetNearestPaletteIndex") {
                const Word color = Word(c.arg(1)) & 0xffffff;
                Word best = 0;
                std::int64_t distance = INT64_MAX;
                for (Word i = 0; i < entries.size(); ++i) {
                    std::int64_t d = 0;
                    for (unsigned shift : {0, 8, 16}) {
                        const int delta = int((entries[i] >> shift) & 255) - int((color >> shift) & 255);
                        d += delta * delta;
                    }
                    if (d < distance) { distance = d; best = i; }
                }
                return done(best);
            }
            const Word start = Word(c.arg(1)), count = Word(c.arg(2));
            if (name == "GetPaletteEntries" && !c.arg(3)) return done(entries.size());
            if (!c.arg(3) || start >= entries.size()) return done(0);
            const Word n = std::min<Word>(count, Word(entries.size()) - start);
            if (name == "GetPaletteEntries") {
                c.memory.write(c.arg(3), entries.data() + start, n * 4);
                return done(n);
            }
            if (gdi::is_stock(c.arg(0))) return failed(87); // stock palettes are read-only
            std::vector<Word> incoming(n);
            c.memory.read(c.arg(3), incoming.data(), n * 4);
            for (Word i = 0; i < n; ++i) {
                // AnimatePalette replaces only PC_RESERVED entries.
                if (name == "AnimatePalette" && !((entries[start + i] >> 24) & 1)) continue;
                entries[start + i] = incoming[i];
            }
            return done(name == "AnimatePalette" ? 1 : n);
        }
        constexpr std::string_view per_dc[]{
            "SelectPalette", "RealizePalette", "GetSystemPaletteEntries", "GetSystemPaletteUse",
            "SetSystemPaletteUse", "UpdateColors", "StartDocW", "StartDocA", "EndDoc", "StartPage", "EndPage",
            "AbortDoc", "SetAbortProc", "Escape", "ExtEscape"};
        if (std::ranges::find(per_dc, name) == std::end(per_dc)) return false;
        auto it = dcs.find(c.arg(0));
        const bool document = name.starts_with("StartDoc") || name.starts_with("End") || name == "StartPage" ||
                              name == "AbortDoc" || name == "SetAbortProc";
        if (it == dcs.end()) return failed(6, document ? Va(-1) : name == "GetSystemPaletteUse" ? 0 : 0);
        auto& dc = it->second;
        if (name == "SelectPalette") {
            if (!palettes.contains(c.arg(1))) return failed(6);
            return done(std::exchange(dc.palette, c.arg(1)));
        }
        // No system palette entries change on a true-colour device.
        if (name == "RealizePalette") return done(0);
        if (name == "UpdateColors") return done(1);
        if (name == "GetSystemPaletteUse") return done(1); // SYSPAL_STATIC
        if (name == "SetSystemPaletteUse") return failed(87, 0); // SYSPAL_ERROR: no palette device
        if (name == "GetSystemPaletteEntries") {
            std::vector<Word> system(256);
            std::copy_n(std::begin(static_colors), 10, system.begin());
            std::copy_n(std::begin(static_colors) + 10, 10, system.end() - 10);
            if (!c.arg(3)) return done(system.size());
            const Word start = Word(c.arg(1)), count = Word(c.arg(2));
            if (start >= system.size()) return done(0);
            const Word n = std::min<Word>(count, Word(system.size()) - start);
            c.memory.write(c.arg(3), system.data() + start, n * 4);
            return done(n);
        }
        if (name == "Escape" || name == "ExtEscape") {
            // QUERYESCSUPPORT reports every escape as unsupported; other
            // escapes are not implemented by the display driver.
            return done(0);
        }
        // Documents and pages exist only on printer DCs.
        return failed(6, Va(-1)); // SP_ERROR
    }

    // ChooseColor: the field holds "#RRGGBB" or "R,G,B". CHOOSECOLOR is 72
    // bytes: owner at 8, rgbResult at 24, custom colours at 32, flags at 40.
    Va choose_color(Call& c) {
        Constructing building(constructing);
        const Va record = c.arg(0);
        if (!record) { dialog_error = 0xffff; return 0; }
        if (c.memory.read<Word>(record) != 72) { dialog_error = 1; return 0; } // CDERR_STRUCTSIZE
        const Va owner = c.memory.read<Va>(record + 8);
        const Word flags = c.memory.read<Word>(record + 40);
        Word color = flags & 1 ? c.memory.read<Word>(record + 24) & 0xffffff : 0; // CC_RGBINIT
        auto hex = [](Word value) {
            constexpr char16_t digits[] = u"0123456789ABCDEF";
            std::u16string out = u"#";
            for (int shift : {0, 8, 16}) {
                const Word byte = (value >> shift) & 255;
                out += digits[byte >> 4];
                out += digits[byte & 15];
            }
            return out;
        };
        auto parse = [](std::u16string_view text) -> std::optional<Word> {
            while (!text.empty() && text.front() == u' ') text.remove_prefix(1);
            while (!text.empty() && text.back() == u' ') text.remove_suffix(1);
            if (text.size() == 7 && text[0] == u'#') {
                Word rgb = 0;
                for (std::size_t i = 1; i < 7; ++i) {
                    const char16_t ch = text[i];
                    const int digit = ch >= u'0' && ch <= u'9' ? ch - u'0' : ch >= u'a' && ch <= u'f' ? ch - u'a' + 10 :
                                      ch >= u'A' && ch <= u'F' ? ch - u'A' + 10 : -1;
                    if (digit < 0) return std::nullopt;
                    rgb = rgb << 4 | Word(digit);
                }
                return (rgb >> 16) | (rgb & 0xff00) | ((rgb & 255) << 16); // RRGGBB to COLORREF
            }
            Word parts[3]{};
            int index = 0, digits = 0;
            for (char16_t ch : text) {
                if (ch >= u'0' && ch <= u'9') {
                    parts[index] = parts[index] * 10 + Word(ch - u'0');
                    if (++digits > 3 || parts[index] > 255) return std::nullopt;
                } else if ((ch == u',' || ch == u' ') && digits) {
                    if (++index > 2) return std::nullopt;
                    digits = 0;
                } else if (ch != u' ') return std::nullopt;
            }
            if (index != 2 || !digits) return std::nullopt;
            return parts[0] | parts[1] << 8 | parts[2] << 16;
        };
        auto field = hex(color);
        for (;;) {
            dialogs::Task task;
            task.parent = owner;
            task.title = u"Color";
            task.buttons = {{1, u"OK"}, {2, u"Cancel"}};
            const auto selected = scripted_choice(c, std::move(task), &field);
            if (!selected) { dialog_error = 0xffff; return 0; } // CDERR_DIALOGFAILURE
            if (selected == 2) { dialog_error = 0; return 0; }
            if (auto value = parse(field)) {
                c.memory.write<Word>(record + 24, *value);
                dialog_error = 0;
                return 1;
            }
            // An unreadable colour keeps the dialog open.
        }
    }

    // ChooseFont: the field holds "Face, points[, bold][ italic]". The
    // face must be an installed family. CHOOSEFONT is 104 bytes.
    Va choose_font(Call& c, bool ansi) {
        Constructing building(constructing);
        const Va record = c.arg(0);
        if (!record) { dialog_error = 0xffff; return 0; }
        if (c.memory.read<Word>(record) != 104) { dialog_error = 1; return 0; }
        const Va owner = c.memory.read<Va>(record + 8), logical = c.memory.read<Va>(record + 24);
        const Word flags = c.memory.read<Word>(record + 36);
        if (!logical) { dialog_error = 2; return 0; } // CDERR_INITIALIZATION
        gdi::Font font{};
        if (flags & 0x40) { // CF_INITTOLOGFONTSTRUCT
            if (ansi) {
                auto narrow = c.memory.read<gdi::AnsiFont>(logical);
                font.attr = narrow.attr;
                gdi::set_family<char16_t>(font, utf16(gdi::family(narrow)));
            } else {
                font = c.memory.read<gdi::Font>(logical);
                font.family[31] = 0;
            }
        } else gdi::set_family<char16_t>(font, u"Segoe UI");
        auto points = font.attr.height ? (std::abs(font.attr.height) * 72 + 48) / 96 : 9;
        std::u16string field(gdi::family(font));
        field += u", " + utf16(std::to_string(points));
        if (font.attr.weight >= 600) field += u", bold";
        if (font.attr.italic) field += font.attr.weight >= 600 ? u" italic" : u", italic";
        const int low = flags & 0x2000 ? c.memory.read<int>(record + 92) : 1;   // CF_LIMITSIZE
        const int high = flags & 0x2000 ? c.memory.read<int>(record + 96) : 1638;
        for (;;) {
            dialogs::Task task;
            task.parent = owner;
            task.title = u"Font";
            task.buttons = {{1, u"OK"}, {2, u"Cancel"}};
            const auto selected = scripted_choice(c, std::move(task), &field);
            if (!selected) { dialog_error = 0xffff; return 0; }
            if (selected == 2) { dialog_error = 0; return 0; }
            std::vector<std::u16string> parts;
            std::u16string part;
            for (char16_t ch : field + u",") {
                if (ch != u',') { part += ch; continue; }
                while (!part.empty() && part.front() == u' ') part.erase(part.begin());
                while (!part.empty() && part.back() == u' ') part.pop_back();
                parts.push_back(std::move(part));
                part.clear();
            }
            if (parts.size() < 2 || parts[0].empty() || parts[0].size() > 31) continue;
            int size = 0;
            bool valid = !parts[1].empty() && parts[1].size() < 5;
            for (char16_t ch : parts[1]) {
                if (ch < u'0' || ch > u'9') valid = false;
                else size = size * 10 + (ch - u'0');
            }
            bool bold = false, italic = false;
            for (std::size_t i = 2; i < parts.size(); ++i) {
                auto word = fold_case(parts[i]);
                for (std::size_t start = 0; start <= word.size();) {
                    auto end = word.find(u' ', start);
                    if (end == word.npos) end = word.size();
                    auto token = word.substr(start, end - start);
                    if (token == u"bold") bold = true;
                    else if (token == u"italic") italic = true;
                    else if (!token.empty()) valid = false;
                    start = end + 1;
                }
            }
            bool installed = false;
            installed = !offscreen::fonts::faces(parts[0]).empty() || !offscreen::fonts::substitute(parts[0]).empty();
            if (!valid || !installed || size < low || size > high) continue; // the dialog stays open
            font.attr.height = -((size * 96 + 36) / 72);
            font.attr.width = 0;
            font.attr.weight = bold ? 700 : 400;
            font.attr.italic = italic;
            font.attr.charset = 1;
            gdi::set_family<char16_t>(font, parts[0]);
            if (ansi) c.memory.write(logical, gdi::ansi(font));
            else c.memory.write(logical, font);
            c.memory.write<int>(record + 32, size * 10);
            // nFontType: SCREEN_FONTTYPE with BOLD/ITALIC/REGULAR_FONTTYPE.
            const std::uint16_t type = 0x2000 | (bold ? 0x100 : 0x400) | (italic ? 0x200 : 0);
            c.memory.write<std::uint16_t>(record + 88, type);
            if ((flags & 0x80) && c.memory.read<Va>(record + 80)) { // CF_USESTYLE
                const std::u16string style = bold && italic ? u"Bold Italic" : bold ? u"Bold" : italic ? u"Italic" : u"Regular";
                const Va out = c.memory.read<Va>(record + 80);
                if (ansi) { auto bytes = acp::encode(style); c.memory.write(out, bytes.c_str(), bytes.size() + 1); }
                else c.memory.write(out, style.c_str(), (style.size() + 1) * 2);
            }
            dialog_error = 0;
            return 1;
        }
    }

    // FindText and ReplaceText create a modeless dialog. Each command
    // copies the controls into FINDREPLACE (80 bytes) and sends the
    // registered "commdlg_FindReplace" message to the owner.
    Va find_dialog(Call& c, bool replace, bool ansi) {
        const Va record = c.arg(0);
        if (!record) { dialog_error = 0xffff; return 0; }
        if (c.memory.read<Word>(record) != 80) { dialog_error = 1; return 0; }
        const Va owner = c.memory.read<Va>(record + 8);
        const Word flags = c.memory.read<Word>(record + 24);
        const Va find_text = c.memory.read<Va>(record + 32), replace_text = c.memory.read<Va>(record + 40);
        const auto find_length = c.memory.read<std::uint16_t>(record + 48), replace_length = c.memory.read<std::uint16_t>(record + 50);
        auto owner_window = window(owner);
        if (!owner_window) { dialog_error = 0xffff; return fail(c, 1400); }
        if (!find_text || !find_length || (replace && (!replace_text || !replace_length))) {
            dialog_error = 0x4001; // FRERR_BUFFERLENGTHZERO
            return 0;
        }
        auto read = [&](Va address, unsigned length) {
            if (ansi) {
                std::string bytes;
                for (unsigned i = 0; i < length; ++i) {
                    const char ch = c.memory.read<char>(address + i);
                    if (!ch) break;
                    bytes += ch;
                }
                return acp::decode(bytes);
            }
            std::u16string text;
            for (unsigned i = 0; i < length; ++i) {
                const char16_t ch = c.memory.read<char16_t>(address + 2 * i);
                if (!ch) break;
                text += ch;
            }
            return text;
        };
        auto make = [&](Va klass, Va parent, Va id, Word style, int x, int y, int w, int h, const std::u16string& text) {
            const auto bytes = (text.size() + 1) * 2;
            Scratch title(c.memory, bytes);
            c.memory.write(title.address, text.c_str(), bytes);
            if (klass == 0x8002) {
                const auto edge = desktop::frame(style, 0, false);
                w += edge.left + edge.right;
                h += edge.top + edge.bottom;
            }
            return window(create_window(c, CreateInfo{0, 0, id, parent, h, w, y, x, style, 0, title.address, klass, 0}));
        };
        auto win = make(0x8002, owner, 0, 0x80c80000, 120, 120, 360, replace ? 160 : 130, replace ? u"Replace" : u"Find");
        if (!win) { dialog_error = 0xffff; return 0; }
        win->find = Window::Find{record, owner, replace, ansi};
        const Word child = child_style | visible;
        make(0x82, win->hwnd, 0xffff, child, 8, 10, 80, 16, u"Fi&nd what:");
        make(0x81, win->hwnd, 0x480, child | 0x10080 | 0x800000, 90, 8, 160, 20, read(find_text, find_length));
        int y = 34;
        if (replace) {
            make(0x82, win->hwnd, 0xffff, child, 8, y + 2, 80, 16, u"Re&place with:");
            make(0x81, win->hwnd, 0x481, child | 0x10080 | 0x800000, 90, y, 160, 20, read(replace_text, replace_length));
            y += 26;
        }
        auto option = [&](Word id, Word hide, Word disable, Word state, Word style, const std::u16string& label) {
            if (flags & hide) return;
            auto box = make(0x80, win->hwnd, id, child | style | (flags & disable ? disabled : 0), 8, y, 200, 18, label);
            if (box) box->button.check = (flags & state) ? 1 : 0;
            y += 22;
        };
        option(0x410, 0x10000, 0x1000, 2, 3, u"Match &whole word only"); // chx1: FR_WHOLEWORD
        option(0x411, 0x8000, 0x800, 4, 3, u"Match &case");              // chx2: FR_MATCHCASE
        if (!replace) {
            option(0x420, 0x4000, 0x400, 0x80000000u, 9, u"&Up");         // rad1
            if (auto up = control(win, 0x420)) up->button.check = !(flags & 1);
            option(0x421, 0x4000, 0x400, 1, 9, u"&Down");                // rad2: FR_DOWN
        }
        int by = 8;
        auto button = [&](Word id, Word style, const std::u16string& label) {
            make(0x80, win->hwnd, id, child | style, 262, by, 88, 24, label);
            by += 28;
        };
        button(1, 1, u"&Find Next");
        if (replace) {
            button(0x400, 0, u"&Replace");
            button(0x401, 0, u"Replace &All");
        }
        button(2, 0, u"Cancel");
        if (!win->destroying) show(c, win, true);
        if (auto edit = control(win, 0x480); edit && !edit->destroying) set_focus(c, edit->hwnd);
        dialog_error = 0;
        return win->hwnd;
    }

    Va find_command(Call& c, const Hwnd& win, Word id) {
        if (id != 1 && id != 2 && id != 0x400 && id != 0x401) return 0;
        const auto state = *win->find;
        auto owner = window(state.owner);
        Word flags = c.memory.read<Word>(state.record + 24) & ~0x7fu;
        auto checked = [&](Word control_id) {
            auto item = control(win, control_id);
            return item && item->button.check == 1;
        };
        if (checked(0x410)) flags |= 2;                         // FR_WHOLEWORD
        if (checked(0x411)) flags |= 4;                         // FR_MATCHCASE
        if (state.replace || !control(win, 0x420) || checked(0x421)) flags |= 1; // FR_DOWN
        auto store = [&](Word control_id, Va address, unsigned capacity) {
            auto item = control(win, control_id);
            if (!item || !item->edit || !address || !capacity) return;
            const auto& text = item->edit->state.text;
            if (state.ansi) {
                auto bytes = acp::encode(text);
                bytes.resize(std::min<std::size_t>(bytes.size(), capacity - 1));
                c.memory.write(address, bytes.c_str(), bytes.size() + 1);
            } else {
                const auto n = std::min<std::size_t>(text.size(), capacity - 1);
                std::u16string copy = text.substr(0, n);
                c.memory.write(address, copy.c_str(), (n + 1) * 2);
            }
        };
        store(0x480, c.memory.read<Va>(state.record + 32), c.memory.read<std::uint16_t>(state.record + 48));
        if (state.replace)
            store(0x481, c.memory.read<Va>(state.record + 40), c.memory.read<std::uint16_t>(state.record + 50));
        flags |= id == 1 ? 8u : id == 0x400 ? 0x10u : id == 0x401 ? 0x20u : 0x40u; // FINDNEXT/REPLACE/REPLACEALL/DIALOGTERM
        c.memory.write<Word>(state.record + 24, flags);
        auto key = folded(std::u16string(u"commdlg_FindReplace"));
        Word message;
        if (auto it = registered.find(key); it != registered.end()) message = it->second;
        else {
            message = Word(registered.size() + 0xc000);
            registered.emplace(key, message);
        }
        if (id == 2) {
            win->find.reset();
            if (!win->destroying) remove(c, win);
        }
        if (owner && !owner->destroying) send(c, owner, message, 0, state.record, state.ansi);
        return 1;
    }

    Va print_dialog(std::string_view name, Call& c) {
        // There are no printers, so no device can be chosen or defaulted.
        const bool extended = name.starts_with("PrintDlgEx");
        const Word size = c.arg(0) ? c.memory.read<Word>(c.arg(0)) : 0;
        const Word expected = extended ? 136 : name.starts_with("PrintDlg") ? 120 : 128;
        if (!c.arg(0)) {
            dialog_error = 0xffff; // CDERR_DIALOGFAILURE
            return extended ? 0x80070057 : 0; // E_INVALIDARG
        }
        if (size != expected) {
            dialog_error = 1; // CDERR_STRUCTSIZE
            return extended ? 0x80070057 : 0;
        }
        if (extended) {
            const Va owner = c.memory.read<Va>(c.arg(0) + 8);
            if (!window(owner)) { dialog_error = 0; return 0x80070006; } // E_HANDLE
        }
        dialog_error = 0x1008; // PDERR_NODEFAULTPRN
        return extended ? 0x80004005 : 0; // E_FAIL
    }

    // Region objects of a program count from the right edge of a device
    // with LAYOUT_RTL, and from the corner of the window in a window DC.
    // Clip regions are kept in the coordinates of the surface.
    Region flipped(Va dc, Region shape) {
        const auto& mapping = dcs.at(dc).drawing.mapping;
        if (!mapping.mirrored()) return shape;
        target(dc); // the mapping knows the device width
        for (auto& r : shape) r = {mapping.width - r.right, r.top, mapping.width - r.left, r.bottom};
        return regions::combine(shape, {}, 2);
    }
    Region on_surface(Va dc, Region shape) {
        shape = flipped(dc, std::move(shape));
        const auto origin = dcs.at(dc).drawing.mapping.origin;
        for (auto& r : shape) r = shifted(r, origin.x, origin.y);
        return shape;
    }
    Region off_surface(Va dc, Region shape) {
        const auto origin = dcs.at(dc).drawing.mapping.origin;
        for (auto& r : shape) r = shifted(r, -origin.x, -origin.y);
        return flipped(dc, std::move(shape));
    }

    // A region in logical coordinates, on the device.
    static std::optional<Region> region_on_device(const Region& shape, const gdi::Mapping& mapping) {
        Region out;
        if (mapping.upright()) {
            for (auto r : shape) {
                if (!mapping.rectangle(r)) return std::nullopt;
                if (r.left > r.right) std::swap(r.left, r.right);
                if (r.top > r.bottom) std::swap(r.top, r.bottom);
                if (!r.empty()) out.push_back(r);
            }
            return mapping.plain() ? out : regions::combine(out, {}, 2);
        }
        std::vector<std::pair<double, double>> points;
        std::vector<int> counts;
        const auto m = mapping.matrix();
        for (auto r : shape) {
            points.insert(points.end(), {m(r.left, r.top), m(r.right, r.top), m(r.right, r.bottom), m(r.left, r.bottom)});
            counts.push_back(4);
        }
        return counts.empty() ? out : regions::polygon(points, counts, true);
    }

    Va region_operation(std::string_view name, Call& c) {
        auto rect = [&](unsigned i) {
            return Rect{int(c.arg(i)), int(c.arg(i+1)), int(c.arg(i+2)), int(c.arg(i+3))};
        };
        auto box = [&](const Region& shape, const gdi::Mapping* mapping = nullptr) {
            if (!c.arg(1)) return 0u;
            auto r = bounds(shape);
            if (mapping && !shape.empty()) {
                if (!mapping->rectangle(r, true)) return 0u;
                if (mapping->mirrored() && r.left > r.right) std::swap(r.left, r.right);
            }
            c.memory.write(c.arg(1), r);
            return regions::kind(shape);
        };
        auto touches = [&](const Region& shape, const gdi::Mapping* mapping = nullptr) {
            if (!c.arg(1)) return false;
            auto test = c.memory.read<Rect>(c.arg(1));
            if (mapping && !mapping->rectangle(test)) return false;
            if (test.left > test.right) std::swap(test.left, test.right);
            if (test.top > test.bottom) std::swap(test.top, test.bottom);
            return std::ranges::any_of(shape, [&](Rect r) { return !intersection(r, test).empty(); });
        };
        if (name.starts_with("CreateRectRgn")) {
            auto r = name == "CreateRectRgn" ? rect(0) : c.memory.read<Rect>(c.arg(0));
            if (!regions::valid(r)) return fail(c, 87);
            if (r.left > r.right) std::swap(r.left, r.right);
            if (r.top > r.bottom) std::swap(r.top, r.bottom);
            auto id = gdi_handle();
            shapes.emplace(id, regions::rectangle(r));
            return id;
        }
        if (name == "CreateEllipticRgn" || name == "CreateEllipticRgnIndirect" || name == "CreateRoundRectRgn") {
            if (name == "CreateEllipticRgnIndirect" && !c.arg(0)) return fail(c, 87);
            auto r = name == "CreateEllipticRgnIndirect" ? c.memory.read<Rect>(c.arg(0)) : rect(0);
            if (!regions::valid(r)) return fail(c, 87);
            if (r.left > r.right) std::swap(r.left, r.right);
            if (r.top > r.bottom) std::swap(r.top, r.bottom);
            auto shape = name == "CreateRoundRectRgn" ? regions::round_rect(r, int(c.arg(4)), int(c.arg(5)))
                                                      : regions::ellipse(r);
            auto id = gdi_handle();
            shapes.emplace(id, std::move(shape));
            return id;
        }
        if (name == "CreatePolygonRgn" || name == "CreatePolyPolygonRgn") {
            const bool many = name == "CreatePolyPolygonRgn";
            const Word mode = Word(c.arg(many ? 3 : 2));
            if (!c.arg(0) || (mode != 1 && mode != 2)) return fail(c, 87); // ALTERNATE, WINDING
            std::vector<int> counts;
            if (many) {
                const Word polygons = Word(c.arg(2));
                if (!c.arg(1) || !polygons || polygons > 65536) return fail(c, 87);
                counts.resize(polygons);
                c.memory.read(c.arg(1), counts.data(), counts.size() * sizeof(int));
            } else counts.push_back(int(c.arg(1)));
            std::int64_t total = 0;
            for (int n : counts) {
                if (n < 2) return fail(c, 87);
                total += n;
            }
            if (total > (1 << 20)) return fail(c, 87);
            std::vector<Point> raw(static_cast<std::size_t>(total));
            c.memory.read(c.arg(0), raw.data(), raw.size() * sizeof(Point));
            std::vector<std::pair<double, double>> points;
            points.reserve(raw.size());
            // A vertex beyond the coordinates of a region leaves it empty.
            bool within = true;
            for (auto p : raw) {
                within &= gdi::Mapping::valid(p);
                points.emplace_back(p.x, p.y);
            }
            auto id = gdi_handle();
            shapes.emplace(id, within ? regions::polygon(points, counts, mode == 2) : Region{});
            return id;
        }
        if (name == "SetRectRgn") {
            auto dest = shapes.find(c.arg(0));
            if (dest == shapes.end()) return fail(c, 6);
            auto r = rect(1);
            if (!regions::valid(r)) return fail(c, 87);
            if (r.left > r.right) std::swap(r.left, r.right);
            if (r.top > r.bottom) std::swap(r.top, r.bottom);
            dest->second = regions::rectangle(r);
            return 1;
        }
        if (name == "EqualRgn") {
            auto a = shapes.find(c.arg(0)), b = shapes.find(c.arg(1));
            if (a == shapes.end() || b == shapes.end()) return fail(c, 6);
            return regions::combine(a->second, b->second, 3).empty();
        }
        // RGNDATA: a 32-byte RGNDATAHEADER (dwSize, iType RDH_RECTANGLES,
        // nCount, nRgnSize, rcBound) followed by the rectangles.
        struct RegionHeader { Word size, type, count, bytes; Rect bound; };
        static_assert(sizeof(RegionHeader) == 32);
        if (name == "GetRegionData") {
            auto it = shapes.find(c.arg(0));
            if (it == shapes.end()) return fail(c, 6);
            const auto& shape = it->second;
            const Word needed = Word(sizeof(RegionHeader) + shape.size() * sizeof(Rect));
            if (!c.arg(2)) return needed;
            if (Word(c.arg(1)) < needed) return fail(c, 234); // ERROR_MORE_DATA
            c.memory.write(c.arg(2), RegionHeader{32, 1, Word(shape.size()), Word(shape.size() * sizeof(Rect)), bounds(shape)});
            if (!shape.empty()) c.memory.write(c.arg(2) + sizeof(RegionHeader), shape.data(), shape.size() * sizeof(Rect));
            return needed;
        }
        if (name == "ExtCreateRegion") {
            if (!c.arg(2)) return fail(c, 87);
            const auto header = c.memory.read<RegionHeader>(c.arg(2));
            if (Word(c.arg(1)) < sizeof(RegionHeader)) return fail(c, 87);
            if (header.size != sizeof(RegionHeader) || header.count > (1u << 20) ||
                Word(c.arg(1)) < sizeof(RegionHeader) + std::uint64_t(header.count) * sizeof(Rect)) return 0; // no error
            Region input(header.count);
            if (header.count) c.memory.read(c.arg(2) + sizeof(RegionHeader), input.data(), input.size() * sizeof(Rect));
            std::erase_if(input, [](Rect r) { return r.empty(); });
            for (auto r : input) if (!regions::valid(r)) return fail(c, 87);
            struct Transform { float m11, m12, m21, m22, dx, dy; };
            const auto m = c.arg(0) ? c.memory.read<Transform>(c.arg(0)) : Transform{1, 0, 0, 1, 0, 0};
            for (float v : {m.m11, m.m12, m.m21, m.m22, m.dx, m.dy}) if (!std::isfinite(v)) return fail(c, 87);
            Region shape;
            if (m.m12 == 0 && m.m21 == 0) {
                // Scaling and translation keep rectangles rectangular.
                Region mapped;
                for (auto r : input) {
                    double l = r.left * double(m.m11) + m.dx, rr = r.right * double(m.m11) + m.dx;
                    double t = r.top * double(m.m22) + m.dy, b = r.bottom * double(m.m22) + m.dy;
                    if (l > rr) std::swap(l, rr);
                    if (t > b) std::swap(t, b);
                    const Rect q{int(std::lround(l)), int(std::lround(t)), int(std::lround(rr)), int(std::lround(b))};
                    if (!regions::valid(q)) return fail(c, 87);
                    if (!q.empty()) mapped.push_back(q);
                }
                if (regions::banded(mapped) && mapped.size() <= regions::max_rects)
                    shape = regions::combine(mapped, {}, 2); // joins equal bands
                else for (auto r : mapped) shape = regions::combine(shape, regions::rectangle(r), 2);
            } else {
                std::vector<std::pair<double, double>> points;
                std::vector<int> counts;
                for (auto r : input) {
                    for (auto [x, y] : {std::pair{r.left, r.top}, {r.right, r.top}, {r.right, r.bottom}, {r.left, r.bottom}})
                        points.emplace_back(x * double(m.m11) + y * double(m.m21) + m.dx, x * double(m.m12) + y * double(m.m22) + m.dy);
                    counts.push_back(4);
                }
                if (!counts.empty()) shape = regions::polygon(points, counts, true);
            }
            auto id = gdi_handle();
            shapes.emplace(id, std::move(shape));
            return id;
        }
        if (name == "CombineRgn" || name == "OffsetRgn" || name == "GetRgnBox" ||
            name == "RectInRegion" || name == "PtInRegion") {
            auto dest = shapes.find(c.arg(0));
            if (dest == shapes.end()) return fail(c, 6);
            auto& shape = dest->second;
            if (name == "GetRgnBox") return box(shape);
            if (name == "PtInRegion")
                return std::ranges::any_of(shape, [&](Rect r) { return r.contains(int(c.arg(1)), int(c.arg(2))); });
            if (name == "RectInRegion") return touches(shape);
            if (name == "OffsetRgn") {
                auto moved = shape;
                for (auto& r : moved) {
                    r = shifted(r, int(c.arg(1)), int(c.arg(2)));
                    if (!regions::valid(r)) return fail(c, 87);
                }
                shape = std::move(moved);
            } else {
                auto mode = Word(c.arg(3));
                if (!mode || mode > 5) return fail(c, 87);
                auto a = shapes.find(c.arg(1)), b = mode == 5 ? a : shapes.find(c.arg(2));
                if (a == shapes.end() || b == shapes.end()) return fail(c, 6);
                shape = regions::combine(a->second, b->second, mode);
            }
            return regions::kind(shape);
        }
        auto it = dcs.find(c.arg(0));
        if (it == dcs.end())
            return fail(c, 6, name == "GetClipRgn" || name == "PtVisible" || name == "GetRandomRgn" ? Va(-1) : 0);
        auto& dc = it->second;
        const auto& mapping = dc.drawing.mapping;
        if (mapping.mirrored()) target(it->first); // the mapping knows the device width
        if (name == "FillRgn" || name == "PaintRgn" || name == "FrameRgn" || name == "InvertRgn") {
            auto source = shapes.find(c.arg(1));
            if (source == shapes.end()) return fail(c, 6);
            auto on_device = region_on_device(source->second, mapping);
            if (!on_device) return fail(c, 87);
            auto area = std::move(*on_device);
            if (name == "FrameRgn") {
                // The frame is the region minus the region shrunk by the
                // brush width and height on every side.
                if (int(c.arg(3)) < 0 || int(c.arg(4)) < 0) return fail(c, 87);
                const int w = int(std::lround(int(c.arg(3)) * mapping.scale_x())), h = int(std::lround(int(c.arg(4)) * mapping.scale_y()));
                auto inner = area;
                for (auto [dx, dy] : {std::pair{w, 0}, {-w, 0}, {0, h}, {0, -h}}) {
                    Region moved;
                    for (auto r : area) moved.push_back(shifted(r, dx, dy));
                    inner = regions::combine(inner, moved, 1);
                }
                area = regions::combine(area, inner, 4);
            }
            if (name == "InvertRgn") {
                auto& target = surface(dc);
                attempted(dc, bounds(area));
                for (auto r : area)
                    for (auto clip : dc.clip) {
                        const auto part = intersection(intersection(r, clip), target.area());
                        if (part.empty()) continue;
                        if (dc.bitmap) bitmaps.prepare(dc.bitmap, part);
                        std::vector<Color> row(part.right - part.left);
                        for (int y = part.top; y < part.bottom; ++y) {
                            const Rect line{part.left, y, part.right, y + 1};
                            target.read(line, row);
                            for (auto& v : row) v ^= 0xffffff;
                            target.write(line, row);
                        }
                        bitmaps.publish(dc.bitmap, part);
                    }
                return 1;
            }
            const Va brush = name == "PaintRgn" ? dc.brush : c.arg(2);
            for (auto r : area) if (!fill(it->first, r, brush)) return fail(c, 6);
            if (area.empty() && !fill(it->first, Rect{}, brush)) return fail(c, 6);
            return 1;
        }
        if (name == "GetClipBox") return box(dc.clip, &mapping);
        if (name == "RectVisible") return touches(dc.clip, &mapping);
        if (name == "PtVisible") {
            Point p{int(c.arg(1)), int(c.arg(2))};
            return mapping.device(p) && dc.contains(p.x, p.y);
        }
        if (name == "GetRandomRgn") {
            // 1: the clip region, 2: the meta region, 3: both, in device
            // coordinates. 4, SYSRGN: for a window DC in screen
            // coordinates; a memory DC keeps its own coordinates.
            const auto kind = Word(c.arg(2));
            auto shape = shapes.find(c.arg(1));
            if (kind >= 1 && kind <= 3) {
                const auto& one = kind == 2 ? dc.meta : dc.application ? dc.application : kind == 3 ? dc.meta : dc.application;
                if (!one) return 0;
                if (shape == shapes.end()) return Va(-1);
                shape->second = kind == 3 && dc.meta && dc.application ? regions::combine(*dc.application, *dc.meta, 1) : *one;
                for (auto& r : shape->second) r = shifted(r, -mapping.origin.x, -mapping.origin.y);
                return 1;
            }
            if (shape == shapes.end() || kind != 4) return fail(c, 87, Va(-1));
            auto result = dc.system;
            if (dc.window && !dc.initial_bitmap && windows.contains(dc.window->hwnd)) {
                const auto origin = screen_rect(dc.window);
                for (auto& r : result) r = shifted(r, origin.left, origin.top);
            }
            shape->second = std::move(result);
            return shape->second.empty() ? 0 : 1;
        }
        if (name == "SetMetaRgn") {
            // The clip region joins the meta region and is removed.
            if (dc.application) dc.meta = dc.meta ? regions::combine(*dc.meta, *dc.application, 1) : *dc.application;
            return dc.select({});
        }
        if (name == "GetMetaRgn") {
            auto shape = shapes.find(c.arg(1));
            if (shape == shapes.end() || !dc.meta) return 0;
            shape->second = off_surface(it->first, *dc.meta);
            return 1;
        }
        if (name == "OffsetClipRgn") {
            if (!dc.application) return regions::kind(dc.clip);
            auto moved = *dc.application;
            // A distance in logical units, without the origins.
            const auto m = mapping.matrix();
            const double x = int(c.arg(1)), y = int(c.arg(2));
            const int dx = int(std::lround(m.m11 * x + m.m21 * y)), dy = int(std::lround(m.m12 * x + m.m22 * y));
            for (auto& r : moved) {
                r = shifted(r, dx, dy);
                if (!regions::valid(r)) return fail(c, 87);
            }
            return dc.select(std::move(moved));
        }
        if (name == "GetClipRgn") {
            if (!dc.application) return 0;
            auto shape = shapes.find(c.arg(1));
            if (shape == shapes.end()) return fail(c, 6, Va(-1));
            shape->second = off_surface(it->first, *dc.application);
            return 1;
        }
        if (name == "SelectClipRgn" || name == "ExtSelectClipRgn") {
            auto mode = name == "ExtSelectClipRgn" ? Word(c.arg(2)) : 5;
            if (!mode || mode > 5) return fail(c, 87);
            if (!c.arg(1) && mode == 5) return dc.select({});
            auto source = shapes.find(c.arg(1));
            if (source == shapes.end()) return fail(c, 6);
            auto shape = on_surface(it->first, source->second);
            if (mode == 5) return dc.select(std::move(shape));
            return dc.select(regions::combine(dc.application ? *dc.application : dc.system, shape, mode));
        }
        auto on_device = region_on_device({rect(1)}, mapping);
        if (!on_device) return fail(c, 87);
        auto part = std::move(*on_device);
        if (!dc.application && name == "IntersectClipRect") return dc.select(std::move(part));
        return dc.select(regions::combine(dc.application ? *dc.application : dc.system, part,
                                          name == "IntersectClipRect" ? 1 : 4));
    }

    bool locked(Hwnd win) {
        while (win) {
            if (win->frozen || (update_lock && win->hwnd == update_lock)) return true;
            win = window(win->parent);
        }
        return false;
    }

    void refresh_lock(Dc& dc) {
        bool suppress = !dc.bypass && locked(dc.window);
        if (suppress == dc.suppressed) return;
        dc.suppressed = suppress;
        dc.select(dc.application);
    }

    Va lock_updates(Call& c, Va id) {
        if (id) {
            if (update_lock) return 0;
            if (!window(id)) return fail(c, 1400);
        } else if (!update_lock) return 0;
        update_lock = id;
        for (auto& [key, dc] : dcs) refresh_lock(dc);
        if (!id) {
            for (const auto& [key, win] : windows) {
                if (win->deferred_paint.empty()) continue;
                win->invalidate(std::exchange(win->deferred_paint, Rect{}), true);
            }
        }
        return 1;
    }

    // A locked window still grants a DC, but its visible region is empty.
    // Save the bounds of attempted output for repaint after unlock. Merely
    // acquiring a DC or reading a pixel creates no invalidation.
    void attempted(const Dc& dc, Rect rect) {
        if (!dc.suppressed) return;
        auto& pending = dc.window->deferred_paint;
        auto area = intersection(dc.window->area, rect);
        if (area.empty()) return;
        pending = pending.empty() ? area : bounds({pending, area});
    }

    Va change_filter(Call& c, const Hwnd& win) {
        const auto id = Word(c.arg(1)), action = Word(c.arg(2));
        if (action > 2 || id > 0xffff || (c.arg(3) && c.memory.read<Word>(c.arg(3)) != 8))
            return fail(c, 87);
        // Guest-only, per-window state. Same-process messages are never
        // blocked by UIPI, and no host filter or privileges are changed.
        Word status{};
        if (action == 1) {
            if (!win->allowed_messages.insert(id).second) status = 1;
        } else if (!win->allowed_messages.erase(id) && action == 2) status = 2;
        if (c.arg(3)) c.memory.write(c.arg(3) + 4, status);
        return 1;
    }

    Va extended_dc(Call& c, const Hwnd& win) {
        auto flags = Word(c.arg(2));
        if ((flags & 0xc0) == 0xc0) return fail(c, 87);
        // Retain the full constraint for a desktop DC even when starting
        // in a smaller mode. Intersect it again on a later mode switch.
        const bool constrained = win == desktop_dc && (flags & 0xc8);
        auto area = regions::rectangle(constrained ? desktop::screen : canvas(win));
        if (flags & 8) { // DCX_CLIPCHILDREN
            for (const auto& [id, child] : windows) {
                if (child->parent == win->hwnd && (child->style & visible))
                    area = regions::combine(area, regions::rectangle(child->outer), 4);
            }
        }
        if (flags & 0xc0) {
            auto at = shapes.find(c.arg(1));
            if (at == shapes.end()) return fail(c, 6);
            auto clip = at->second; // in screen coordinates
            const auto origin = constrained ? Rect{} : screen_rect(win);
            for (auto& r : clip)
                r = {r.left - origin.left, r.top - origin.top, r.right - origin.left, r.bottom - origin.top};
            area = regions::combine(area, clip, flags & 0x80 ? 1 : 4);
        }
        const auto id = gdi_handle();
        auto visible_area = constrained ? regions::combine(area, regions::rectangle(win->area), 1) : std::move(area);
        auto& dc = dcs.emplace(id, Dc{win, std::move(visible_area), false}).first->second;
        if (constrained) dc.desktop_constraint = std::move(area);
        dc.bypass = flags & 0x400; // DCX_LOCKWINDOWUPDATE
        refresh_lock(dc);
        if (flags & 0xc0) shapes.erase(c.arg(1)); // GetDCEx takes ownership.
        return id;
    }

    void erase_now(Call& c, const Hwnd& win) {
        if (locked(win) || win->dirty.empty() || !std::exchange(win->erase, false)) return;
        auto id = gdi_handle();
        dcs.emplace(id, Dc{win, win->dirty, false});
        if (!send(c, win, erase_background, id)) win->erase = true;
        dcs.erase(id);
    }

    void update(Call& c, const Hwnd& win, bool immediate) {
        if (locked(win)) return;
        if (std::exchange(win->frame_dirty, false)) send(c, win, 0x85, 1); // WM_NCPAINT
        if (win->destroying) return;
        if (immediate) {
            if (std::exchange(win->internal_paint, false) || !win->dirty.empty()) send(c, win, paint);
        } else erase_now(c, win);
    }

    void redraw(Call& c, const Hwnd& win, const Region& requested, Word flags, unsigned depth = 0) {
        if (depth >= 256) throw regions::Limit{};
        auto area = regions::combine(requested, regions::rectangle(win->area), 1);
        if ((flags & 1) && !area.empty()) {
            win->dirty = regions::combine(win->dirty, area, 2);
            win->erase |= flags & 4;
            win->frame_dirty |= flags & 0x400;
        }
        if (flags & 8) {
            win->dirty = regions::combine(win->dirty, area, 4);
            if (win->dirty.empty()) win->erase = false;
        }
        if (flags & 2) win->internal_paint = true;
        if (flags & 0x10) win->internal_paint = false;
        if (flags & 0x20) win->erase = false;
        if (flags & 0x800) win->frame_dirty = false;
        if (flags & 0x300) update(c, win, flags & 0x100);
        if (win->destroying || (flags & 0x40) || (!(flags & 0x80) && (win->style & 0x02000000))) return;
        std::vector<Hwnd> children;
        for (const auto& [id, child] : windows)
            if (child->parent == win->hwnd && (child->style & visible)) children.push_back(child);
        for (const auto& child : children) {
            if (child->destroying || child->parent != win->hwnd) continue;
            auto portion = regions::combine(area, regions::rectangle(child->screen), 1);
            if (portion.empty()) continue;
            for (auto& r : portion)
                r = shifted(r, int(0u - Word(child->screen.left)), int(0u - Word(child->screen.top)));
            redraw(c, child, portion, flags, depth + 1);
        }
    }

    Va damage(std::string_view name, Call& c, const Hwnd& win) {
        if (name == "GetUpdateRgn" || name == "GetUpdateRect") {
            if (Word(c.arg(2))) erase_now(c, win);
            if (win->destroying) return fail(c, 1400);
            if (name == "GetUpdateRect") {
                if (c.arg(1)) c.memory.write(c.arg(1), bounds(win->dirty));
                return !win->dirty.empty();
            }
            auto at = shapes.find(c.arg(1));
            if (at == shapes.end()) return fail(c, 6);
            at->second = win->dirty;
            return regions::kind(at->second);
        }
        auto full = name == "RedrawWindow";
        auto shape = c.arg(full ? 2 : 1);
        auto flags = full ? Word(c.arg(3)) : name == "ValidateRgn" ? 8u : c.arg(2) ? 5u : 1u;
        if ((flags & ~0xfffu) || ((flags & 9) == 9)) return fail(c, 87);
        Region area;
        if (shape) {
            auto at = shapes.find(shape);
            if (at == shapes.end()) return fail(c, 6);
            area = at->second;
        } else area = regions::rectangle(full && c.arg(1) ? c.memory.read<Rect>(c.arg(1)) : win->area);
        redraw(c, win, area, flags);
        return 1;
    }

    // The visible part of a window, or what is left of it to paint.
    static void limit(Dc& dc, Region area) {
        dc.system = std::move(area);
        if (dc.window->shape) dc.system = regions::combine(dc.system, *dc.window->shape, 1);
        dc.select(dc.application);
    }

    // A window DC has its origin at the corner of the window.
    void from_corner(const Hwnd& win, Va id) {
        if (auto it = dcs.find(id); it != dcs.end())
            it->second.drawing.mapping.origin = {win->outer.left - win->screen.left, win->outer.top - win->screen.top};
    }

    // `client` tells GetDC and BeginPaint, which a window of a CS_OWNDC
    // class answers with its one device context, from GetWindowDC.
    Va acquire(Call& c, const Hwnd& win, bool painting, bool client = false) {
        const bool own = client && win->registration && win->registration->data.style & 0x20;
        if (own && win->own_dc && !painting) return win->own_dc;
        const auto id = own && win->own_dc ? win->own_dc : gdi_handle();
        auto area = regions::rectangle(canvas(win));
        if (painting) area = regions::combine(win->dirty, area, 1);
        const auto [at, made] = dcs.try_emplace(id, win, area, painting);
        auto& dc = at->second;
        if (!made) {
            dc.painting = true;
            limit(dc, std::move(area));
        }
        if (own) win->own_dc = id;
        refresh_lock(dc);
        if (painting) {
            Paint ps{id, 0, bounds(win->dirty)};
            win->dirty.clear();
            if (std::exchange(win->erase, false)) ps.erase = !send(c, win, erase_background, id);
            if (!dcs.contains(id)) return 0;
            c.memory.write(c.arg(1), ps);
        }
        return id;
    }

    Va release(Call& c, const Hwnd& win, bool painting) {
        const auto id = painting ? c.memory.read<Va>(c.arg(1)) : c.arg(1);
        auto it = dcs.find(id);
        const bool own = id == win->own_dc;
        if (it == dcs.end() || it->second.window != win || (it->second.painting != painting && !(own && !painting))) return 0;
        win->surface->present();
        if (painting) ++stats.paints;
        if (!own) dcs.erase(it);
        else if (painting) {
            it->second.painting = false;
            limit(it->second, regions::rectangle(canvas(win)));
        }
        return 1;
    }

    bool fill(Va id, Rect area, Va brush) {
        auto it = dcs.find(id);
        if (it == dcs.end()) return false;
        Color value{};
        if (brush == gdi::stock + 5) return true;
        if (brush == gdi::stock + 18) value = it->second.drawing.brush_color;
        else if (brush && brush <= desktop::color_count) value = desktop::color(unsigned(brush - 1));
        else if (brush >= desktop::brush_base && brush < desktop::brush_base + desktop::color_count)
            value = desktop::color(unsigned(brush - desktop::brush_base));
        else if (auto color = brushes.find(brush); color != brushes.end()) value = color->second;
        else return false;
        value = resolve(it->second, value);
        attempted(it->second, area);
        if (auto p = patterns.find(brush); p != patterns.end()) {
            auto paint = target(id);
            paint.pattern = &p->second.tile;
            paint.brush = value;
            for (auto r : it->second.clip) {
                auto part = intersection(r, area);
                if (part.empty()) continue;
                if (it->second.bitmap) bitmaps.prepare(it->second.bitmap, part);
                tile(surface(it->second), part, paint);
                bitmaps.publish(it->second.bitmap, part);
            }
            return true;
        }
        for (auto r : it->second.clip) {
            auto part = intersection(r, area);
            surface(it->second).fill(part, value);
            bitmaps.publish(it->second.bitmap, part);
        }
        return true;
    }

    // DrawEdge with the classic 3-D palette: each of the outer and inner
    // borders is a one-pixel frame whose top/left and bottom/right halves
    // take a light or dark system color. Diagonal edges are not drawn.
    bool edge(Va dc, Rect& r, Word kind, Word flags) {
        constexpr Word light = 22, highlight = 20, shadow = 16, dark = 21, face = 15;
        auto border = [&](Word top_left, Word bottom_right) {
            if (r.empty()) return;
            const Va a = desktop::brush_base + top_left, b = desktop::brush_base + bottom_right;
            if (flags & 2) fill(dc, {r.left, r.top, r.right, r.top + 1}, a);
            if (flags & 1) fill(dc, {r.left, r.top, r.left + 1, r.bottom}, a);
            if (flags & 8) fill(dc, {r.left, r.bottom - 1, r.right, r.bottom}, b);
            if (flags & 4) fill(dc, {r.right - 1, r.top, r.right, r.bottom}, b);
            if (flags & 2) ++r.top;
            if (flags & 1) ++r.left;
            if (flags & 8) --r.bottom;
            if (flags & 4) --r.right;
        };
        const bool mono = flags & 0x8000, flat = flags & 0x4000;
        if (kind & 3) {
            if (mono) border(6, 6);
            else if (flat) border(shadow, shadow);
            else if (kind & 1) border(flags & 0x1000 ? highlight : light, dark);
            else border(flags & 0x1000 ? dark : shadow, highlight);
        }
        if (kind & 12) {
            if (mono) border(5, 5);
            else if (flat) border(face, face);
            else if (kind & 4) border(flags & 0x1000 ? light : highlight, shadow);
            else border(flags & 0x1000 ? shadow : dark, light);
        }
        if ((flags & 0x800) && !r.empty()) fill(dc, r, desktop::brush_base + (mono || flat ? 5 : face));
        return true;
    }

    Va frame_control(Call& c, Va dc, Rect r) {
        const Word type = Word(c.arg(2)), state = Word(c.arg(3));
        constexpr Word checked = 0x400, pushed = 0x200, inactive = 0x100, flat_state = 0x4000, mono = 0x8000;
        const Word look = (state & flat_state ? 0x4000 : 0) | (state & mono ? 0x8000 : 0);
        if (type < 1 || type > 4) return fail(c, 87);
        if (type == 4 && (state & 0x1f) <= 0x0f && (state & 0x1f) != 0x10 && !(state & 0x10)) {
            // DFCS_BUTTONCHECK, RADIO, 3STATE: a square well, then the mark.
            const int size = std::min(r.right - r.left, r.bottom - r.top);
            Rect box{r.left, r.top + (r.bottom - r.top - size) / 2, r.left + size,
                     r.top + (r.bottom - r.top - size) / 2 + size};
            edge(dc, box, 10, 0x80f | look);
            if (state & checked) {
                const Va ink = desktop::brush_base + (state & inactive ? 16 : 8);
                const int inset = std::max(1, (box.right - box.left) / 4);
                Rect mark{box.left + inset, box.top + inset, box.right - inset, box.bottom - inset};
                if (!mark.empty()) fill(dc, mark, ink);
            }
            return 1;
        }
        // Push buttons, caption, menu and scroll glyph backgrounds share a
        // raised (or pushed) face. Glyph artwork is not drawn.
        Rect face = r;
        edge(dc, face, state & (pushed | checked) ? 10 : 5, 0x80f | look);
        return 1;
    }

    // Device-context attributes that have no drawing side effect.
    static bool dc_attribute(std::string_view name) {
        constexpr std::string_view entries[]{
            "GetTextColor", "GetBkColor", "GetBkMode", "GetStretchBltMode", "GetCurrentObject",
            "GetDCOrgEx", "GetNearestColor"};
        return gdi::Mapping::supports(name) || std::ranges::find(entries, name) != std::end(entries);
    }

    Va dc_attributes(std::string_view name, Call& c) {
        auto found = dcs.find(c.arg(0));
        if (found == dcs.end()) {
            if (name == "GetCurrentObject" && !c.arg(0)) return 0; // no error
            return fail(c, 6, name == "GetTextColor" || name == "GetBkColor" || name == "SetLayout" ||
                              name == "GetLayout" || name == "GetNearestColor" ? invalid_color : 0);
        }
        auto& dc = found->second;
        if (gdi::Mapping::supports(name)) {
            const auto bounds = screen_bounds();
            auto caps = [&](int index) { return int(desktop::device_caps(index, bounds)); };
            if (dc.drawing.mapping.mirrored()) target(found->first);
            return dc.drawing.mapping.change(name, c, {caps(4), caps(6), caps(8), caps(10)});
        }
        if (name == "GetTextColor") return dc.ink;
        if (name == "GetBkColor") return dc.background;
        if (name == "GetNearestColor") return bitmaps.representable(dc.bitmap, resolve(dc, Color(c.arg(1))));
        if (name == "GetDCOrgEx") {
            // The device origin in screen coordinates, matching GetRandomRgn.
            if (!c.arg(1)) return fail(c, 87);
            gdi::Point origin{};
            if (dc.window && !dc.initial_bitmap && windows.contains(dc.window->hwnd)) {
                const auto r = screen_rect(dc.window);
                origin = {r.left + dc.drawing.mapping.origin.x, r.top + dc.drawing.mapping.origin.y};
            }
            c.memory.write(c.arg(1), origin);
            return 1;
        }
        if (name == "GetBkMode") return dc.drawing.mode;
        if (name == "GetStretchBltMode") return dc.stretch;
        if (name == "GetCurrentObject") {
            switch (Word(c.arg(1))) {
            case 1: case 11: return dc.pen; // OBJ_PEN, OBJ_EXTPEN
            case 2: return dc.brush;
            case 5: return dc.palette; // OBJ_PAL
            case 6: return dc.font;
            case 7: return dc.bitmap ? dc.bitmap : dc.initial_bitmap;
            default: return fail(c, 87);
            }
        }
        return fail(c, 87);
    }

    Va draw(std::string_view name, Call& c) {
        auto it = dcs.find(c.arg(0));
        if (it == dcs.end()) {
            if (name.starts_with("DrawText")) return 0;
            const bool color = name == "GetPixel" || name == "SetPixel" ||
                               name == "SetTextColor" || name == "SetBkColor";
            return fail(c, 6, color ? invalid_color : 0);
        }
        auto& dc = it->second;
        auto& surface = this->surface(dc);
        if (name == "DrawFocusRect") {
            // An XOR dotted frame one pixel wide: drawing it twice restores
            // the original pixels.
            if (!c.arg(1)) return fail(c, 87);
            auto r = c.memory.read<Rect>(c.arg(1));
            if (!dc.drawing.mapping.rectangle(r)) return fail(c, 87);
            if (r.empty()) return 1;
            attempted(dc, r);
            auto dot = [&](int x, int y) {
                if (((x + y) & 1) || !std::ranges::any_of(dc.clip, [&](Rect c) { return c.contains(x, y); })) return;
                const Rect pixel{x, y, x + 1, y + 1};
                if (!intersection(pixel, surface.area()).empty()) {
                    if (dc.bitmap) bitmaps.prepare(dc.bitmap, pixel);
                    surface.fill(pixel, surface.pixel(x, y) ^ 0xffffff);
                    bitmaps.publish(dc.bitmap, pixel);
                }
            };
            for (int x = r.left; x < r.right; ++x) { dot(x, r.top); if (r.bottom - 1 > r.top) dot(x, r.bottom - 1); }
            for (int y = r.top + 1; y < r.bottom - 1; ++y) { dot(r.left, y); if (r.right - 1 > r.left) dot(r.right - 1, y); }
            return 1;
        }
        if (name == "FillRect" || name == "FrameRect") {
            if (!c.arg(1)) return fail(c,87);
            auto r = c.memory.read<Rect>(c.arg(1));
            if (!dc.drawing.mapping.rectangle(r)) return fail(c,87);
            const auto brush = c.arg(2);
            if (!dc.drawing.mapping.upright() && name == "FillRect" && brushes.contains(brush)) {
                const auto box = c.memory.read<Rect>(c.arg(1));
                const auto before = std::exchange(dc.brush, brush);
                const auto drawn = nested("PatBlt", c, {it->first, Va(Word(box.left)), Va(Word(box.top)),
                    Va(Word(box.right - box.left)), Va(Word(box.bottom - box.top)), 0xf00021});
                dc.brush = before;
                return drawn;
            }
            if (r.left > r.right) std::swap(r.left, r.right);
            if (r.top > r.bottom) std::swap(r.top, r.bottom);
            if (name == "FillRect") return fill(it->first,r,brush);
            if (r.empty()) return 0;
            // Partition before clipping. Clipping the input first would
            // paint an artificial frame along the edge of the clip.
            auto paint = [&](Rect strip) { return fill(it->first,strip,brush); };
            if (std::int64_t(r.right)-r.left <= 2 || std::int64_t(r.bottom)-r.top <= 2)
                return paint(r);
            return paint({r.left,r.top,r.right,r.top+1}) &&
                   paint({r.left,r.bottom-1,r.right,r.bottom}) &&
                   paint({r.left,r.top+1,r.left+1,r.bottom-1}) &&
                   paint({r.right-1,r.top+1,r.right,r.bottom-1});
        }
        if (name == "GetPixel" || name == "SetPixel") {
            Point point{int(c.arg(1)), int(c.arg(2))};
            if (!dc.drawing.mapping.device(point)) return invalid_color;
            const auto [x, y] = point;
            if (name == "SetPixel" && dc.suppressed && dc.window->area.contains(x, y))
                attempted(dc, {x, y, x + 1, y + 1});
            if (!dc.contains(x, y)) return invalid_color;
            const Rect pixel{x, y, x + 1, y + 1};
            if (name == "SetPixel") {
                surface.fill(pixel, resolve(dc, Color(c.arg(3))));
                bitmaps.publish(dc.bitmap, pixel);
            } else bitmaps.prepare(dc.bitmap, pixel);
            return surface.pixel(x, y);
        }
        if (name == "SetTextColor") return std::exchange(dc.ink, Color(c.arg(1)));
        if (name == "SetBkColor") return std::exchange(dc.background, Color(c.arg(1)));
        if (name == "SetBkMode") {
            auto mode = int(c.arg(1));
            return mode == 1 || mode == 2 ? std::exchange(dc.drawing.mode, mode) : 0;
        }
        if (dc.suppressed && !(name.starts_with("DrawText") && (c.arg(4) & 0x400)))
            attempted(dc, dc.window->area);
        auto text = text_target(dc);
        text.dst = target(it->first, true);
        const bool wide = name.ends_with('W');
        if (name.starts_with("DrawText")) return gdi::draw_text(c, text, wide, name.starts_with("DrawTextEx"));
        return gdi::text_out(c, text, wide, name.starts_with("Ext"));
    }

    Va default_proc(Call& c, const Hwnd& win, Word id, Va first, Va second, bool ansi=false) {
        switch (id) {
        case nc_create: return 1;
        case close: remove(c, win); return 0;
        case 0xb: // WM_SETREDRAW: a window that must not redraw counts as hidden
            win->style = Word(first) ? win->style | visible : win->style & ~visible;
            return 0;
        case 0x11: case 0x13: return 1; // WM_QUERYENDSESSION, WM_QUERYOPEN
        case 0x1f: // WM_CANCELMODE
            if (captured(win)) set_capture(c, 0);
            return 0;
        case 0x21: { // WM_MOUSEACTIVATE: a child asks its parent first
            if (is_child(win->style))
                if (const auto parent = window(win->parent))
                    if (const auto answer = send(c, parent, id, first, second)) return answer;
            return (second & 0xffff) == 2 && (second >> 16 & 0xffff) == 0x201 ? 3 : 1; // MA_NOACTIVATE on a caption
        }
        case 0x20: { // WM_SETCURSOR
            if (is_child(win->style))
                if (const auto parent = window(win->parent))
                    if (const auto answer = Word(send(c, parent, id, first, second))) return answer;
            const Word where = second & 0xffff;
            const auto shape = where == 1 ? class_table.cursor(win->registration) :
                               nested("LoadCursorW", c, {0, 32512});
            if (where == 1 ? shape != 0 : first == win->hwnd) nested("SetCursor", c, {shape});
            return 0;
        }
        case 0x53: case 0x319: // WM_HELP, WM_APPCOMMAND go up to the parent
            if (const auto parent = window(win->above())) return send(c, parent, id, first, second);
            return id == 0x53;
        case 0x20a: case 0x20e: // WM_MOUSEWHEEL, WM_MOUSEHWHEEL
            if (const auto parent = window(win->parent)) return send(c, parent, id, first, second);
            return 0;
        case 0x55: // WM_NOTIFYFORMAT(NF_QUERY)
            return second == 3 ? win->ansi ? 1 : 2 : 0;
        case 0x7b: // WM_CONTEXTMENU
            if (is_child(win->style))
                if (const auto parent = window(win->parent)) send(c, parent, id, first, second);
            return 0;
        case 0x205: { // WM_RBUTTONUP
            const auto origin = screen_rect(win);
            const Point at{std::int16_t(second & 0xffff) + origin.left, std::int16_t(second >> 16 & 0xffff) + origin.top};
            send(c, win, 0x7b, win->hwnd, packed(at));
            return 0;
        }
        case 0xa5: // WM_NCRBUTTONUP on the caption opens the system menu; elsewhere it asks for a menu
            if (first != 2 && first != 3) send(c, win, 0x7b, win->hwnd, second);
            return 0;
        case 0x20c: { // WM_XBUTTONUP becomes the browser commands
            const Word button = first >> 16 & 0xffff;
            if (button == 1 || button == 2) send(c, win, 0x319, win->hwnd, button << 16 | 0x8000);
            return 0;
        }
        case 0x101: // WM_KEYUP: Shift+F10 and the menu key
            if (first == 0x5d) send(c, win, 0x7b, win->hwnd, Va(-1));
            return 0;
        case 0x104: // WM_SYSKEYDOWN
            if (first == 0x73 && (second & 0x20000000)) { // Alt+F4 closes the top-level window
                const auto top = window(root(win));
                if (top && !(top->registration && class_table.style(top->registration) & 0x200)) // CS_NOCLOSE
                    post(c, top->hwnd, 0x112, 0xf060, 0);
            } else if (first == 0x79 && (keyboard.keys[0x10] & 128)) send(c, win, 0x7b, win->hwnd, Va(-1));
            return 0;
        case 0x317: { // WM_PRINT(dc, PRF_*)
            if ((second & 1) && !shown(win)) return 0;
            if (second & 8) send(c, win, erase_background, first);
            if ((second & 4) && !win->destroying) send(c, win, 0x318, first, second);
            if (!(second & 0x10) || win->destroying) return 0;
            for (const auto& child : children_of(win->hwnd)) {
                if (!window(child->hwnd) || !(child->style & visible)) continue;
                Scratch before(c.memory);
                nested("OffsetWindowOrgEx", c, {first, Va(Word(-child->screen.left)), Va(Word(-child->screen.top)), before.address});
                send(c, child, 0x317, first, second);
                nested("SetWindowOrgEx", c, {first, c.memory.read<Word>(before.address), c.memory.read<Word>(before.address + 4), 0});
            }
            return 0;
        }
        case nc_calc_size: {
            // The first rectangle is the new window; make it the client area.
            if (!second) return 0;
            auto r = c.memory.read<Rect>(second);
            const auto edge = nonclient(win, &r);
            if (win->style & minimized) r = {r.left, r.top, r.left, r.top};
            else r = {r.left + edge.left, r.top + edge.top, r.right - edge.right, r.bottom - edge.bottom};
            r.right = std::max(r.left, r.right);
            r.bottom = std::max(r.top, r.bottom);
            c.memory.write(second, r);
            return 0;
        }
        case position_changing: {
            auto p = c.memory.read<WindowPos>(second);
            if ((p.flags & 1) || !sizable(win->style) || (win->style & minimized)) return 0;
            clamp_size(limits(c, win), p.width, p.height);
            c.memory.write(second, p);
            return 0;
        }
        case 6: // WM_ACTIVATE: an active window that is not minimized takes the focus
            if ((first & 0xffff) && !(first >> 16 & 0xffff)) set_focus(c, win->hwnd);
            return 0;
        case 0x86: return 1; // WM_NCACTIVATE
        case 0x84: { // WM_NCHITTEST
            const Point at{std::int16_t(second & 0xffff), std::int16_t((second >> 16) & 0xffff)};
            return hit_code(win, at);
        }
        case 0xa2: { // WM_NCLBUTTONUP on a caption button
            const Word action = first == 20 ? 0xf060 : first == 8 ? 0xf020 :
                                first == 9 ? (win->style & maximized ? 0xf120 : 0xf030) : 0;
            if (action) send(c, win, 0x112, action, second);
            return 0;
        }
        case 0x112: { // WM_SYSCOMMAND
            if (win->style & disabled) return 0;
            switch (Word(first) & 0xfff0) {
            case 0xf060: send(c, win, close); break;       // SC_CLOSE
            case 0xf020: display(c, win, 6); break;        // SC_MINIMIZE
            case 0xf030: display(c, win, 3); break;        // SC_MAXIMIZE
            case 0xf120: display(c, win, 9); break;        // SC_RESTORE
            default: break;
            }
            return 0;
        }
        case paint: {
            auto background=class_table.background(win->registration);
            if (win->erase && brushes.contains(background)) {
                auto p = patterns.find(background);
                gdi::Target paint{};
                paint.brush = brushes.at(background);
                paint.background = 0xffffff;
                if (p != patterns.end()) paint.pattern = &p->second.tile;
                for (auto r : win->dirty) {
                    if (paint.pattern) tile(*win->surface, r, paint);
                    else win->surface->fill(r, paint.brush);
                }
            }
            win->dirty.clear();
            win->erase = false;
            win->surface->present();
            return 0;
        }
        case position_changed: {
            const auto p = c.memory.read<WindowPos>(second);
            if (!(p.flags & 0x1000)) send_move(c, win);
            if (!(p.flags & 0x800) && !win->destroying) send_size(c, win);
            return 0;
        }
        case 0x2e: case 0x2f: return Va(-1); // WM_VKEYTOITEM, WM_CHARTOITEM
        case 0x19: // WM_CTLCOLOR of 16-bit Windows
        case 0x132: case 0x133: case 0x134: case 0x135: case 0x136: case 0x137: case 0x138: { // WM_CTLCOLOR*
            const Word index = id == 0x133 || id == 0x134 ? 5 : id == 0x137 ? 0 : 15; // COLOR_WINDOW, COLOR_BTNFACE
            if (auto dc = dcs.find(first); dc != dcs.end()) {
                dc->second.ink = desktop::color(8);
                dc->second.background = desktop::color(index);
            }
            return desktop::brush_base + index;
        }
        case erase_background: return fill(first,win->area,class_table.background(win->registration));
        case 0x7f: return first < 3 ? win->icons[first == 2 ? 0 : first] : 0; // WM_GETICON
        case 0x80: { // WM_SETICON
            if (first > 1) return 0;
            const auto old = std::exchange(win->icons[first], second);
            if (!is_child(win->style)) frame_changed(c, win);
            return old;
        }
        case set_text:
            win->title = !second ? std::u16string{} : ansi ? acp::decode(c.narrow(second)) : c.wide(second);
            return 1;
        case text_length: return ansi ? acp::encode(win->title).size() : win->title.size();
        case get_text:
            if (ansi) return narrow_text(c,second,int(first),win->title);
            return copy_text(c, second, int(first), win->title);
        default: return 0;
        }
    }

    Va window_data(std::string_view name, Call& c, const Hwnd& win) {
        const auto index = int(c.arg(1));
        bool write = name.starts_with("Set");
        auto bytes = name.ends_with("PtrW") || name.ends_with("PtrA") ? sizeof(Va) : sizeof(Word);
        Va old{}, value = write ? c.arg(2) : 0;
        if (bytes == sizeof(Word)) value = Word(value);
        // Pointers and handles need the LongPtr functions.
        if (bytes == sizeof(Word) && (index == -4 || index == -6 || index == -8)) return fail(c, 1413);
        auto field = [&](auto& target) {
            old = target;
            if (write) target = value;
        };
        switch (index) {
        case -21: field(win->user); break;
        case -20: case -16: {
            auto& target = index == -16 ? win->style : win->extended;
            old = target;
            if (!write) break;
            // WM_STYLECHANGING may correct the new styles.
            Scratch page(c.memory);
            const std::array<Word, 2> change{target, Word(value)};
            c.memory.write(page.address, change);
            send(c, win, 0x7c, Va(std::int64_t(index)), page.address);
            if (win->destroying) return Word(old);
            target = c.memory.read<Word>(page.address + 4);
            if (index == -16) {
                if ((win->style & (child_style | 0x80000000u)) != child_style) win->style |= 0x04000000; // WS_CLIPSIBLINGS
            }
            win->extended = window_edge(win->extended, win->style);
            if (!(win->extended & 0x80000)) { // the attributes go with WS_EX_LAYERED
                if (auto* t = win->theme_state.get()) {
                    t->layered = false;
                    t->color_key = t->layer_flags = 0;
                    t->alpha = 0;
                }
            }
            c.memory.write(page.address, change[0]);
            c.memory.write(page.address + 4, target);
            send(c, win, 0x7d, Va(std::int64_t(index)), page.address);
            break;
        }
        case -12: field(win->menu); break;
        case -8:
            old = win->above();
            if (!write) break;
            if (win->parent) return reparent(c, win, value);
            if (value == desktop::window) value = 0;
            if (const auto next = window(value)) {
                for (auto w = next; w; w = window(w->owner))
                    if (w == win) return fail(c, 87);
            } else if (value) return fail(c, 1400);
            win->owner = value;
            break;
        case -6: field(win->instance); break;
        case -4:
            if (write && !value) return fail(c, 87);
            old = class_table.procedures.shown(win->proc, win->ansi, name.ends_with('A'));
            if (write) {
                const auto target = class_table.procedures.resolve(value, name.ends_with('A'));
                const auto* system = class_table.procedures.find(target.proc);
                win->proc = target.proc;
                win->ansi = system ? system->ansi : target.ansi;
            }
            break;
        default:
            if (index < 0 || std::size_t(index) + bytes > win->extra.size()) return fail(c, 1413);
            std::memcpy(&old, win->extra.data() + index, bytes);
            if (win->dialog && index == 8 && bytes == sizeof(Va)) { // DWLP_DLGPROC
                old = class_table.procedures.shown(old, win->dialog_ansi, name.ends_with('A'));
                if (write) {
                    const auto target = class_table.procedures.resolve(value, name.ends_with('A'));
                    value = target.proc;
                    win->dialog_ansi = target.ansi;
                }
            }
            if (write) std::memcpy(win->extra.data() + index, &value, bytes);
        }
        return bytes == sizeof(Va) ? old : Word(old);
    }

    // TrackPopupMenu(Ex) runs a modal menu loop without host input. Only an
    // explicit script entry for the menu class "#32768" can choose a command
    // ("command ID") or dismiss the menu ("close"); anything else dismisses
    // it at once, exactly as a click outside the menu would.
    bool menu_active{};
    Va popup_menu(Call& c, bool extended) {
        const auto menu = c.arg(0);
        const auto flags = Word(c.arg(1));
        const auto owner = extended ? c.arg(4) : c.arg(5);
        if (!menus.contains(menu)) return fail(c, 1401);
        auto win = window(owner);
        if (!win || win->destroying) return fail(c, 1400);
        if (extended && c.arg(5) && c.memory.read<Word>(c.arg(5)) != 20) return fail(c, 87);
        if (menu_active && !(flags & 1)) return fail(c, 1446); // ERROR_POPUP_ALREADY_ACTIVE
        const bool notify = !(flags & 0x80), return_command = flags & 0x100;
        struct Active {
            bool& flag, old;
            explicit Active(bool& f) : flag(f), old(f) { flag = true; }
            ~Active() { flag = old; }
        } active_menu(menu_active);
        if (notify) {
            send(c, win, 0x211, 1);            // WM_ENTERMENULOOP (TrackPopupMenu)
            if (!win->destroying) send(c, win, 0x116, menu);       // WM_INITMENU
            if (!win->destroying) send(c, win, 0x117, menu, 0);    // WM_INITMENUPOPUP
        }
        std::optional<Menus::Selection> chosen;
        Word id{};
        if (logs_dialogs())
            for (const auto& [number, text] : menus.commands(menu))
                std::fprintf(stderr, "script: popup menu command %u \"%s\"\n", number, utf8(text).c_str());
        if (!commands.empty() && !staged) {
            const auto& head = commands.front();
            if (head.target == GuiCommand::Target::Class && head.class_name == u"#32768") {
                if (head.message == close) commands.pop_front();
                else if (head.message == command) {
                    chosen = menus.select(menu, Word(head.wparam));
                    if (chosen && chosen->enabled) {
                        id = Word(head.wparam);
                        commands.pop_front();
                    } else chosen.reset();
                }
            }
        }
        if (notify && !win->destroying) {
            if (chosen) send(c, win, 0x11f, id | 0x80000000u, chosen->menu); // WM_MENUSELECT, MF_MOUSESELECT
            if (!win->destroying) send(c, win, 0x11f, 0xffff0000u, 0);        // menu closed
            if (!win->destroying) send(c, win, 0x125, menu);                  // WM_UNINITMENUPOPUP
            if (!win->destroying) send(c, win, 0x212, 1);                     // WM_EXITMENULOOP
        }
        if (return_command) return chosen ? id : 0;
        if (chosen && !win->destroying) {
            if (menus.style(chosen->menu) & 0x08000000u) // MNS_NOTIFYBYPOS: WM_MENUCOMMAND
                post(c, win->hwnd, 0x126, chosen->position, chosen->menu);
            else post(c, win->hwnd, command, id, 0);
        }
        return 1;
    }

    Va invoke(std::string_view name, Call& c) {
        if (name == "GetDesktopWindow") return desktop::window;
        if (name == "IsWindowUnicode" && c.arg(0) == desktop::window) return 1;
        if (name=="GetWindowThreadProcessId") {
            // A worker can query the immutable identifiers during teardown.
            // Copy only scalars while holding the same lock as insertion and
            // erasure. Never prolong a host surface's lifetime on the worker.
            auto hwnd=c.arg(0);
            Word pid{},tid{};
            {
                std::lock_guard lock(queue_mutex);
                if (auto it=windows.find(hwnd);it!=windows.end()) {
                    pid=it->second->process_id;
                    tid=it->second->thread_id;
                }
            }
            if (!tid) return fail(c,1400);
            if (auto output=c.arg(1)) c.memory.write(output,pid);
            return tid;
        }
        if (name=="PostMessageW" || name=="PostMessageA")
            return post(c,c.arg(0),Word(c.arg(1)),c.arg(2),c.arg(3),name.ends_with('A'));
        if (auto spooled = spooler::dispatch(name, c)) return *spooled;
        if (auto mapped = characters::dispatch(name, c)) return *mapped;
        if (auto station = stations::dispatch(name, c)) return *station;
        if (auto exchanged = dde::dispatch(name, c)) return *exchanged;
        // Every thread that uses USER or GDI has its own message queue.
        if (c.has_thread()) self(c);
        if (name=="PostThreadMessageW" || name=="PostThreadMessageA") {
            // Thread messages have no window. The thread must have a queue.
            auto* target = existing_queue(Word(c.arg(0)));
            if (!Word(c.arg(0)) || !target) return fail(c, 1444);
            return post_to(c,*target,0,Word(c.arg(1)),c.arg(2),c.arg(3),name.ends_with('A'));
        }
        if (name == "IsWindowUnicode") {
            const auto win = window(c.arg(0));
            // RichEdit20A and RichEdit 1.0 are ANSI window classes.
            return win ? !win->ansi && !(win->rich && (win->atom == 0x9d || win->atom == 0x9f)) : fail(c, 1400);
        }
        if (window_classes::Registry::supports(name)) {
            window_classes::Ref entry;
            if (name.find("ClassLong")!=name.npos || name.ends_with("ClassWord")) {
                std::lock_guard lock(queue_mutex);
                if (auto win=window(c.arg(0))) entry=win->registration;
            }
            return class_table.dispatch(name,c,common_controls,entry);
        }
        // Any thread may create windows and dialogs. A dialog's error is
        // per thread (dialog_error is thread-local).
        const bool picker_call=name.starts_with("GetOpenFileName") || name.starts_with("GetSaveFileName");
        if (name=="CommDlgExtendedError") return dialog_error;
        if (picker_call) return file_dialog(name,c);
        if (name.starts_with("PrintDlg") || name.starts_with("PageSetupDlg")) return print_dialog(name, c);
        if (name.starts_with("ChooseColor")) return choose_color(c);
        if (name.starts_with("ChooseFont")) return choose_font(c, name.ends_with('A'));
        if (name.starts_with("FindText") || name.starts_with("ReplaceText"))
            return find_dialog(c, name.starts_with("ReplaceText"), name.ends_with('A'));
        if (desktop::Display::supports(name)) return display_request(name, c);
        if (desktop::Awareness::supports(name)) return awareness.dispatch(name, c);
        if (name == "SetCursorPos" || name == "GetCursorPos" || name == "SetPhysicalCursorPos" ||
            name == "GetPhysicalCursorPos" || name == "ClipCursor" || name == "GetClipCursor" ||
            name == "GetCursorInfo") return cursor_request(name, c);
        if (name == "GetMessagePos") return packed(last_position);
        if (name == "GetAsyncKeyState") return keyboard.query(name, c) & 0x8000;
        if (name == "ImmGetContext") {
            if (!window(c.arg(0))) return fail(c,1400);
            return input.acquire(c.arg(0),[&] { return user_handle(); });
        }
        if (name == "ImmAssociateContext" || name == "ImmAssociateContextEx") {
            auto win = window(c.arg(0));
            if (!win) return name.ends_with("Ex") ? 0 : fail(c,1400);
            auto allocate = [&] { return user_handle(); };
            if (!name.ends_with("Ex")) return input.associate(win->hwnd, c.arg(1), allocate);
            const Word flags = Word(c.arg(2));
            std::vector<Va> targets{win->hwnd};
            if (flags & 1) // IACE_CHILDREN
                for (std::size_t i = 0; i < targets.size(); ++i)
                    for (const auto& [id, other] : windows)
                        if (other->parent == targets[i]) targets.push_back(id);
            bool ok = true;
            for (auto id : targets) ok = input.associate_ex(id, c.arg(1), flags, allocate) && ok;
            return ok;
        }
        if (accessibility::supports(name)) {
            const accessibility::Host host{
                [&](const std::function<Va(Va)>& work) {
                    Scratch slot(c.memory, 8);
                    return work(slot.address);
                },
                [&](Va hwnd, Va id) -> std::optional<Va> {
                    auto win = window(hwnd);
                    if (!win) return std::nullopt;
                    return send(c, win, 0x3d, 0, id); // WM_GETOBJECT
                }};
            return accessibility::dispatch(name, c, host).value();
        }
        if (name.starts_with("Imm")) {
            return input.dispatch(name,c,input_of(c).focus,[&](Va hwnd, Word id, Word flags) {
                if (auto win=window(hwnd)) send(c,win,id,0,flags);
            });
        }
        if (name == "SetWindowsHookExW" || name == "SetWindowsHookExA" || name == "CallNextHookEx" ||
            name == "UnhookWindowsHookEx") return hooks(name, c);
        if (raw_input::supports(name)) {
            try { return raw_input::Services<Impl>{*this, raw, c, name}.run(); }
            catch (const MemoryFault&) { return fail(c, 998, raw_input::Services<Impl>::failed); }
        }
        if (user_services::supports(name)) {
            try { return user_services::Services<Impl>{*this, c, name}.run(); }
            catch (const MemoryFault&) { return fail(c, 998); }
        }
        if (desktop::supports(name)) {
            try { return desktop::dispatch(name, c, screen_bounds()).value(); }
            catch (const MemoryFault&) { return fail(c, 998); }
        }
        if (auto result = theme::classic(name, c)) return *result;
        if (name == "TrackPopupMenu" || name == "TrackPopupMenuEx") return popup_menu(c, name.ends_with("Ex"));
        if (name == "EndMenu") return 1; // no menu stays open between calls
        if (name == "GetMenuCheckMarkDimensions") {
            constexpr Word side = 15; // SM_CXMENUCHECK and SM_CYMENUCHECK at 96 DPI
            return side | (side << 16);
        }
        if (auto result = menus.dispatch(name, c)) return *result;
        const bool drag = name.starts_with("ImageList_") && name.find("Drag") != name.npos;
        auto lookup = [this, drag](Va id) {
            if (!drag) return target(id);
            auto win = id && id != desktop::window ? window(id) : desktop();
            gdi::Target result;
            if (win) result.surface = win->surface.get();
            return result;
        };
        if (update_lock && (name.ends_with("Blt") || name.ends_with("AlphaBlend") || name == "StretchDIBits")) {
            auto dc = dcs.find(c.arg(0));
            if (dc != dcs.end() && dc->second.suppressed) {
                int x = int(c.arg(1)), y = int(c.arg(2));
                int end_x = int(Word(x) + Word(c.arg(3))), end_y = int(Word(y) + Word(c.arg(4)));
                Rect area{std::min(x, end_x), std::min(y, end_y), std::max(x, end_x), std::max(y, end_y)};
                if (dc->second.drawing.mapping.rectangle(area)) attempted(dc->second, area);
            }
        }
        if (auto result = bitmaps.dispatch(name, c, lookup)) {
            if (name == "ShowCursor") cursor_shown = int(*result) >= 0;
            return *result;
        }
        if (name.starts_with("CreateRectRgn") || name == "CombineRgn" || name == "OffsetRgn" ||
            name.starts_with("CreateEllipticRgn") || name == "CreateRoundRectRgn" || name == "CreatePolygonRgn" ||
            name == "CreatePolyPolygonRgn" || name == "SetRectRgn" || name == "EqualRgn" || name == "GetRegionData" ||
            name == "ExtCreateRegion" || name == "FillRgn" || name == "PaintRgn" || name == "FrameRgn" || name == "InvertRgn" ||
            name == "GetRgnBox" || name == "PtInRegion" || name == "RectInRegion" ||
            name == "GetClipRgn" || name == "SelectClipRgn" || name == "ExtSelectClipRgn" ||
            name == "GetRandomRgn" || name == "OffsetClipRgn" || name == "SetMetaRgn" || name == "GetMetaRgn" ||
            name == "GetClipBox" || name == "PtVisible" || name == "RectVisible" ||
            name == "IntersectClipRect" || name == "ExcludeClipRect") {
            try { return region_operation(name, c); }
            catch (const MemoryFault&) { return fail(c, 998); }
        }
        if (name == "CreateCompatibleDC") {
            if (c.arg(0) && !dcs.contains(c.arg(0))) return fail(c, 6);
            if (auto rec = recordings.find(c.arg(0)); rec != recordings.end() && !rec->second.enhanced) return 0;
            const auto id = gdi_handle();
            Dc dc{nullptr, Region{{0, 0, 1, 1}}, false};
            dc.initial_bitmap = dc.bitmap = bitmaps.create_default();
            dcs.emplace(id, std::move(dc));
            return id;
        }
        if (name == "CreateDCW" || name == "CreateDCA" || name == "CreateICW" || name == "CreateICA") {
            // Only the display exists; every printer device name is unknown.
            const bool wide = name.ends_with('W');
            auto text = [&](unsigned i) -> std::u16string {
                if (!c.arg(i)) return {};
                auto value = wide ? c.wide(c.arg(i), 260) : acp::decode(c.narrow(c.arg(i), 260));
                for (auto& ch : value) if (ch >= u'a' && ch <= u'z') ch -= 32;
                return value;
            };
            const auto driver = text(0), device = text(1);
            // The display adapter may also be named as the driver, as
            // MONITORINFOEX.szDevice is passed by monitor enumerators.
            const bool display = driver == u"DISPLAY" || (driver.empty() && device == u"\\\\.\\DISPLAY1") ||
                                 driver == u"\\\\.\\DISPLAY1"; // whatever the device
            if (!display) return fail(c, driver.empty() && device.empty() ? 87 : 1801); // ERROR_INVALID_PRINTER_NAME
            const auto id = acquire(c, desktop(), false);
            display_dcs.insert(id);
            return id;
        }
        if (name == "SetICMMode") {
            // The mode is remembered only: colours are always sRGB.
            auto dc = dcs.find(c.arg(0));
            if (dc == dcs.end()) return fail(c, 6);
            const auto mode = int(c.arg(1));
            if (mode < 1 || mode > 4) return fail(c, 87);
            if (mode == 3) return Va(dc->second.colour_management); // ICM_QUERY
            dc->second.colour_management = mode == 4 ? 1 : mode;    // ICM_DONE_OUTSIDEDC
            return 1;
        }
        // No profile is installed that could be reported.
        if (name.starts_with("EnumICMProfiles")) return Va(-1);
        if (name == "GetICMProfileW" || name == "GetICMProfileA") {
            // (dc, size, filename): no color profile is installed for the
            // offscreen display, so there is no file to name.
            if (!dcs.contains(c.arg(0))) return fail(c, 6);
            if (!c.arg(1)) return fail(c, 87);
            return fail(c, 2); // ERROR_FILE_NOT_FOUND
        }
        if (name == "DeleteDC" && display_dcs.erase(c.arg(0))) {
            dcs.erase(c.arg(0));
            return 1;
        }
        if (name == "DeleteDC" && recordings.contains(c.arg(0))) {
            // A metafile DC deleted without closing: the recording is discarded.
            auto rec = recordings.extract(c.arg(0));
            nested("SelectObject", c, {c.arg(0), rec.mapped().old});
            nested("DeleteObject", c, {rec.mapped().bitmap});
        }
        if (name == "DeleteDC") {
            auto it = dcs.find(c.arg(0));
            if (it == dcs.end()) return fail(c, 6);
            if (const auto& win = it->second.window) {
                win->surface->present();
                if (win->own_dc == c.arg(0)) return 1; // stays with its window
            }
            dcs.erase(it);
            bitmaps.collect_retired();
            return 1;
        }
        if (name == "CreateToolbarEx") return create_toolbar(c);
        if (name.starts_with("ImageList_LoadImage")) return load_image_list(c, name.ends_with('A'));
        if (name == "CreateStatusWindowW" || name == "CreateStatusWindowA") {
            auto parent = window(c.arg(2));
            if (!parent || parent->destroying) return fail(c,1400);
            common_controls |= 4;
            int height = std::min(22,parent->area.bottom);
            return create_window(c,CreateInfo{0,parent->instance,Word(c.arg(3)),parent->hwnd,
                height,parent->area.right,parent->area.bottom-height,0,Word(c.arg(0)),0,c.arg(1),0x90,0},
                name.ends_with('W'));
        }
        if (name == "CreateUpDownControl") {
            // CreateWindowEx of UPDOWN_CLASS, then UDM_SETBUDDY, UDM_SETRANGE
            // and UDM_SETPOS with the remaining arguments.
            auto parent = window(c.arg(5));
            if (!parent || parent->destroying) return fail(c,1400);
            common_controls |= 0x10;
            const auto spin = create_window(c,CreateInfo{0,c.arg(7),Word(c.arg(6)),parent->hwnd,
                int(c.arg(4)),int(c.arg(3)),int(c.arg(2)),int(c.arg(1)),Word(c.arg(0)),0,0,0x9b,0},true);
            auto created = window(spin);
            if (!created) return spin;
            send(c,created,0x469,c.arg(8));
            send(c,created,0x465,0,Word(std::uint16_t(c.arg(9)))|(Word(std::uint16_t(c.arg(10)))<<16));
            send(c,created,0x467,0,Word(std::uint16_t(c.arg(11))));
            return spin;
        }
        if (name == "InitCommonControls") { common_controls |= 0xff; return 0; }
        if (name == "InitCommonControlsEx") {
            if (!c.arg(0) || c.memory.read<Word>(c.arg(0)) != 8) return fail(c, 87);
            auto classes = c.memory.read<Word>(c.arg(0) + 4);
            if (classes & 0xffff0000) return fail(c, 87);
            common_controls |= classes;
            return 1;
        }
        if (name == "RegisterWindowMessageW" || name == "RegisterWindowMessageA") {
            if (!c.arg(0)) return fail(c,87);
            auto key = folded(name.ends_with('A') ? acp::decode(c.narrow(c.arg(0),1024)) : c.wide(c.arg(0),256));
            if (key.size()>255) return fail(c,87);
            if (key.empty()) return fail(c, 87);
            if (auto it = registered.find(key); it != registered.end()) return it->second;
            if (registered.size() == 0x4000) return fail(c, 8);
            auto value = Word(registered.size() + 0xc000);
            registered.emplace(std::move(key), value);
            return value;
        }
        if (name.starts_with("FindWindow"))
            return find_window(c,name.starts_with("FindWindowEx"),name.ends_with('A'));
        if (name == "EnumDisplayMonitors") return enumerate_monitors(c);
        if (name == "MapWindowPoints") return map_points(c, c.arg(0), c.arg(1), c.arg(2), Word(c.arg(3)), true);
        if (name == "CreateWindowExW" || name == "CreateWindowExA") return create_window(c,name.ends_with('W'));
        if (name.starts_with("MessageBox")) return message_box(name, c);
        if (name == "TaskDialogIndirect") return task_dialog(c);
        if (name == "TaskDialog") {
            // The arguments as a TASKDIALOGCONFIG.
            Scratch page(c.memory, 160);
            std::array<std::byte, 160> none{};
            c.memory.write(page.address, none);
            c.memory.write(page.address, Word(160));
            c.memory.write(page.address + 4, c.arg(0));
            c.memory.write(page.address + 12, c.arg(1));
            c.memory.write(page.address + 24, Word(c.arg(5)));
            c.memory.write(page.address + 28, c.arg(2));
            c.memory.write(page.address + 36, c.arg(6));
            c.memory.write(page.address + 44, c.arg(3));
            c.memory.write(page.address + 52, c.arg(4));
            return nested("TaskDialogIndirect", c, {page.address, c.arg(7), 0, 0});
        }
        if (name.starts_with("CreateDialog") || name.starts_with("DialogBox")) return dialog_box(name, c);
        if (name == "PropertySheetW" || name == "PropertySheetA") return property_sheet(c, name.ends_with('A'));
        if (name == "GetDialogBaseUnits") {
            dialogs::Units units;
            return Word(units.width) | (Word(units.height) << 16);
        }
        if (name=="GetMessageW" || name=="PeekMessageW" || name=="GetMessageA" || name=="PeekMessageA") {
            // The MSG buffer is probed before anything is retrieved.
            if (!c.arg(0)) return fail(c, 998, name.starts_with("Peek") ? Va(0) : Va(-1)); // ERROR_NOACCESS
            return next(c,name.starts_with("Peek"),name.ends_with('A'));
        }
        if (name=="WaitMessage") {
            Scratch observed(c.memory);
            const auto result = next(c, true, false, true, observed.address, 0, 0, 0, 0);
            return result == Va(-1) ? 0 : 1;
        }
        if (name == "GetMessageTime") return self(c).message_time;
        if (name == "GetKeyboardState" || name == "GetKeyState") return keyboard.query(name, c);
        if (name == "SetKeyboardState") {
            if (!c.arg(0)) return fail(c,87);
            keyboard.keys = c.memory.read<events::Keyboard::State>(c.arg(0));
            return 1;
        }
        if (name.starts_with("GetKeyboardLayout") || name.starts_with("MapVirtualKey") ||
            name.starts_with("ToAscii") || name.starts_with("ToUnicode") || name.starts_with("VkKeyScan") ||
            name.starts_with("GetKeyNameText") || name.starts_with("LoadKeyboardLayout") ||
            name == "ActivateKeyboardLayout") return keyboard.layout(name, c);
        // SetCoalescableTimer(hwnd, id, elapse, proc, tolerance): the
        // tolerance only allows a later expiry, so it is a SetTimer here.
        if (name == "SetTimer" || name == "SetCoalescableTimer") {
            // A window timer belongs to, and fires in, the window's thread,
            // whichever thread sets or kills it.
            auto win = window(c.arg(0));
            if (c.arg(0) && !win) return fail(c, 1400);
            const auto id = timers.set(c.arg(0), c.arg(1), Word(c.arg(2)), c.arg(3), win ? win->thread_id : c.thread_id());
            return id ? id : fail(c, 1158); // ERROR_NO_MORE_USER_HANDLES
        }
        if (name == "KillTimer") {
            auto win = window(c.arg(0));
            return timers.kill(c.arg(0), c.arg(1), win ? win->thread_id : c.thread_id());
        }
        if (name == "DestroyCaret" || name == "ShowCaret" || name == "HideCaret" ||
            name == "SetCaretPos" || name == "GetCaretPos") return caret.message(name, c);
        if (name == "PostQuitMessage") return post(c, 0, quit, Word(c.arg(0)), 0);
        if (name == "TranslateMessage") return translate(c,c.memory.read<Message>(c.arg(0)));
        if (name == "GetQueueStatus" || name == "GetInputState" || name == "ReplyMessage" ||
            name == "InSendMessage" || name == "InSendMessageEx" ||
            name == "AttachThreadInput" || name == "keybd_event" || name == "mouse_event" || name == "SendInput")
            return queue_request(name, c);
        if (name=="DispatchMessageW" || name=="DispatchMessageA") {
            auto m = c.memory.read<Message>(c.arg(0));
            if (m.id == 0x113 && m.l) {
                timer_callback(c, m);
                return 0;
            }
            auto win = window(m.hwnd);
            return win ? deliver(c,win,m.id,m.w,m.l,name.ends_with('A')) : 0;
        }
        if (name == "CallWindowProcW" || name == "CallWindowProcA") {
            ++stats.messages;
            auto win=window(c.arg(1));
            const bool ansi=name.ends_with('A');
            const auto [proc,native_ansi]=class_table.procedures.resolve(c.arg(0),ansi);
            if (const auto* system=class_table.procedures.find(proc)) {
                if (!win) return fail(c,1400);
                // The two versions of a USER control differ in their strings
                // only. Common controls have one that takes either.
                const bool narrow=proc==c.arg(0) && (system->atom<0x90 || system->atom==0x8002) ? system->ansi : ansi;
                return control_message(c,win,system->atom,Word(c.arg(2)),c.arg(3),c.arg(4),narrow);
            }
            auto invoke=[&](Word message,Va w,Va l) {
                return c.callback(proc,std::array<Va,4>{c.arg(1),message,w,l});
            };
            if (ansi!=native_ansi)
                return bridge(c,win,Word(c.arg(2)),c.arg(3),c.arg(4),ansi,invoke);
            return invoke(Word(c.arg(2)),c.arg(3),c.arg(4));
        }
        if (Va result; extension_request(name, c, result)) return result;
        if (name == "EnumFontFamiliesExW") {
            if (!dcs.contains(c.arg(0))) return fail(c, 6);
            if (!c.arg(2)) return fail(c, 87);
            std::optional<std::u16string> family;
            unsigned charset = 1; // DEFAULT_CHARSET
            if (c.arg(1)) {
                const auto query = c.memory.read<gdi::Font>(c.arg(1));
                charset = query.attr.charset;
                if (query.family[0]) family = gdi::family(query);
            }
            Scratch page(c.memory);
            return gdi::enumerate_fonts(c, page.address, family, charset, false, c.arg(2), c.arg(3), false);
        }
        if (Va result; text_request(name, c, result)) return result;
        if (name.starts_with("CreateFont")) {
            const auto id = gdi_handle();
            auto font = gdi::create_font(c, name.starts_with("CreateFontIndirect"), name.ends_with('W'));
            fonts.emplace(id, font);
            return id;
        }
        if (name == "GetStockObject") {
            auto id = gdi::stock + Word(c.arg(0));
            if (Word(c.arg(0)) == 20) return bitmaps.create_default(); // the unnamed one every memory DC starts with
            return fonts.contains(id) || pens.contains(id) || brushes.contains(id) || palettes.contains(id) ? id : 0;
        }
        if (Va result; metafile_request(name, c, result)) return result;
        if (gdi::DrawingState::supports(name) || name == "SetTextAlign" || name == "GetTextAlign" ||
            name == "SetStretchBltMode" || name == "SelectObject" || name == "SaveDC" || name == "RestoreDC") return drawing_state(name, c);
        if (name == "CreateSolidBrush") {
            auto brush = gdi_handle();
            brushes.emplace(brush, Word(c.arg(0)));
            return brush;
        }
        if (name == "CreateHatchBrush" || name == "CreatePatternBrush" || name == "CreateDIBPatternBrushPt" ||
            name == "CreateDIBPatternBrush" || name == "CreateBrushIndirect") {
            // BS_SOLID 0, BS_NULL 1, BS_HATCHED 2, BS_PATTERN 3, BS_DIBPATTERN 5 (a global
            // handle), BS_DIBPATTERNPT 6, BS_PATTERN8X8 7
            struct LogBrush { Word style, color; Va hatch; } lb{};
            if (name == "CreateHatchBrush") lb = {2, Word(c.arg(1)), Word(c.arg(0))};
            else if (name == "CreatePatternBrush") lb = {3, 0, c.arg(0)};
            else if (name == "CreateDIBPatternBrushPt") lb = {6, Word(c.arg(1)), c.arg(0)};
            else if (name == "CreateDIBPatternBrush") lb = {5, Word(c.arg(1)), c.arg(0)};
            else if (!c.arg(0)) return fail(c, 87);
            else lb = c.memory.read<LogBrush>(c.arg(0));
            if (lb.style == 2 && lb.hatch > 5) {
                if (lb.hatch >= 12) return 0; // no error
                lb.style = 0;  // HS_SOLIDCLR and the other device hatches are solid
            }
            if (lb.style == 1) return gdi::stock + 5; // NULL_BRUSH
            if (lb.style == 7) lb.style = 3;
            std::optional<gdi::Pattern> tile;
            if (lb.style == 5) {
                const auto address = lb.hatch ? rich_services.system(c, "GlobalLock", {lb.hatch}) : 0;
                if (address) {
                    tile = brush_tile(c.memory, 6, lb.color & 0xffff, address);
                    rich_services.system(c, "GlobalUnlock", {lb.hatch});
                }
                lb.hatch = address;
            } else if (lb.style == 2 || lb.style == 3 || lb.style == 6)
                tile = brush_tile(c.memory, lb.style, lb.style == 6 ? lb.color & 0xffff : lb.color, lb.hatch);
            if (lb.style && !tile) return fail(c, 87);
            const auto brush = gdi_handle();
            brushes.emplace(brush, lb.style == 0 || lb.style == 2 ? lb.color : tile->pixels[0]);
            if (tile) patterns.emplace(brush, Patterned{std::move(*tile), lb.style == 6 ? 5 : lb.style, lb.hatch});
            return brush;
        }
        if (name == "SetBrushOrgEx" || name == "GetBrushOrgEx") {
            auto it = dcs.find(c.arg(0));
            if (it == dcs.end()) return fail(c, 6);
            auto& origin = it->second.brush_origin;
            const auto out = name == "SetBrushOrgEx" ? c.arg(3) : c.arg(1);
            if (name == "GetBrushOrgEx" && !out) return fail(c, 87);
            if (out) c.memory.write(out, origin);
            if (name == "SetBrushOrgEx") origin = {int(c.arg(1)), int(c.arg(2))};
            return 1;
        }
        if (name == "UnrealizeObject") return !c.arg(0) ? 0 : brushes.contains(c.arg(0)) || palettes.contains(c.arg(0)) ? 1 : fail(c, 6);
        if (Va result; palette_request(name, c, result)) return result;
        if (gdi::text_query(name)) return text_query(name, c);
        if (name == "GetObjectType") {
            const auto id = c.arg(0);
            if (!id) return fail(c, 6);
            if (auto rec = recordings.find(id); rec != recordings.end()) return rec->second.enhanced ? 12 : 4; // metafile DCs
            if (auto dc = dcs.find(id); dc != dcs.end()) return dc->second.initial_bitmap ? 10 : 3; // OBJ_MEMDC, OBJ_DC
            if (ext_pens.contains(id)) return 11; // OBJ_EXTPEN
            if (auto meta = metafile_objects.find(id); meta != metafile_objects.end()) return meta->second.enhanced ? 13 : 9;
            if (pens.contains(id)) return 1;
            if (brushes.contains(id)) return 2;
            if (palettes.contains(id)) return 5;
            if (fonts.contains(id)) return 6;
            if (bitmaps.contains(id)) return 7;
            if (shapes.contains(id)) return 8;
            return fail(c, 6);
        }
        if (name == "CreatePenIndirect" || name == "CreatePen") {
            // LOGPEN { style, POINT width, colour }
            const bool indirect = name == "CreatePenIndirect";
            if (indirect && !c.arg(0)) return fail(c, 87);
            auto pen = indirect ? c.memory.read<Pen>(c.arg(0)) : Pen{Word(c.arg(0)), int(c.arg(1)), 0, Word(c.arg(2))};
            if (pen.style == 5) return gdi::stock + 8; // NULL_PEN
            if (pen.style > 6) pen.style = 0;
            pen.width = pen.width == std::numeric_limits<int>::min() ? 0 : std::abs(pen.width);
            pen.reserved = 0;
            const auto id = gdi_handle();
            pens.emplace(id, pen);
            return id;
        }
        if (name == "ExtCreatePen") {
            // (style, width, LOGBRUSH, dash count, dashes)
            const Word style = Word(c.arg(0)), count = Word(c.arg(3));
            const Word type = style & 0xf0000, kind = style & 0xf, cap = style & 0xf00, join = style & 0xf000;
            const int width = int(c.arg(1)) == std::numeric_limits<int>::min() ? 0 : std::abs(int(c.arg(1)));
            const bool cosmetic = type == 0;
            if (int(count) < 0) return 0; // no error
            if ((type != 0 && type != 0x10000) || !c.arg(2) || kind > 8 || cap > 0x200 || join > 0x2000 ||
                (kind == 7 ? !count || count > 16 || !c.arg(4) : count != 0)) return fail(c, 87);
            if (kind == 5) return gdi::stock + 8; // NULL_PEN
            auto brush_style = c.memory.read<Word>(c.arg(2));
            auto color = c.memory.read<Word>(c.arg(2) + 4);
            const Va hatch = c.memory.read<Va>(c.arg(2) + 8);
            // PS_INSIDEFRAME is geometric only and PS_ALTERNATE cosmetic only.
            if (cosmetic ? int(c.arg(1)) != 1 || brush_style || kind == 6 : kind == 8) return fail(c, 87);
            if (brush_style == 1) return gdi::stock + 8;
            std::vector<Word> dashes(count);
            if (count) c.memory.read(c.arg(4), dashes.data(), count * 4);
            if (count && (std::ranges::any_of(dashes, [](Word n) { return int(n) < 0; }) ||
                          std::ranges::all_of(dashes, [](Word n) { return !n; }))) return fail(c, 87);
            std::optional<gdi::Pattern> tile;
            if (brush_style == 2 || brush_style == 3) tile = brush_tile(c.memory, brush_style, color, hatch);
            else if (brush_style == 6) tile = brush_tile(c.memory, 6, color & 0xffff, hatch);
            else if (brush_style == 5) {
                if (const auto address = hatch ? rich_services.system(c, "GlobalLock", {hatch}) : 0) {
                    tile = brush_tile(c.memory, 6, color & 0xffff, address);
                    rich_services.system(c, "GlobalUnlock", {hatch});
                }
                brush_style = 6;
            }
            if (brush_style && !tile) return fail(c, 87);
            if (brush_style > 2) color = 0;
            const auto id = gdi_handle();
            pens.emplace(id, Pen{kind, width, 0, color});
            ext_pens.emplace(id, ExtPen{style, Word(width), brush_style, color, hatch, std::move(dashes), std::move(tile)});
            return id;
        }
        if (name == "GetDeviceGammaRamp" || name == "SetDeviceGammaRamp") {
            // The virtual display applies the identity ramp and accepts only it.
            if (!dcs.contains(c.arg(0)) && !display_dcs.contains(c.arg(0))) return fail(c, 6);
            if (!c.arg(1)) return fail(c, 87);
            std::array<std::uint16_t, 768> ramp{};
            if (name == "GetDeviceGammaRamp") {
                for (int i = 0; i < 768; ++i) ramp[std::size_t(i)] = std::uint16_t((i % 256) * 257);
                c.memory.write(c.arg(1), ramp.data(), sizeof(ramp));
                return 1;
            }
            c.memory.read(c.arg(1), ramp.data(), sizeof(ramp));
            for (int i = 0; i < 768; ++i)
                if (std::abs(int(ramp[std::size_t(i)]) - (i % 256) * 257) > 256) return fail(c, 50);
            return 1;
        }
        if (name == "GetObjectW" || name == "GetObjectA") {
            try { return get_object(name, c); }
            catch (const MemoryFault&) { return fail(c, 998); }
        }
        if (name == "DeleteObject") {
            auto id = c.arg(0);
            if (!id) return 0; // no error
            if (gdi::is_stock(id)) return brushes.contains(id) || pens.contains(id) || fonts.contains(id) || palettes.contains(id);
            if (selected(id)) return 0;
            if (palettes.erase(id)) return 1;
            if (brushes.erase(id)) { patterns.erase(id); return 1; }
            ext_pens.erase(id);
            const bool erased = shapes.erase(id) || pens.erase(id) || fonts.erase(id) || bitmaps.destroy(id, &c);
            bitmaps.collect_retired();
            return erased;
        }
        if (dc_attribute(name)) return dc_attributes(name, c);
        if (name == "DrawEdge" || name == "DrawFrameControl") {
            if (!dcs.contains(c.arg(0))) return fail(c, 6);
            if (!c.arg(1)) return fail(c, 87);
            auto r = c.memory.read<Rect>(c.arg(1));
            auto& mapping = dcs.at(c.arg(0)).drawing.mapping;
            auto device = r;
            if (!mapping.rectangle(device)) return fail(c, 87);
            if (name == "DrawFrameControl") return frame_control(c, c.arg(0), device);
            const Word kind = Word(c.arg(2)), flags = Word(c.arg(3));
            if (flags & 0x10) return fail(c, 87); // BF_DIAGONAL
            const auto before = device;
            edge(c.arg(0), device, kind, flags);
            if (flags & 0x2000) { // BF_ADJUST reports the interior in logical units
                const Rect interior{r.left + device.left - before.left, r.top + device.top - before.top,
                                    r.right + device.right - before.right, r.bottom + device.bottom - before.bottom};
                c.memory.write(c.arg(1), interior);
            }
            return 1;
        }
        if (name == "FillRect" || name == "FrameRect" || name == "DrawFocusRect" || name == "GetPixel" || name == "SetPixel" ||
            name == "SetTextColor" || name == "SetBkMode" || name == "SetBkColor" ||
            name.starts_with("DrawText") ||
            name.starts_with("TextOut") || name.starts_with("ExtTextOut")) return draw(name, c);
        if (name == "GetDeviceCaps") {
            if (!dcs.contains(c.arg(0))) return fail(c, 6);
            // A Windows metafile stands for no device at all.
            if (auto rec = recordings.find(c.arg(0)); rec != recordings.end() && !rec->second.enhanced) return c.arg(1) == 2 ? 5 : 0;
            return desktop::device_caps(int(c.arg(1)), screen_bounds());
        }
        if (name == "ReleaseDC") {
            // The window is not looked at: programs pass NULL or another one.
            auto it = dcs.find(c.arg(1));
            if (it == dcs.end() || !it->second.window || display_dcs.contains(c.arg(1))) return 0;
            const auto win = it->second.window;
            return release(c, win, false);
        }
        if (name == "GetDC" || name == "GetWindowDC" || name == "GetDCEx") {
            if (!c.arg(0) || c.arg(0) == desktop::window) {
                if (name == "GetDCEx") return extended_dc(c, desktop());
                return acquire(c, desktop(), false);
            }
        }
        if (name == "EnumChildWindows" || name == "EnumThreadWindows")
            return enumerate(c, name == "EnumThreadWindows");
        if (name == "EnumWindows") return enumerate(c, false, 0, c.arg(0), c.arg(1));
        if (name == "WindowFromPoint" || name == "ChildWindowFromPointEx")
            return from_point(c, name == "ChildWindowFromPointEx");
        // ChildWindowFromPoint considers hidden and disabled children;
        // RealChildWindowFromPoint only visible ones.
        if (name == "ChildWindowFromPoint") return from_point(c, true, 0u);
        if (name == "RealChildWindowFromPoint") return from_point(c, true, 1u);
        if (Va result; window_request(name, c, result)) return result;
        if (Va result; mdi_request(name, c, result)) return result;
        if (Va result; frame_request(name, c, result)) return result;
        if (Va result; page_request(name, c, result)) return result;
        if (name == "ScrollWindow" || name == "ScrollWindowEx" || name == "ScrollDC" || name == "EnableScrollBar")
            return scroll_request(name, c);
        if (name == "CreateMDIWindowW" || name == "CreateMDIWindowA") {
            // (class, title, style, x, y, width, height, client, instance, lParam)
            auto client = window(c.arg(7));
            if (!client || !client->mdi) return fail(c, 1400);
            const bool narrow = name.ends_with('A');
            auto text = [&](Va address) -> std::u16string {
                if (address <= 0xffff) return {};
                return narrow ? acp::decode(c.narrow(address, 256)) : c.wide(address, 256);
            };
            Scratch page(c.memory);
            const auto klass_text = text(c.arg(0)), title_text = text(c.arg(1));
            const Va klass = c.arg(0) <= 0xffff ? c.arg(0) : page.address + 64;
            const Va title = page.address + 64 + 520;
            if (c.arg(0) > 0xffff) c.memory.write(klass, klass_text.c_str(), (klass_text.size() + 1) * 2);
            c.memory.write(title, title_text.c_str(), (title_text.size() + 1) * 2);
            struct Create { Va klass, title, owner; int x, y, cx, cy; Word style, pad; Va param; } request{
                klass, title, c.arg(8), int(c.arg(3)), int(c.arg(4)), int(c.arg(5)), int(c.arg(6)), Word(c.arg(2)), 0, c.arg(9)};
            c.memory.write(page.address, request);
            return send(c, client, 0x220, 0, page.address);
        }
        if (name == "GetForegroundWindow") return foreground;
        if (name == "GetActiveWindow") return input_of(c).active;
        if (name.ends_with("DeferWindowPos")) return defer(name, c);
        if (name == "TrackMouseEvent" || name == "_TrackMouseEvent") return track(c);
        if (name == "SetCapture") return set_capture(c, c.arg(0));
        if (name == "GetCapture") return input_of(c).capture;
        if (name == "ReleaseCapture") { set_capture(c, 0); return 1; }
        if (name == "SetFocus") return c.arg(0) == desktop::window ? fail(c, 5) : set_focus(c, c.arg(0));
        if (name == "SetActiveWindow" && !c.arg(0)) {
            const Va old = input_of(c).active;
            set_active(c, c.thread_id(), 0);
            return old;
        }
        if (name == "GetFocus") return input_of(c).focus;
        // The desktop token identifies the guest coordinate space. Keep it
        // out of the application's HWND map, focus order and presentation.
        if (c.arg(0) == desktop::window) {
            if (name == "IsWindow" || name == "IsWindowVisible" || name == "IsWindowEnabled") return 1;
            if (name == "GetParent" || name == "GetAncestor" || name == "IsChild" || name == "IsIconic" ||
                name == "IsZoomed" || name.starts_with("GetWindowText")) return 0;
            if (name == "GetWindow") { // GW_CHILD: the topmost top-level window
                if (Word(c.arg(1)) == 5)
                    for (auto id : order)
                        if (auto w = window(id); !w->parent && !w->message_only) return id;
                return 0;
            }
            if (name.starts_with("GetWindowLong"))
                return int(c.arg(1)) == -16 ? 0x96000000 : 0; // WS_POPUP | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN
            if (name == "GetDpiForWindow") return desktop::dpi;
            if (name == "GetWindowDpiAwarenessContext") return desktop::Awareness::system;
            if (name == "MonitorFromWindow") return desktop::monitor;
            if (name == "GetClassNameA") return narrow_text(c, c.arg(1), int(c.arg(2)), u"#32769");
            if (name == "GetClassNameW") return copy_text(c, c.arg(1), int(c.arg(2)), u"#32769");
            if (name == "GetClientRect" || name == "GetWindowRect") {
                if (!c.arg(1)) return fail(c, 87);
                try { c.memory.write(c.arg(1), screen_bounds()); }
                catch (const MemoryFault&) { return fail(c, 998); }
                return 1;
            }
            if (name == "ClientToScreen" || name == "ScreenToClient")
                return map_points(c, 0, 0, c.arg(1), 1, false);
        }
        if (c.arg(0) == 0xffff && (name.starts_with("SendMessage") || name.starts_with("SendNotifyMessage")))
            return broadcast(name, c);
        auto win = window(c.arg(0));
        if (name == "IsWindow") return bool(win);
        if (name == "LockWindowUpdate") return lock_updates(c, c.arg(0));
        // The offscreen desktop has no visible minimize/restore animation;
        // the caller's window state change happens on its own.
        if (name == "DrawAnimatedRects") return 1;
        if (theme::supports(name) && name != "SetLayeredWindowAttributes") {
            if (!win) return theme::invalid_handle;
            if (name == "SetWindowTheme") {
                auto& t = win->theme();
                t.app = c.arg(1) ? c.wide(c.arg(1)) : std::u16string{};
                t.classes = c.arg(2) ? c.wide(c.arg(2)) : std::u16string{};
                send(c, win, 0x31a); // WM_THEMECHANGED
                return 0;
            }
            if (name == "DwmSetWindowAttribute") {
                if (!c.arg(2) || !Word(c.arg(3))) return theme::invalid_arg;
                return theme::composition_disabled;
            }
            if (name == "DwmEnableBlurBehindWindow" || name == "DwmExtendFrameIntoClientArea") {
                if (!c.arg(1)) return theme::invalid_arg;
                return theme::composition_disabled;
            }
            if (name == "DwmGetWindowAttribute") {
                // (hwnd, attribute, buffer, bytes)
                const Word attribute = Word(c.arg(1)), bytes = Word(c.arg(3));
                if (!c.arg(2)) return theme::invalid_arg;
                if (attribute == 9) { // DWMWA_EXTENDED_FRAME_BOUNDS: the window has no shadow
                    if (bytes != 16) return theme::invalid_arg;
                    c.memory.write(c.arg(2), window_rect(win));
                    return 0;
                }
                if (attribute == 1 || attribute == 14) { // NCRENDERING_ENABLED, CLOAKED
                    if (bytes != 4) return theme::invalid_arg;
                    c.memory.write<Word>(c.arg(2), 0);
                    return 0;
                }
                return theme::invalid_arg;
            }
            if (name == "SetWindowThemeAttribute") {
                // WTA_NONCLIENT with WTA_OPTIONS { flags, mask }
                if (Word(c.arg(1)) != 1 || !c.arg(2) || Word(c.arg(3)) != 8) return theme::invalid_arg;
                const Word flags = c.memory.read<Word>(c.arg(2)), mask = c.memory.read<Word>(c.arg(2) + 4);
                auto& t = win->theme();
                t.nonclient = (t.nonclient & ~mask) | (flags & mask);
                return 0;
            }
            if (name == "EnableThemeDialogTexture") {
                win->theme().texture = Word(c.arg(1));
                return 0;
            }
            if (name == "DrawThemeParentBackground") {
                if (!dcs.contains(c.arg(1))) return theme::invalid_handle;
                if (auto parent = window(win->above())) {
                    send(c, parent, erase_background, c.arg(1));
                    if (!parent->destroying) send(c, parent, 0x318, c.arg(1), 4); // WM_PRINTCLIENT
                }
                return 0;
            }
            if (name == "BufferedPaintStopAllAnimations") return 0;
        }
        if (!win) return fail(c, 1400);
        if (name == "IsWindowVisible") return shown(win);
        if (name == "GetWindow") return relative(win, Word(c.arg(1)));
        if (name == "GetAncestor") {
            if (Word(c.arg(1)) == 1) // GA_PARENT: the desktop for a top-level window
                return win->parent ? win->parent : win->message_only ? 0 : desktop::window;
            if (Word(c.arg(1)) == 2 || Word(c.arg(1)) == 3) return root(win, Word(c.arg(1)) == 3);
            return fail(c, 87);
        }
        if (name == "GetLastActivePopup") {
            const auto current = window(input_of(win).active);
            for (auto w = current; w; w = window(w->owner))
                if (w == win) return current->hwnd;
            return win->hwnd;
        }
        if (name == "SetParent") return reparent(c, win, c.arg(1));
        if (name == "EnableWindow") return enable(c, win);
        if (name == "IsWindowEnabled") return !(win->style & disabled); // whatever its parent is
        if (name == "SetForegroundWindow" || name == "BringWindowToTop") return activate(c, win);
        if (name == "SetActiveWindow") {
            if (!shares_input(c, win)) return 0;
            const auto old = input_of(c).active;
            const auto top = activation_root(win);
            return top && set_active(c, win->thread_id, top) ? old : 0;
        }
        if (name == "GetWindowPlacement" || name == "SetWindowPlacement")
            return placement(c, win, name == "SetWindowPlacement");
        if (name == "IsIconic") return bool(win->style & minimized);
        if (name == "IsZoomed") return bool(win->style & maximized);
        if (name == "SetLayeredWindowAttributes") {
            const Word flags = Word(c.arg(3));
            if (!(win->extended & 0x80000) || flags & ~3u) return fail(c, 87);
            auto& t = win->theme();
            const bool first = !std::exchange(t.layered, true);
            t.layer_flags = flags;
            if (flags & 1) t.color_key = Word(c.arg(1));
            if (flags & 2) t.alpha = Word(c.arg(2)) & 255;
            // Only now does the system show the window, so all of it is painted.
            if (first && shown(win)) redraw(c, win, regions::rectangle(win->area), 0x85);
            return 1;
        }
        if (name=="GetClassNameA") return narrow_text(c,c.arg(1),int(c.arg(2)),win->name);
        if (name == "CreateCaret") {
            if (c.arg(1) > 1 && !bitmaps.contains(c.arg(1))) return fail(c, 6);
            caret = {win->hwnd, c.arg(1), std::max(1, int(c.arg(2))), std::max(1, int(c.arg(3)))};
            return 1;
        }
        if (name == "ShowScrollBar") {
            auto bar = Word(c.arg(1));
            if (bar > 3 || bar == 2) return fail(c, 87);
            Word mask = bar == 0 ? 0x100000 : bar == 1 ? 0x200000 : 0x300000;
            show_bars(c, win, mask, Word(c.arg(2)) != 0);
            return 1;
        }
        if (name.starts_with("SetScroll") || name.starts_with("GetScroll")) {
            auto bar = Word(c.arg(1));
            // SB_CTL: the window is a scroll bar control, reached through
            // its SBM_* messages. One that ignores them reports an empty bar.
            if (bar == 2) {
                if (name == "GetScrollPos") return send(c, win, 0xe1, 0, 0);
                if (name == "SetScrollPos") return send(c, win, 0xe0, c.arg(2), c.arg(3));
                if (name == "GetScrollRange") {
                    if (!c.arg(2) || !c.arg(3)) return fail(c, 87);
                    c.memory.write(c.arg(2), 0);
                    c.memory.write(c.arg(3), 0);
                    send(c, win, 0xe3, c.arg(2), c.arg(3));
                    return 1;
                }
                if (name == "SetScrollRange") {
                    send(c, win, c.arg(4) ? 0xe6 : 0xe2, c.arg(2), c.arg(3));
                    return 1;
                }
                if (name == "GetScrollInfo") return send(c, win, 0xea, 0, c.arg(2));
                if (name == "SetScrollInfo") return send(c, win, 0xe9, c.arg(3), c.arg(2));
            }
            if (bar >= win->scroll.size()) return fail(c, 87);
            if (name == "GetScrollInfo" && !win->scroll[bar].used && !(win->style & 0x300000)) return fail(c, 1447);
            if (name == "GetScrollRange" && !win->scroll[bar].used && !(win->style & 0x300000) && c.arg(2) && c.arg(3)) {
                c.memory.write(c.arg(2), 0);
                c.memory.write(c.arg(3), 0);
                return 1;
            }
            if (name.starts_with("Set")) win->scroll[bar].used = true;
            const auto result = win->scroll[bar].message(name, c);
            // A new range or page shows the bar if there is something to
            // scroll and hides it otherwise, unless SIF_DISABLENOSCROLL
            // keeps it. The built-in controls decide for themselves.
            Word mask = 0;
            if (name == "SetScrollRange") mask = 1;
            else if (name == "SetScrollInfo" && c.arg(2)) mask = c.memory.read<Word>(c.arg(2) + 4);
            if ((mask & 3) && (!win->control || win->dialog)) {
                const auto& scroll = win->scroll[bar];
                const bool needed = std::int64_t(scroll.high) - scroll.low >= std::max<std::int64_t>(scroll.page, 1);
                if (needed || !(mask & 8)) show_bars(c, win, bar ? 0x200000 : 0x100000, needed);
            }
            return result;
        }
        if (name == "SetWindowSubclass" || name == "RemoveWindowSubclass" ||
            name == "GetWindowSubclass" || name == "DefSubclassProc") return subclass(name, c, win);
        if (name == "SetPropW" || name == "GetPropW" || name == "RemovePropW") {
            // A property key is either an atom or a case-insensitive name.
            // Copy string names; their guest buffers may be temporary.
            const auto arg = c.arg(1);
            if (!arg) return fail(c, 87);
            std::pair<Word, std::u16string> key;
            if (arg <= 0xffff) key.first = Word(arg);
            else key.second = folded(c.wide(arg, 256));
            if (name == "SetPropW") {
                win->properties[std::move(key)] = c.arg(2);
                return 1;
            }
            auto at = win->properties.find(key);
            if (at == win->properties.end()) return 0;
            auto data = at->second;
            if (name == "RemovePropW") win->properties.erase(at);
            return data;
        }
        if (name == "GetMenu") return win->menu; // the control ID of a child
        if (name == "SetMenu") {
            if (is_child(win->style) || (c.arg(1) && !menus.contains(c.arg(1)))) return fail(c, 1401);
            win->menu = c.arg(1);
            frame_changed(c, win);
            return 1;
        }
        if (name == "DrawMenuBar") {
            if ((win->style & child_style) || !menus.contains(win->menu)) return 0;
            win->invalidate(win->area, false);
            return 1;
        }
        if (name == "GetSystemMenu") {
            if (!c.arg(1)) return window_menu(c,win);
            menus.destroy(std::exchange(win->system_menu,Va{}));
            return 0;
        }
        if (name == "TranslateAcceleratorW" || name == "TranslateAcceleratorA")
            return translate_accelerator(c,win);
        if (name == "IsChild") {
            for (auto node = window(c.arg(1)); node && is_child(node->style); node = window(node->parent))
                if (node->parent == win->hwnd) return 1;
            return 0;
        }
        if (name == "GetDpiForWindow") return desktop::dpi;
        if (name == "GetWindowDpiAwarenessContext") return win->dpi_context;
        if (name == "MonitorFromWindow")
            return !intersection(screen_rect(win), screen_bounds()).empty() || Word(c.arg(1)) ? desktop::monitor : 0;
        if (name == "ClientToScreen") return map_points(c, win->hwnd, 0, c.arg(1), 1, false);
        if (name == "ScreenToClient") return map_points(c, 0, win->hwnd, c.arg(1), 1, false);
        if (name=="DefDlgProcA" || name=="DefDlgProcW") {
            if (win->extra.size()<30) return fail(c,87);
            if (!win->dialog) win->dialog.emplace();
            return dialog_proc(c,win,Word(c.arg(1)),c.arg(2),c.arg(3),name.ends_with('A'));
        }
        if (name == "DefWindowProcW" || name == "DefWindowProcA")
            return default_proc(c, win, Word(c.arg(1)), c.arg(2), c.arg(3),name.ends_with('A'));
        if (name == "DestroyWindow") {
            // Only the thread that created a window can destroy it.
            if (win->thread_id != c.thread_id() && c.has_thread()) return fail(c, 5);
            remove(c, win);
            return 1;
        }
        if (name == "SendMessageW" || name == "SendMessageA")
            return send(c,win,Word(c.arg(1)),c.arg(2),c.arg(3),name.ends_with('A'));
        if (name == "ChangeWindowMessageFilterEx") return change_filter(c, win);
        if (name.starts_with("SendMessageTimeout") || name.starts_with("SendNotifyMessage") ||
            name.starts_with("SendMessageCallback")) return send_variant(name, c, win);
        if (name == "GetClassNameW") return copy_text(c, c.arg(1), int(c.arg(2)), win->name);
        if (name == "GetParent") {
            const auto parent = logical_parent(win);
            return !parent && is_child(win->style) ? desktop::window : parent;
        }
        if (name == "GetListBoxInfo") return win->list_box ? send(c,win,0x1b2) : fail(c,1400);
        if (name == "GetDlgCtrlID") return Word(win->menu);
        if (name.starts_with("GetDlgItem") || name.starts_with("SetDlgItem") ||
            name.starts_with("SendDlgItemMessage") || name == "CheckDlgButton" ||
            name == "IsDlgButtonChecked" || name == "CheckRadioButton") return dialog_item(name, c, win);
        if (name == "EndDialog") {
            if (!win->dialog || win->destroying) return fail(c, 87);
            win->dialog->result = c.arg(1);
            if (const auto owner = window(win->above());
                owner && !owner->destroying && (owner->style & disabled)) {
                owner->style &= ~disabled;
                send(c, owner, 0x0a, 1);
            }
            return 1;
        }
        if (name == "MapDialogRect") {
            if (!win->dialog || !c.arg(1)) return fail(c, 87);
            c.memory.write(c.arg(1), win->dialog->units.pixels(c.memory.read<Rect>(c.arg(1))));
            return 1;
        }
        if (name == "GetNextDlgGroupItem" || name == "GetNextDlgTabItem") {
            if (!c.arg(1) && name == "GetNextDlgTabItem") return fail(c,87);
            return next_control(win,c.arg(1),c.arg(2)!=0,name == "GetNextDlgGroupItem");
        }
        if (name == "IsDialogMessageW" || name == "IsDialogMessageA") return dialog_key(c,win,c.arg(1),name.ends_with('A'));
        if (name == "SetWindowTextW" || name=="SetWindowTextA")
            return send(c,win,set_text,0,c.arg(1),name.ends_with('A'));
        if (name == "GetWindowTextW" || name=="GetWindowTextA") {
            // The buffer starts out empty. A bad one gives no text.
            if (int(c.arg(2)) <= 0) return 0;
            try {
                if (name.ends_with('A')) c.memory.write(c.arg(1), std::uint8_t{});
                else c.memory.write(c.arg(1), char16_t{});
            } catch (const MemoryFault&) { return fail(c, 998); }
            return send(c,win,get_text,Word(c.arg(2)),c.arg(1),name.ends_with('A'));
        }
        // The stored caption, without sending WM_GETTEXT to the window.
        if (name == "InternalGetWindowText") return copy_text(c,c.arg(1),int(c.arg(2)),win->title);
        if (name == "GetWindowTextLengthW" || name=="GetWindowTextLengthA")
            return send(c,win,text_length,0,0,name.ends_with('A'));
        if (name == "GetWindowWord" || name == "SetWindowWord") {
            // Only the user data and the extra bytes of the window.
            const auto index = int(c.arg(1));
            const bool write = name[0] == 'S';
            std::uint16_t old{}, value = std::uint16_t(c.arg(2));
            if (index == -21) {
                old = std::uint16_t(win->user);
                if (write) win->user = (Word(win->user) & 0xffff0000u) | value;
            } else {
                if (index < 0 || std::size_t(index) + 2 > win->extra.size()) return fail(c, 1413);
                std::memcpy(&old, win->extra.data() + index, 2);
                if (write) std::memcpy(win->extra.data() + index, &value, 2);
            }
            return old;
        }
        if (name.starts_with("GetWindowLong") || name.starts_with("SetWindowLong"))
            return window_data(name, c, win);
        if (name == "SetWindowPos" || name == "MoveWindow") {
            const bool move = name == "MoveWindow";
            const unsigned at = move ? 1 : 2;
            const Word flags = move ? c.arg(5) ? 0x14u : 0x1cu : Word(c.arg(6));
            const Va after = move ? 0 : c.arg(1);
            // The icon of a minimized top-level window is out of sight and stays there.
            const bool parked = (win->style & minimized) && !win->parent && win->outer.left == -32000 && win->outer.top == -32000;
            // Behind a window that is no sibling: accepted without effect.
            if (const auto other = window(after); other && !(flags & 4) && other != win &&
                (other->parent != win->parent || other->message_only != win->message_only)) return 1;
            return position(c, win, {win->hwnd, after, std::clamp(int(c.arg(at)), -32768, 32767),
                                     std::clamp(int(c.arg(at + 1)), -32768, 32767), std::clamp(int(c.arg(at + 2)), 0, 32767),
                                     std::clamp(int(c.arg(at + 3)), 0, 32767), flags | (parked ? 3u : 0u)});
        }
        if (name == "ShowWindow") {
            const bool was = win->style & visible;
            display(c, win, Word(c.arg(1)));
            return was;
        }
        if (name == "OpenIcon") { // restore (SW_RESTORE), which also activates
            display(c, win, 9);
            return 1;
        }
        if (name == "GetClientRect" || name == "GetWindowRect") {
            c.memory.write(c.arg(1), name == "GetClientRect" ? win->area : window_rect(win));
            return 1;
        }
        if (name == "SetWindowRgn") {
            // The system owns the region afterwards: the handle is consumed.
            std::optional<Region> shape;
            if (c.arg(1)) {
                auto source = shapes.find(c.arg(1));
                if (source == shapes.end()) return fail(c, 6);
                shape = std::move(source->second);
                shapes.erase(source);
            }
            win->shape = std::move(shape);
            for (auto& [id, dc] : dcs)
                if (dc.window == win && !dc.painting) limit(dc, regions::rectangle(canvas(win)));
            if (c.arg(2)) win->invalidate(win->area, true);
            return 1;
        }
        if (name == "GetWindowRgn" || name == "GetWindowRgnBox") {
            if (!win->shape) return 0; // ERROR: the window has no region
            if (name == "GetWindowRgnBox") {
                if (!c.arg(1)) return fail(c, 87);
                c.memory.write(c.arg(1), bounds(*win->shape));
                return regions::kind(*win->shape);
            }
            auto dest = shapes.find(c.arg(1));
            if (dest == shapes.end()) return fail(c, 6);
            dest->second = *win->shape;
            return regions::kind(dest->second);
        }
        if (name == "GetWindowDC" || name == "GetDC" || name == "BeginPaint") {
            const auto id = acquire(c, win, name == "BeginPaint", name != "GetWindowDC");
            if (name == "GetWindowDC") from_corner(win, id);
            return id;
        }
        if (name == "EndPaint") return release(c, win, true);
        if (name == "UpdateWindow") { // like RedrawWindow, it includes the children
            redraw(c, win, regions::rectangle(win->area), 0x100);
            return 1;
        }
        if (name == "GetDCEx") {
            const auto id = extended_dc(c, win);
            if (id && (c.arg(2) & 1)) from_corner(win, id); // DCX_WINDOW
            return id;
        }
        if (name == "RedrawWindow" || name == "InvalidateRgn" || name == "ValidateRgn" ||
            name == "GetUpdateRect" || name == "GetUpdateRgn") return damage(name, c, win);
        if (name == "InvalidateRect" || name == "ValidateRect") {
            const auto rect = c.arg(1) ? c.memory.read<Rect>(c.arg(1)) : win->area;
            redraw(c, win, regions::rectangle(rect), name == "ValidateRect" ? 8 : Word(c.arg(2)) ? 5 : 1);
            return 1;
        }
        throw std::logic_error("missing GUI service " + std::string(name));
    }
};

namespace {

void bind_class_procedures(window_classes::Registry& class_table,
                           const std::function<Va(std::string_view, std::string_view)>& allocate) {
    class_table.procedures.bind([allocate](std::u16string_view klass, std::string_view encoding) {
        std::string_view library = "user32.dll";
        for (const auto& item : window_classes::standard_classes)
            if (item.name == klass && item.controls)
                library = item.controls == 0x10000 ? "riched20.dll" : item.controls == 0x20000 ? "msftedit.dll" :
                          item.controls == 0x40000 ? "riched32.dll" : "comctl32.dll";
        return allocate(library, utf8(klass) + std::string(window_classes::Procedures::suffix) + std::string(encoding));
    });
}

void validate_script(std::vector<GuiCommand>& commands) {
    for (auto& item : commands) {
        using Target = GuiCommand::Target;
        const bool named = item.target == Target::Class || item.target == Target::Title;
        if ((!named && item.target != Target::Main && item.target != Target::Focus && item.target != Target::Tray) ||
            (named && item.class_name.empty()) || item.class_name.size() > 256 ||
            item.class_name.find(u'\0') != item.class_name.npos)
            throw std::invalid_argument("invalid guest message target");
        if (item.expected_row) {
            if (item.target!=Target::Class || folded(item.class_name)!=u"syslistview32" ||
                item.message!=0x1073 || item.wparam>0x7fffffffu || item.expected_row->size()>32767 ||
                item.expected_row->find(u'\0')!=item.expected_row->npos)
                throw std::invalid_argument("invalid list row assertion");
        } else if (item.target == Target::Tray) {
            if ((item.message != 0x202 && item.message != 0x205) || item.wparam)
                throw std::invalid_argument("invalid notification icon action");
        } else if (!((item.message == close && !item.wparam) ||
              ((item.message == 0x100 || item.message == 0x101) && item.wparam <= 0xff) ||
              ((item.message == 0x102 || item.message == command) && item.wparam <= 0xffff)))
            throw std::invalid_argument("invalid guest message or parameter");
        if (item.target == Target::Class) item.class_name = folded(std::move(item.class_name));
    }
}

} // namespace

Gui::Gui() : Gui(nullptr) {}
Gui::Gui(ResourceApi* resources) : resources_(resources) {}
Gui::~Gui() = default;

Gui::Impl& Gui::ensure() {
    if (auto* p = current()) return *p;
    std::lock_guard lock(init_mutex_);
    if (impl_) return *impl_;
    auto created = std::make_unique<Impl>(resources_);
    created->files = files_;
    if (thread_count_) created->thread_count = std::move(thread_count_);
    if (register_service_) {
        created->register_service = register_service_;
        bind_class_procedures(created->class_table, register_service_);
        register_service_ = {};
    }
    if (shell_lists_) created->bitmaps.bind_shell_lists(std::move(shell_lists_));
    if (observe_input_) created->observe_input = std::move(observe_input_);
    if (pending_richedit_) {
        created->bind_richedit(std::move(*pending_richedit_));
        pending_richedit_.reset();
    }
    if (pending_show_window_) {
        created->endpoint = pending_endpoint_ ? std::move(pending_endpoint_) : presentation::native_panel();
    }
    if (pending_user_module_) created->class_table.user_module = pending_user_module_;
    if (pending_common_module_) created->class_table.common_module = pending_common_module_;
    if (pending_common_controls_) created->common_controls |= pending_common_controls_;
    created->raw.own_mouse = pending_own_mouse_;
    created->raw.own_keys = pending_own_keys_;
    if (!pending_commands_.empty()) {
        for (auto& cmd : pending_commands_) created->commands.push_back(std::move(cmd));
        std::vector<GuiCommand>().swap(pending_commands_);
    }
    impl_ = std::move(created);
    impl_ptr_.store(impl_.get(), std::memory_order_release);
    return *impl_;
}

void Gui::bind_files(Files& files) {
    Impl* p = current();
    if (!p) {
        std::lock_guard lock(init_mutex_);
        if (!impl_) { files_ = &files; return; }
        p = impl_.get();
    }
    p->files = &files;
}

unsigned Gui::choose_path(Call& c, Va owner, std::u16string_view title,
                          std::u16string_view action, std::u16string& field, std::u16string_view label,
                          const FolderHooks* folder) {
    auto& impl = ensure();
    Impl::Guard guard(impl.user);
    Impl::Constructing building(impl.constructing);
    dialogs::Task task;
    task.parent=owner;
    task.title=title;
    task.content=label;
    task.buttons={{1,std::u16string(action)},{2,u"Cancel"}};
    try { return unsigned(impl.scripted_choice(c,std::move(task),&field,folder)); }
    catch (const regions::Limit&) { return unsigned(fail(c,8)); }
}

unsigned Gui::confirm_replace(Call& c, Va owner, std::u16string_view path) {
    auto& impl = ensure();
    Impl::Guard guard(impl.user);
    Impl::Constructing building(impl.constructing);
    dialogs::Task task;
    task.parent=owner;
    task.title=u"Confirm Save As";
    task.content=path;
    task.buttons={{6,u"Yes"},{7,u"No"}};
    try { return unsigned(impl.scripted_choice(c,std::move(task))); }
    catch (const regions::Limit&) { return unsigned(fail(c,8)); }
}

shell_images::Handles Gui::shell_icon(shell_images::Glyph glyph,unsigned flags) {
    auto& impl = ensure();
    Impl::Guard guard(impl.user);
    return impl.bitmaps.shell_icon(glyph,flags);
}

Va Gui::shell_list(int side) {
    auto& impl = ensure();
    Impl::Guard guard(impl.user);
    return impl.bitmaps.shell_list(side);
}
void Gui::bind_shell_lists(std::function<Va(int side)> allocate) {
    Impl* p = current();
    if (!p) {
        std::lock_guard lock(init_mutex_);
        if (!impl_) { shell_lists_ = std::move(allocate); return; }
        p = impl_.get();
    }
    p->bitmaps.bind_shell_lists(std::move(allocate));
}
Va Gui::shell_glyph(shell_images::Glyph glyph,int width,int height) {
    auto& impl = ensure();
    Impl::Guard guard(impl.user);
    return impl.bitmaps.shell_glyph(glyph,width,height);
}

bool Gui::supports(std::string_view name) {
    if (user_services::supports(name) || raw_input::supports(name)) return true;
    if (name.find(window_classes::Procedures::suffix) != name.npos) return true;
    if (Impl::dc_attribute(name) || name == "DrawEdge" || name == "DrawFrameControl") return true;
    constexpr std::string_view entries[]{
        "GetMenu", "SetMenu", "GetSystemMenu", "DrawMenuBar", "TrackPopupMenu", "TrackPopupMenuEx", "EndMenu",
        "GetMenuCheckMarkDimensions",
        "TranslateAcceleratorW", "TranslateAcceleratorA", "SetKeyboardState",
        "CreateStatusWindowW", "CreateStatusWindowA", "CreateToolbarEx", "ImageList_LoadImageA", "ImageList_LoadImageW", "CreateUpDownControl",
        "InitCommonControls", "InitCommonControlsEx", "RegisterWindowMessageW", "FindWindowW", "FindWindowExW",
        "SetWindowPos", "MoveWindow", "ClientToScreen", "ScreenToClient", "MapWindowPoints", "IsChild",
        "GetWindowThreadProcessId", "GetDpiForWindow", "MonitorFromWindow", "EnumDisplayMonitors", "GetDeviceCaps",
        "GetWindowDpiAwarenessContext", "GetDesktopWindow", "SetCursorPos", "ClipCursor", "GetClipCursor",
        "GetCursorInfo", "GetPhysicalCursorPos", "SetPhysicalCursorPos",
        "CreateWindowExW", "CreateWindowExA", "DefWindowProcA", "CallWindowProcA",
        "DestroyWindow", "ShowWindow", "OpenIcon", "IsWindow", "IsWindowUnicode", "IsWindowVisible", "GetParent", "GetClassNameW",
        "GetListBoxInfo",
        "GetOpenFileNameW", "GetOpenFileNameA", "GetSaveFileNameW", "GetSaveFileNameA", "CommDlgExtendedError",
        "TaskDialogIndirect", "TaskDialog", "MessageBoxW", "MessageBoxA", "MessageBoxExW",
        "MessageBoxExA", "MessageBoxIndirectW", "MessageBoxIndirectA", "MessageBoxTimeoutW", "MessageBoxTimeoutA",
        "GetDlgCtrlID", "GetDlgItem", "SetFocus", "GetFocus", "CreateDialogParamW",
        "CreateDialogIndirectParamW", "DialogBoxParamW", "DialogBoxIndirectParamW", "EndDialog",
        "CreateDialogParamA", "CreateDialogIndirectParamA", "DialogBoxParamA", "DialogBoxIndirectParamA",
        "DefDlgProcA", "DefDlgProcW",
        "GetDlgItemTextA", "GetDlgItemTextW", "SetDlgItemTextA", "SetDlgItemTextW", "GetDlgItemInt",
        "CheckDlgButton", "CheckRadioButton", "IsDlgButtonChecked", "SendDlgItemMessageA",
        "SetDlgItemInt", "SendDlgItemMessageW", "GetNextDlgGroupItem", "GetNextDlgTabItem",
        "IsDialogMessageW", "IsDialogMessageA", "MapDialogRect", "GetDialogBaseUnits",
        "TrackMouseEvent", "_TrackMouseEvent",
        "SetPropW", "GetPropW", "RemovePropW", "SetCapture", "GetCapture", "ReleaseCapture",
        "SetWindowSubclass", "GetWindowSubclass", "RemoveWindowSubclass", "DefSubclassProc",
        "SetWindowsHookExW", "SetWindowsHookExA", "CallNextHookEx", "UnhookWindowsHookEx",
        "Arc", "ArcTo", "Chord", "Pie", "PolyBezier", "PolyBezierTo", "CreatePenIndirect", "ExtCreatePen",
        "CreateEnhMetaFileW", "CreateEnhMetaFileA", "CloseEnhMetaFile", "DeleteEnhMetaFile",
        "GetEnhMetaFileHeader", "GetEnhMetaFileBits", "SetEnhMetaFileBits", "GetEnhMetaFileDescriptionW",
        "GetEnhMetaFileDescriptionA", "GetEnhMetaFilePaletteEntries", "CopyEnhMetaFileW", "CopyEnhMetaFileA",
        "GetEnhMetaFileW", "GetEnhMetaFileA", "PlayEnhMetaFile", "EnumEnhMetaFile", "PlayEnhMetaFileRecord",
        "GetWinMetaFileBits", "SetWinMetaFileBits", "CreateMetaFileW", "CreateMetaFileA", "CloseMetaFile",
        "DeleteMetaFile", "GetMetaFileBitsEx", "SetMetaFileBitsEx", "CopyMetaFileW", "CopyMetaFileA",
        "PlayMetaFile", "GetMetaFileW", "GetMetaFileA",
        "GetDeviceGammaRamp", "SetDeviceGammaRamp",
        "CreatePropertySheetPageW", "CreatePropertySheetPageA", "DestroyPropertySheetPage", "PropertySheetW", "PropertySheetA",
        "GetComboBoxInfo", "GetMenuBarInfo", "GetMenuItemRect", "AnimateWindow", "UpdateLayeredWindow",
        "UpdateLayeredWindowIndirect", "LoadCursorFromFileW", "LoadCursorFromFileA",
        "SetScrollInfo", "GetScrollInfo", "SetScrollRange", "GetScrollRange", "GetScrollPos",
        "SetScrollPos", "ShowScrollBar", "GetMessageTime", "GetMessagePos", "GetKeyboardState", "GetKeyState", "GetAsyncKeyState",
        "GetKeyboardLayout", "GetKeyboardLayoutList", "GetKeyboardLayoutNameW", "MapVirtualKeyW",
        "MapVirtualKeyA", "MapVirtualKeyExW", "MapVirtualKeyExA", "ToAscii", "ToAsciiEx",
        "ToUnicode", "ToUnicodeEx",
        "SetTimer", "SetCoalescableTimer", "KillTimer", "CreateCaret", "DestroyCaret", "SetCaretPos", "GetCaretPos",
        "ShowCaret", "HideCaret",
        "GetWindow", "GetAncestor", "GetActiveWindow", "GetForegroundWindow", "GetLastActivePopup",
        "SetForegroundWindow", "BringWindowToTop", "SetActiveWindow", "EnableWindow", "IsWindowEnabled", "SetParent",
        "EnumChildWindows", "EnumThreadWindows", "EnumWindows", "WindowFromPoint", "ChildWindowFromPointEx",
        "IsIconic", "IsZoomed", "GetWindowPlacement", "SetWindowPlacement", "BeginDeferWindowPos",
        "DeferWindowPos", "EndDeferWindowPos", "GetWindowDC", "GetClassNameA", "GetWindowTextA",
        "GetWindowLongPtrW", "SetWindowLongPtrW", "GetWindowLongW", "SetWindowLongW",
        "GetWindowTextW", "InternalGetWindowText", "SetWindowTextW", "GetWindowTextLengthW", "GetClientRect", "GetWindowRect",
        "RegisterWindowMessageA", "FindWindowA", "FindWindowExA",
        "GetWindowLongPtrA", "SetWindowLongPtrA", "GetWindowLongA", "SetWindowLongA", "GetWindowWord", "SetWindowWord",
        "SetWindowTextA", "GetWindowTextLengthA", "SendMessageA", "SendMessageTimeoutA",
        "PostMessageA", "GetMessageA", "PeekMessageA", "DispatchMessageA",
        "SendMessageW", "PostMessageW", "PostQuitMessage", "GetMessageW", "PeekMessageW", "WaitMessage",
        "DispatchMessageW", "TranslateMessage", "DefWindowProcW", "CallWindowProcW",
        "CreateDCW", "CreateDCA", "CreateICW", "CreateICA", "GetICMProfileW", "GetICMProfileA", "SetICMMode", "EnumICMProfilesW", "EnumICMProfilesA",
        "CreatePalette", "CreateHalftonePalette",
        "GetPaletteEntries", "SetPaletteEntries", "AnimatePalette", "ResizePalette", "GetNearestPaletteIndex",
        "SelectPalette", "RealizePalette", "GetSystemPaletteEntries", "GetSystemPaletteUse", "SetSystemPaletteUse",
        "UpdateColors", "StartDocW", "StartDocA", "EndDoc", "StartPage", "EndPage", "AbortDoc", "SetAbortProc",
        "Escape", "ExtEscape", "PrintDlgW", "PrintDlgA", "PrintDlgExW", "PrintDlgExA", "PageSetupDlgW", "PageSetupDlgA",
        "ChildWindowFromPoint", "RealChildWindowFromPoint", "GetTopWindow", "WindowFromDC", "GetShellWindow",
        "AllowSetForegroundWindow", "LockSetForegroundWindow", "GetMessageExtraInfo", "SetMessageExtraInfo",
        "NotifyWinEvent", "SetWinEventHook", "UnhookWinEvent", "IsWinEventHookInstalled", "BlockInput", "ExitWindowsEx", "WaitForInputIdle", "GetProcessDefaultLayout",
        "SetProcessDefaultLayout", "GetLastInputInfo", "GetGuiResources", "SetCaretBlinkTime", "SetSysColors",
        "GetGUIThreadInfo", "RegisterDeviceNotificationW", "RegisterDeviceNotificationA",
        "RegisterPowerSettingNotification", "UnregisterDeviceNotification", "UnregisterPowerSettingNotification",
        "GetTouchInputInfo", "CloseTouchInputHandle", "WinHelpW", "WinHelpA", "GetWindowInfo",
        "RealGetWindowClassW", "RealGetWindowClassA", "ShowWindowAsync", "ShowOwnedPopups", "IsHungAppWindow",
        "GetLayeredWindowAttributes", "RegisterTouchWindow", "UnregisterTouchWindow", "IsTouchWindow",
        "SetWindowDisplayAffinity", "GetWindowDisplayAffinity", "DragDetect", "EnumPropsW", "EnumPropsA",
        "EnumPropsExW", "EnumPropsExA", "VkKeyScanW", "VkKeyScanA", "VkKeyScanExW", "VkKeyScanExA",
        "GetKeyNameTextW", "GetKeyNameTextA", "GetKeyboardLayoutNameA", "LoadKeyboardLayoutW", "LoadKeyboardLayoutA",
        "ActivateKeyboardLayout",
        "GetCharWidthW", "GetCharWidthA", "GetCharWidth32W", "GetCharWidth32A", "GetCharWidthFloatW",
        "GetCharWidthFloatA", "GetCharABCWidthsW", "GetCharABCWidthsA", "GetCharABCWidthsFloatW",
        "GetCharABCWidthsFloatA", "GetCharABCWidthsI", "GetCharWidthI", "GetGlyphOutlineW", "GetGlyphOutlineA",
        "GetOutlineTextMetricsW", "GetOutlineTextMetricsA", "GetFontData", "GetCharacterPlacementW",
        "PlgBlt", "GetTransform", "SetVirtualResolution",
        "EnumFontFamiliesW", "EnumFontFamiliesA", "EnumFontFamiliesExA", "TranslateCharsetInfo",
        "AddFontResourceExW", "AddFontResourceExA", "AddFontResourceW", "AddFontResourceA",
        "RemoveFontResourceExW", "RemoveFontResourceExA", "RemoveFontResourceW", "RemoveFontResourceA",
        "AddFontMemResourceEx", "RemoveFontMemResourceEx", "TabbedTextOutW",
        "TabbedTextOutA", "GetTabbedTextExtentW", "GetTabbedTextExtentA", "GrayStringW", "GrayStringA",
        "DrawStateW", "DrawStateA", "DrawIcon", "InvertRect",
        "ChooseColorW", "ChooseColorA", "ChooseFontW", "ChooseFontA", "FindTextW", "FindTextA",
        "ReplaceTextW", "ReplaceTextA",
        "DefFrameProcW", "DefFrameProcA", "DefMDIChildProcW", "DefMDIChildProcA", "TranslateMDISysAccel",
        "CreateMDIWindowW", "CreateMDIWindowA", "ScrollWindow", "ScrollWindowEx", "ScrollDC", "EnableScrollBar",
        "PostThreadMessageW", "PostThreadMessageA", "GetQueueStatus", "GetInputState", "ReplyMessage",
        "InSendMessage", "InSendMessageEx", "SendNotifyMessageW", "SendNotifyMessageA",
        "SendMessageCallbackW", "SendMessageCallbackA",
        "AttachThreadInput", "keybd_event", "mouse_event", "SendInput",
        "GetDC", "ReleaseDC", "BeginPaint", "EndPaint", "UpdateWindow", "InvalidateRect", "ValidateRect",
        "SendMessageTimeoutW", "ChangeWindowMessageFilterEx", "LockWindowUpdate", "DrawAnimatedRects",
        "GetDCEx", "RedrawWindow", "InvalidateRgn", "ValidateRgn", "GetUpdateRect", "GetUpdateRgn",
        "CreateRectRgn", "CreateRectRgnIndirect", "CombineRgn", "GetRgnBox", "OffsetRgn",
        "CreateEllipticRgn", "CreateEllipticRgnIndirect", "CreateRoundRectRgn", "CreatePolygonRgn",
        "CreatePolyPolygonRgn", "SetRectRgn", "EqualRgn", "GetRegionData", "ExtCreateRegion", "FillRgn",
        "PaintRgn", "FrameRgn", "InvertRgn", "SetWindowRgn", "GetWindowRgn", "GetWindowRgnBox",
        "PtInRegion", "RectInRegion", "GetClipRgn", "SelectClipRgn", "ExtSelectClipRgn",
        "GetRandomRgn", "OffsetClipRgn",
        "GetClipBox", "PtVisible", "RectVisible", "IntersectClipRect", "ExcludeClipRect",
        "EnumFontFamiliesExW", "CreateFontW", "CreateFontA", "CreateFontIndirectW", "CreateFontIndirectA", "GetStockObject",
        "SetTextAlign", "GetTextAlign",
        "CreateCompatibleDC", "DeleteDC", "SetStretchBltMode",
        "SelectObject", "SaveDC", "RestoreDC", 
        "CreatePen", "GetObjectW", "GetObjectA", "CreateSolidBrush", "DeleteObject", "FillRect", "FrameRect", "GetPixel", "SetPixel", "SetTextColor",
        "CreateHatchBrush", "CreatePatternBrush", "CreateDIBPatternBrushPt", "CreateDIBPatternBrush", "CreateBrushIndirect", "SetMetaRgn", "GetMetaRgn",
        "SetBrushOrgEx", "GetBrushOrgEx", "UnrealizeObject", "GetObjectType", "DrawFocusRect",
        "SetBkMode", "SetBkColor", "TextOutW", "TextOutA",
        "ExtTextOutW", "ExtTextOutA", "DrawTextW", "DrawTextExW", "DrawTextA", "DrawTextExA"
    };
    return std::ranges::find(entries, name) != std::end(entries) || spooler::supports(name) || characters::supports(name) || stations::supports(name) || accessibility::supports(name) || dde::supports(name) || desktop::supports(name) ||
           desktop::Display::supports(name) || desktop::Awareness::supports(name) ||
           window_classes::Registry::supports(name) || gdi::DrawingState::supports(name) ||
           Menus::supports(name) || gdi::Bitmaps::supports(name) || theme::supports(name) || InputMethod::supports(name) ||
           gdi::text_query(name) || gdi::paths::supports(name) || gdi::text_info::supports(name) || richedit::supports(name) || richedit::Services::supports(name) ||
           gdi::extras::supports(name);
}

std::optional<Va> Gui::dispatch(std::string_view name, Call& c, bool known) {
    if (!known && !supports(name)) return std::nullopt;
    auto& impl = ensure();
    Impl::Guard guard(impl.user);
    try {
        if (name.find(window_classes::Procedures::suffix) != name.npos) return impl.direct(name, c);
        return impl.invoke(name, c);
    }
    catch (const regions::Limit&) { return fail(c, 8); }
    catch (const handles::Exhausted& e) { return fail(c, e.error); }
}

GuiStats Gui::statistics() const {
    auto* p = current();
    if (!p) return {};
    Impl::Guard guard(p->user);
    return p->stats;
}

Va Gui::wait_for_input(Call& c, unsigned count, unsigned mask, unsigned flags, unsigned timeout,
                       const std::function<Va(unsigned)>& poll) {
    auto& impl = ensure();
    Impl::Guard guard(impl.user);
    try { return impl.wait_for_input(c, count, mask, flags, timeout, poll); }
    catch (const regions::Limit&) { return fail(c, 8, 0xffffffff); }
}

void Gui::bind_procedures(const std::function<Va(std::string_view, std::string_view)>& allocate) {
    Impl* p = current();
    if (!p) {
        std::lock_guard lock(init_mutex_);
        if (!impl_) { register_service_ = allocate; return; }
        p = impl_.get();
    }
    Impl::Guard guard(p->user);
    p->register_service = allocate;
    bind_class_procedures(p->class_table, allocate);
}

void Gui::bind_threads(std::function<std::size_t()> count) {
    Impl* p = current();
    if (!p) {
        std::lock_guard lock(init_mutex_);
        if (!impl_) { thread_count_ = std::move(count); return; }
        p = impl_.get();
    }
    Impl::Guard guard(p->user);
    p->thread_count = std::move(count);
}

void Gui::thread_exit(Call& c) {
    if (!c.has_thread()) return;
    auto* p = current();
    if (!p) return;
    Impl::Guard guard(p->user);
    if (!p->existing_queue(c.thread_id())) return;
    try { p->thread_exit(&c, c.thread_id()); }
    catch (const regions::Limit&) {}
}

void Gui::thread_released(unsigned thread) {
    auto* p = current();
    if (!p) return;
    Impl::Guard guard(p->user);
    p->thread_exit(nullptr, thread);
}

bool Gui::with_dc(Va handle, const std::function<void(const gdi::Target&,gdi::Bitmaps&)>& visit) {
    auto* p = current();
    if (!p) return false;
    Impl::Guard guard(p->user);
    const auto dc = p->target(handle);
    if (!dc.valid()) return false;
    visit(dc, p->bitmaps);
    return true;
}

Va Gui::window_for_dc(Va handle) const {
    auto* p = current();
    if (!p) return 0;
    Impl::Guard guard(p->user);
    const auto it = p->dcs.find(handle);
    if (it == p->dcs.end() || it->second.bitmap) return 0;
    const auto& win = it->second.window;
    return win && !win->destroying ? win->hwnd : 0;
}

bool Gui::present_window(Va window, unsigned& width, unsigned& height, bool bgra,
                         std::span<const std::byte> data) {
    auto* p = current();
    if (!p) return false;
    Impl::Guard guard(p->user);
    auto win = p->window(window);
    if (!win || win->destroying || !win->surface || win->area.empty()) return false;
    auto target = win->surface->area();
    if (data.empty()) {
        width = unsigned(target.right);
        height = unsigned(target.bottom);
        return true;
    }
    if (!width || !height || width > 16384 || height > 16384 ||
        data.size() != std::size_t(width) * height * 4 || p->update_lock == window)
        return false;
    if (width == unsigned(target.right) && height == unsigned(target.bottom)) {
        // COLORREF has RGBA byte order on Darwin. The bitmap writer ignores
        // source alpha and consumes the entire packed frame in one call.
        if (!bgra && reinterpret_cast<std::uintptr_t>(data.data()) % alignof(Color) == 0) {
            win->surface->write(target, {reinterpret_cast<const Color*>(data.data()), data.size()/4});
        } else {
            // Convert BGRA (or an unaligned source) in bounded stack tiles.
            // No frame-sized allocation or pixel-coordinate divisions.
            std::array<Color,1024> tile;
            const auto* src = data.data();
            for (int y = 0; y < target.bottom; ++y) {
                for (int x = 0; x < target.right; x += int(tile.size())) {
                    const auto n = std::min(int(tile.size()), target.right-x);
                    for (int i = 0; i < n; ++i, src += 4) {
                        Color c;
                        std::memcpy(&c, src, sizeof c);
                        tile[i] = bgra ? ((c & 255) << 16) | (c & 0xff00) | ((c >> 16) & 255) : c;
                    }
                    win->surface->write({x,y,x+n,y+1}, std::span(tile).first(n));
                }
            }
        }
    } else {
        // The guest swap chain and client area can differ during a resize.
        // Nearest-neighbor sampling maps pixel centers without reading padding.
        std::vector<Color> row(target.right);
        for (int y = 0; y < target.bottom; ++y) {
            const auto sy = (2*y+1) * height / (2*target.bottom);
            for (int x = 0; x < target.right; ++x) {
                const auto sx = (2*x+1) * width / (2*target.right);
                const auto* px = data.data() + 4*(sy*width + sx);
                row[x] = std::to_integer<Word>(px[bgra ? 2 : 0]) |
                         (std::to_integer<Word>(px[1]) << 8) |
                         (std::to_integer<Word>(px[bgra ? 0 : 2]) << 16);
            }
            win->surface->write({0,y,target.right,y+1}, row);
        }
    }
    win->surface->present();
    if (offscreen::main_thread()) p->publish();
    return true;
}

void Gui::show_window(bool enabled, std::shared_ptr<presentation::Endpoint> endpoint) {
    Impl* p = current();
    if (!p) {
        std::lock_guard lock(init_mutex_);
        if (!impl_) {
            pending_show_window_ = enabled;
            pending_endpoint_ = enabled ? std::move(endpoint) : nullptr;
            return;
        }
        p = impl_.get();
    }
    Impl::Guard guard(p->user);
    if (p->have_app) throw std::logic_error("display opt-in must precede guest window creation");
    if (enabled && !endpoint) endpoint = presentation::native_panel();
    p->endpoint = enabled ? std::move(endpoint) : nullptr;
}

void Gui::bind_richedit(richedit::Hooks hooks) {
    Impl* p = current();
    if (!p) {
        std::lock_guard lock(init_mutex_);
        if (!impl_) { pending_richedit_.emplace(std::move(hooks)); return; }
        p = impl_.get();
    }
    Impl::Guard guard(p->user);
    p->bind_richedit(std::move(hooks));
}

void Gui::library_loaded(std::string_view library, Va base) {
    Impl* p = current();
    if (!p) {
        std::lock_guard lock(init_mutex_);
        if (!impl_) {
            if (library == "user32.dll") pending_user_module_ = base;
            if (library == "comctl32.dll") {
                pending_common_module_ = base;
                pending_common_controls_ |= 0xffff;
            }
            if (library == "shell32.dll" || library == "comdlg32.dll") pending_common_controls_ |= 0xffff;
            pending_common_controls_ |= richedit::library_classes(library);
            return;
        }
        p = impl_.get();
    }
    Impl::Guard guard(p->user);
    if (library == "user32.dll") p->class_table.user_module = base;
    if (library == "comctl32.dll") {
        // Version 6 registers every class; InitCommonControlsEx is optional.
        p->class_table.common_module = base;
        p->common_controls |= 0xffff;
    }
    // On Windows these import comctl32.
    if (library == "shell32.dll" || library == "comdlg32.dll") p->common_controls |= 0xffff;
    p->common_controls |= richedit::library_classes(library);
}

void Gui::observe_input(std::function<void(const InputEvent&)> observe) {
    Impl* p = current();
    if (!p) {
        std::lock_guard lock(init_mutex_);
        if (!impl_) { observe_input_ = std::move(observe); return; }
        p = impl_.get();
    }
    p->observe_input = std::move(observe);
}
void Gui::claim_input(bool mouse, Va window) {
    Impl* p = current();
    if (!p) {
        std::lock_guard lock(init_mutex_);
        if (!impl_) { (mouse ? pending_own_mouse_ : pending_own_keys_) = window; return; }
        p = impl_.get();
    }
    Impl::Guard guard(p->user);
    (mouse ? p->raw.own_mouse : p->raw.own_keys) = window;
}
bool Gui::notify_icon(Call& c, bool wide) {
    constexpr Word add = 0, modify = 1, remove = 2, set_version = 4; // 3: NIM_SETFOCUS
    constexpr Word has_message = 1, has_guid = 0x20;
    const auto operation = Word(c.arg(0));
    const auto data = c.arg(1);
    if (!data || operation > set_version) { c.error(87); return false; }
    // NOTIFYICONDATA for Win64. The text fields double in the Unicode form.
    const auto size = c.memory.read<Word>(data);
    const Va version_at = wide ? 816 : 432, guid_at = wide ? 952 : 504;
    Impl::TrayIcon wanted{c.memory.read<Va>(data + 8), c.memory.read<Word>(data + 16)};
    const auto flags = c.memory.read<Word>(data + 20);
    if ((flags & has_guid) && size >= guid_at + 16) {
        c.memory.read(data + guid_at, wanted.guid.data(), wanted.guid.size());
        wanted.by_guid = true;
    }
    auto& impl = ensure();
    Impl::Guard guard(impl.user);
    auto& tray = impl.tray;
    // The shell drops the icon of a window that no longer exists.
    std::erase_if(tray, [&](const auto& icon) { return !impl.window(icon.hwnd); });
    const auto found = std::ranges::find_if(tray, [&](const auto& icon) {
        return wanted.by_guid ? icon.by_guid && icon.guid == wanted.guid
                              : !icon.by_guid && icon.hwnd == wanted.hwnd && icon.id == wanted.id;
    });
    if (operation == add) {
        if (found != tray.end() || !impl.window(wanted.hwnd)) return false;
        if (flags & has_message) wanted.callback = c.memory.read<Word>(data + 24);
        tray.push_back(wanted);
        return true;
    }
    if (found == tray.end()) return false;
    if (operation == modify && (flags & has_message)) found->callback = c.memory.read<Word>(data + 24);
    if (operation == remove) tray.erase(found);
    if (operation == set_version) {
        const auto version = c.memory.read<Word>(data + version_at);
        if (version && version != 3 && version != 4) return false;
        found->version = version;
    }
    return true;
}

void Gui::script(std::vector<GuiCommand> commands) {
    validate_script(commands);
    Impl* p = current();
    if (!p) {
        std::lock_guard lock(init_mutex_);
        if (!impl_) { pending_commands_ = std::move(commands); return; }
        p = impl_.get();
    }
    Impl::Guard guard(p->user);
    std::deque<GuiCommand> checked;
    for (auto& item : commands) checked.push_back(std::move(item));
    p->commands.swap(checked);
    p->staged.reset();
}

std::size_t Gui::pending_script() const {
    Impl* p = current();
    if (!p) {
        std::lock_guard lock(init_mutex_);
        if (!impl_) return pending_commands_.size();
        p = impl_.get();
    }
    Impl::Guard guard(p->user);
    return p->commands.size();
}

} // namespace transmute::win64
