// The test endpoint has no native display or input source. Exercise the
// same compositor, Win32 queue and built-in controls used by a visible panel.
#include "win64/gui/gui.hpp"
#include "win64/gui/presentation.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <utility>

using namespace transmute::win64;
using namespace transmute::win64::presentation;

namespace {
using Word = std::uint32_t;
using Clock = std::chrono::steady_clock;
constexpr Va address = 0x10000000;
struct Message {
    Va hwnd;
    Word id, pad;
    Va w, l;
    Word time;
    int x, y;
    Word reserved;
};
static_assert(sizeof(Message) == 48);

void check(bool value, const char* text) {
    if (!value) throw std::runtime_error(text);
}

struct Probe : Endpoint {
    std::vector<Input> pending;
    std::vector<std::byte> pixels;
    unsigned frames{}, polls{}, hidden{}, width{}, height{};
    Va root{};
    std::u16string title;

    void publish(Frame frame) override {
        root = frame.window;
        if (!root) { ++hidden; return; }
        ++frames;
        title = frame.title;
        width = frame.width;
        height = frame.height;
        check(frame.rgba.size() == std::size_t(width)*height*4, "packed RGBA size");
        pixels.assign(frame.rgba.begin(), frame.rgba.end());
    }
    unsigned receive(bool wait, unsigned, std::vector<Input>& inputs) override {
        check(!wait, "test attempted to wait for real input");
        ++polls;
        inputs = std::exchange(pending, {});
        return unsigned(inputs.size());
    }
    Word pixel(unsigned x, unsigned y) const {
        Word color{};
        for (unsigned i=0; i<4; ++i)
            color |= std::to_integer<Word>(pixels.at((y*width+x)*4+i)) << (i*8);
        return color;
    }
};

struct App {
    Memory memory;
    Gui gui;
    std::shared_ptr<Probe> probe = std::make_shared<Probe>();
    explicit App(bool enabled) {
        memory.map(address, 4096, Read | Write);
        gui.show_window(enabled, probe);
    }
    Va operator()(std::string_view name, std::initializer_list<Va> args) {
        Call call(memory, std::span(args.begin(), args.size()));
        auto result = gui.dispatch(name, call);
        check(result.has_value(), "missing GUI service");
        return *result;
    }
    Va create(Va parent, int x, int y, int width, int height, Va atom=0x82) {
        static constexpr char16_t title[] = u"Owned \u03a9";
        memory.write(address+128,title,sizeof(title));
        const auto id = (*this)("CreateWindowExW",{0,atom,parent?0:address+128,
            parent?0x50000100u:0x90000000u, // SS_NOTIFY: otherwise the mouse goes to the parent
            Word(x),Word(y),Word(width),Word(height),parent,0,0,0});
        check(id!=0,"create guest window");
        return id;
    }
    void fill(Va id, Word rgba) {
        unsigned w=1,h=1;
        check(gui.present_window(id,w,h,false,std::as_bytes(std::span(&rgba,1))),"present guest pixels");
    }
    Message next(Word id=0) {
        if (!(*this)("PeekMessageW",{address,0,id?id:0x100u,id?id:0x20eu,1})) return {};
        return memory.read<Message>(address);
    }
};

void hidden() {
    App app(false);
    const auto root=app.create(0,0,0,20,20);
    app.fill(root,0xff443322);
    app.probe->pending.push_back({root,Kind::Close});
    check(!app.next(16).id && !app.probe->frames && !app.probe->polls, "default display must remain dormant");
    check(app("IsWindowVisible",{root})!=0,"logical ShowWindow must remain independent");
    check(app("DestroyWindow",{root})!=0,"destroy hidden root");
}

void composition_and_input() {
    App app(true);
    auto& out=*app.probe;
    const auto root=app.create(0,100,200,12,10);
    const auto lower=app.create(root,1,1,6,6);
    const auto upper=app.create(root,4,3,7,5);
    const auto grandchild=app.create(upper,-2,2,5,7);
    app.fill(root,0xff302010);
    app.fill(lower,0xff504030);
    app.fill(upper,0xff706050);
    app.fill(grandchild,0xff908070);
    // A new child window goes to the back of the z-order until it is raised.
    app.next();
    check(out.pixel(5,4)==0xff504030,"older sibling above a new child window");
    check(app("SetWindowPos",{upper,0,0,0,0,0,0x13})!=0,"raise child window");
    app.next();
    check(out.root==root && out.title==u"Owned \u03a9" && out.width==12 && out.height==10,"mirror metadata");
    for (unsigned y=0;y<10;++y) for (unsigned x=0;x<12;++x) {
        const Word expected = x>=4 && x<7 && y>=5 && y<8 ? 0xff908070 :
                              x>=4 && x<11 && y>=3 && y<8 ? 0xff706050 :
                              x>=1 && x<7 && y>=1 && y<7 ? 0xff504030 : 0xff302010;
        check(out.pixel(x,y)==expected,"child z order and ancestor clipping");
    }
    auto frames=out.frames;
    for (unsigned i=0;i<100;++i) app.next();
    check(frames==out.frames,"unchanged surface republished");
    out.pending={{root,Kind::Down,5,6,0,4},{root,Kind::Up,5,6,0,4}};
    auto ev=app.next();
    check(ev.hwnd==grandchild && ev.id==0x201 && ev.w==5 && ev.l==0x10003 &&
          ev.x==105 && ev.y==206, "mouse hit testing or coordinates");
    check(app("GetFocus",{})==grandchild,"mouse click focus");
    ev=app.next();
    check(ev.id==0x202 && ev.w==4 && ev.hwnd==grandchild,"button release");
    app("SetCapture",{lower});
    out.pending={{root,Kind::Move,0,0},{root,Kind::Wheel,9,7,0,8,-120}};
    ev=app.next();
    check(ev.id==0x200 && ev.hwnd==lower && Word(ev.l)==0xffffffff,"capture and negative coordinates");
    ev=app.next();
    check(ev.id==0x20a && ev.hwnd==lower && Word(ev.w)==0xff880008 &&
          ev.l==(207u<<16|109u),"wheel delta and screen coordinates");
    check(app("GetCursorPos",{address+256}) && app.memory.read<int>(address+256)==109 &&
          app.memory.read<int>(address+260)==207,"guest-only cursor position");
    app("ReleaseCapture",{});
    const auto button=app("CreateWindowExW",{0,0x80,0,0x50000003,1,1,6,4,root,99,0,0});
    check(button!=0 && app("SetWindowPos",{button,0,0,0,0,0,0x13}),"create guest check button");
    out.pending={{root,Kind::Down,3,2,0},{root,Kind::Up,3,2,0}};
    ev=app.next();
    check(ev.hwnd==button && ev.id==0x201,"button press target");
    app("DispatchMessageW",{address});
    check(app("GetCapture",{})==button,"pressed button captures pointer");
    ev=app.next();
    check(ev.hwnd==button && ev.id==0x202,"button release target");
    app("DispatchMessageW",{address});
    check(!app("GetCapture",{}) && app("SendMessageW",{button,0xf0,0,0})==1,"button confirmation");
    const auto edit=app.create(root,1,1,6,4,0x81);
    app("SetFocus",{edit});
    out.pending={{root,Kind::KeyDown,0,0,'A'}};
    ev=app.next();
    check(ev.hwnd==edit && ev.id==0x100 && ev.w=='A' && ev.l==0x001e0001,"keydown scan code");
    check(app("GetKeyState",{'A'})==0x8000 && app("TranslateMessage",{address}),"keyboard state");
    ev=app.next();
    check(ev.id==0x102 && ev.w=='a',"TranslateMessage");
    app("DispatchMessageW",{address});
    out.pending={{root,Kind::KeyUp,0,0,'A'},{root,Kind::Character,0,0,0x03a9}};
    ev=app.next();
    check(ev.id==0x101 && Word(ev.l)==0xc01e0001 && !app("GetKeyState",{'A'}),"keyup transition");
    ev=app.next();
    check(ev.id==0x102 && ev.w==0x03a9,"Unicode character");
    app("DispatchMessageW",{address});
    check(app("GetWindowTextW",{edit,address+256,16})==2 && app.memory.read<Word>(address+256)==0x03a90061,
          "text reached the guest EDIT");
    out.pending={{root+9999,Kind::Close},{root,Kind::Close}};
    ev=app.next(16);
    check(ev.hwnd==root && ev.id==16,"guest close routing");
    app("DispatchMessageW",{address});
    app.next(16);
    check(!app("IsWindow",{root}) && !out.root && out.hidden==1,"remove closed mirror");
}

// A user answers a message box: with the mouse, Enter, Escape and the close
// button. The owner is disabled meanwhile.
void message_box() {
    struct User : Probe {
        std::vector<Input> answer;
        Va owner{};
        App* app{};
        unsigned waits{};
        bool disabled{};
        unsigned receive(bool, unsigned, std::vector<Input>& inputs) override {
            check(++waits<1000,"message box ignores the user");
            inputs.clear();
            if (title==u"Question" && root!=owner) {
                disabled=!(*app)("IsWindowEnabled",{owner});
                for (auto input : std::exchange(answer,{})) {
                    input.window=root;
                    if (input.kind==Kind::Down || input.kind==Kind::Up) {
                        input.x+=int(width);
                        input.y+=int(height);
                    }
                    inputs.push_back(input);
                }
            }
            return unsigned(inputs.size());
        }
    };
    App app(true);
    auto user=std::make_shared<User>();
    user->app=&app;
    app.gui.show_window(true,user);
    const auto root=user->owner=app.create(0,0,0,200,100);
    static constexpr char16_t text[]=u"Save the changes?", title[]=u"Question";
    app.memory.write(address+512,text,sizeof(text));
    app.memory.write(address+640,title,sizeof(title));
    auto ask=[&](Word style, std::vector<Input> answer) {
        user->answer=std::move(answer);
        user->waits=0;
        const auto result=app("MessageBoxW",{root,address+512,address+640,style});
        check(user->disabled && app("IsWindowEnabled",{root}),"message box owner");
        return result;
    };
    const auto click=[](int x) { return std::vector<Input>{{0,Kind::Down,x,-25},{0,Kind::Up,x,-25}}; };
    check(ask(0x23,click(-50))==2 && ask(0x23,click(-150))==7 && ask(0x23,click(-250))==6,"message box buttons");
    check(ask(0x103,{{0,Kind::KeyDown,0,0,13}})==7,"message box default button");
    check(ask(3,{{0,Kind::KeyDown,0,0,27}})==2 && ask(0,{{0,Kind::KeyDown,0,0,27}})==1,"message box Escape");
    check(ask(1,{{0,Kind::Close}})==2 && ask(0,{{0,Kind::Close}})==1,"message box close button");
    user->answer=click(-50);
    user->waits=0;
    check(!app("TaskDialog",{root,0,address+640,0,address+512,9,0,address+768}) &&
          app.memory.read<Word>(address+768)==2,"task dialog button");
}

double cost(bool enabled) {
    App app(enabled);
    const auto root=app.create(0,0,0,640,360);
    unsigned w=640,h=360;
    std::vector<Word> pixels(w*h,0xff112233);
    const auto start=Clock::now();
    for (unsigned frame=0;frame<16;++frame) {
        pixels.front()=0xff112233+frame;
        check(app.gui.present_window(root,w,h,false,std::as_bytes(std::span(pixels))),"frame upload");
    }
    const auto elapsed=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
    if (enabled) check(app.probe->frames==16 && app.probe->pixel(0,0)==0xff112242,"last frame");
    else check(!app.probe->frames,"unexpected hidden compositor");
    return elapsed;
}
} // namespace

int main() try {
    hidden();
    composition_and_input();
    message_box();
    std::array<double,7> hidden_ms{},capture_ms{},delta_us{};
    for (unsigned i=0;i<hidden_ms.size();++i) {
        if (i%2) { capture_ms[i]=cost(true); hidden_ms[i]=cost(false); }
        else { hidden_ms[i]=cost(false); capture_ms[i]=cost(true); }
        delta_us[i]=(capture_ms[i]-hidden_ms[i])*1000./16;
    }
    std::ranges::sort(hidden_ms);
    std::ranges::sort(capture_ms);
    std::ranges::sort(delta_us);
    std::cout << "pairs=7 frames=16 640x360 median_hidden_ms=" << hidden_ms[3]
              << " median_capture_ms=" << capture_ms[3] << " paired_delta_us_per_frame=" << delta_us[3]
              << " range_us=[" << delta_us[0] << ',' << delta_us[6] << "]\n";
    check(!panel_orders(),"no real window may be ordered in a test");
    std::cout << "presentation pixels=120 native_orders=0\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
