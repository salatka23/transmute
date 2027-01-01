#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/input_event.hpp"
#include "win64/gui/richedit_com.hpp"
#include "win64/gui/shell_images.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Files;
class ResourceApi;
namespace gdi { struct Target; class Bitmaps; }
namespace presentation { class Endpoint; }

// Scalar, process-local messages for the offscreen guest queue. Class names
// are matched at delivery so a script can span creation of new controls.
struct GuiCommand {
    // Class and Title compare `class_name` with a window's class or title.
    // Tray is the notification area icon; its message is the button released
    // on it (WM_LBUTTONUP or WM_RBUTTONUP).
    enum class Target { Main, Focus, Class, Title, Tray };
    Target target;
    std::u16string class_name;
    std::uint32_t message;
    Va wparam;
    std::optional<std::u16string> expected_row{};
    std::uint32_t delay{}; // milliseconds from the time the target could take it
};

struct GuiStats {
    Va windows{}, paints{}, messages{}, appkit_events{};
};

// One per guest process. Constructing this object opens no application,
// windows or native event sources. Guest rendering is always offscreen.
class Gui {
public:
    Gui();
    explicit Gui(ResourceApi* resources);
    ~Gui();
    Gui(const Gui&) = delete;
    Gui& operator=(const Gui&) = delete;

    static bool supports(std::string_view name);
    // `known` skips the check that this name belongs here.
    std::optional<Va> dispatch(std::string_view name, Call& call, bool known = false);
    GuiStats statistics() const;

    // MsgWaitForMultipleObjects(Ex) for the calling thread. `poll` waits on
    // the kernel handles for at most the given milliseconds and returns the
    // Win32 wait result; it is empty without handles. A result of `count`
    // (WAIT_OBJECT_0 + count) means matching queue input is available.
    Va wait_for_input(Call& c, unsigned count, unsigned mask, unsigned flags, unsigned timeout,
                      const std::function<Va(unsigned)>& poll);

    // USER threading. Every guest thread gets a message queue on first use;
    // a window belongs to the thread that created it. `count` reports the
    // live guest threads, so a lone thread waiting for input that nothing
    // can produce fails instead of hanging. thread_exit runs in the ending
    // thread (its windows are destroyed as by DestroyWindow); after the
    // thread is gone, thread_released drops its queue, timers and any
    // window left, and releases threads still sending to it.
    void bind_threads(std::function<std::size_t()> count);
    void thread_exit(Call& call);
    void thread_released(unsigned thread);

    // Service slots for the window procedures of the built-in classes, so
    // guest code can call the addresses GetClassInfo reports.
    void bind_procedures(const std::function<Va(std::string_view library, std::string_view name)>& allocate);

    // Shell_NotifyIconA/W: the notification area icons of this process. They
    // are not drawn; a script can click them (GuiCommand::Target::Tray).
    bool notify_icon(Call& c, bool wide);

    // File dialogs share the guest process's drive and current directory.
    void bind_files(Files& files);

    // Services outside USER32 and GDI32 that RichEdit's COM objects use. The
    // font, key state and drawing hooks are filled in here.
    void bind_richedit(richedit::Hooks hooks);

    // Shell pickers share the standard dialog's explicit offscreen events.
    struct FolderHooks {
        std::function<void(Va,bool,std::u16string_view)> notify;
        std::function<std::optional<std::u16string>(bool,bool,Va)> selection;
    };
    unsigned choose_path(Call&, Va owner, std::u16string_view title,
                         std::u16string_view action, std::u16string& field, std::u16string_view label,
                         const FolderHooks* folder = nullptr);
    unsigned confirm_replace(Call&, Va owner, std::u16string_view path);

    // Safe for shell lookups on workers. This does not create a host DC,
    // start AppKit or touch a window. Only the returned HICON is owned.
    shell_images::Handles shell_icon(shell_images::Glyph glyph, unsigned flags);
    Va shell_list(int side);
    void bind_shell_lists(std::function<Va(int side)> allocate);
    Va shell_glyph(shell_images::Glyph glyph, int width, int height);

    // A native compositor may borrow a DC only for a synchronous draw on
    // the GUI thread. Neither the surface nor the clip may escape the visit.
    bool with_dc(Va handle, const std::function<void(const gdi::Target&,gdi::Bitmaps&)>& visit);

    // Stable guest HWND behind a live window DC. Memory, desktop and
    // released DCs cannot be used as native presentation targets.
    Va window_for_dc(Va handle) const;

    // Empty data queries the client extent. Otherwise consume a complete
    // top-down frame into the guest's hidden backing surface synchronously.
    bool present_window(Va window, unsigned& width, unsigned& height, bool bgra,
                        std::span<const std::byte> data);

    // Host-only startup opt-in. The optional endpoint can consume frames
    // and supply input without ordering a native panel.
    void show_window(bool enabled, std::shared_ptr<presentation::Endpoint> endpoint = {});

    // A system DLL that registers window classes (riched20, msftedit,
    // riched32) was loaded.
    void library_loaded(std::string_view library, Va base);

    // DirectInput reads devices, not messages. `observe` runs inside USER
    // and must not call back into it.
    void observe_input(std::function<void(const InputEvent&)> observe);
    // While `window` is in front, no messages come from the mouse or the
    // keyboard, and the pointer is hidden. Zero ends that.
    void claim_input(bool mouse, Va window);

    void script(std::vector<GuiCommand> commands);
    std::size_t pending_script() const;

private:
    struct Impl;
    Impl& ensure();
    Impl* current() const noexcept { return impl_ptr_.load(std::memory_order_acquire); }
    ResourceApi* resources_{};
    Files* files_{};
    std::function<std::size_t()> thread_count_;
    std::function<Va(std::string_view, std::string_view)> register_service_;
    std::function<Va(int)> shell_lists_;
    std::function<void(const InputEvent&)> observe_input_;
    std::optional<richedit::Hooks> pending_richedit_;
    std::vector<GuiCommand> pending_commands_;
    bool pending_show_window_{};
    std::shared_ptr<presentation::Endpoint> pending_endpoint_;
    Va pending_user_module_{}, pending_common_module_{};
    std::uint32_t pending_common_controls_{};
    Va pending_own_mouse_{}, pending_own_keys_{};
    mutable std::mutex init_mutex_;
    std::atomic<Impl*> impl_ptr_{};
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
