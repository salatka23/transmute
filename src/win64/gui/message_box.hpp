#pragma once

#include "win64/gui/message_acp.hpp"
#include "win64/gui/task_dialog.hpp"

namespace transmute::win64::dialogs {

// Win64 MSGBOXPARAMS, including pointer-sized context help ID.
struct BoxParams {
    Word size{}, pad{};
    Va owner{}, module{}, text{}, title{};
    Word style{}, reserved{};
    Va icon{}, help{}, callback{};
    Word language{}, tail{};
};
static_assert(sizeof(BoxParams) == 80);

inline Task message_box(Call& c, std::string_view name, ResourceApi* resources, Va scratch) {
    BoxParams box;
    const auto indirect = name.starts_with("MessageBoxIndirect");
    if (indirect) {
        if (!c.arg(0) || c.memory.read<Word>(c.arg(0)) != sizeof(box)) throw Invalid{87};
        box = c.memory.read<BoxParams>(c.arg(0));
    } else {
        box.owner = c.arg(0);
        box.text = c.arg(1);
        box.title = c.arg(2);
        box.style = Word(c.arg(3));
    }
    const auto type = box.style & 15;
    if (type > 6) throw Invalid{87};
    // No service notifications, desktop switching, task-wide modality,
    // user-defined icons or Help callbacks in a process-local message box.
    if ((box.style & (0x200000 | 0x20000 | 0x4000 | 0x2000)) ||
        (box.style & 0xf0) > 0x40) throw Invalid{50};
    auto text = [&](Va value) {
        if (!value) return std::u16string{};
        if (!indirect || value > 0xffff)
            return name.ends_with('W') ? c.wide(value) : acp::decode(c.narrow(value));
        if (!resources) throw Invalid{1812};
        const std::array<Va, 4> args{box.module, value, scratch, 0};
        Call query(c.memory, args);
        const auto count = resources->dispatch("LoadStringW", query).value();
        if (!count) throw Invalid{1814};
        std::u16string result(count, 0);
        c.memory.read(c.memory.read<Va>(scratch), result.data(), count * 2);
        return result;
    };
    constexpr Word choices[][3]{{1}, {1,2}, {3,4,5}, {6,7,2}, {6,7}, {4,2}, {2,10,11}};
    constexpr const char16_t* labels[]{u"", u"OK", u"Cancel", u"Abort", u"Retry", u"Ignore",
                                       u"Yes", u"No", u"", u"", u"Try Again", u"Continue"};
    Task task;
    task.parent = box.owner;
    task.title = box.title ? text(box.title) : u"Error";
    task.content = text(box.text);
    for (auto id : choices[type]) if (id) task.buttons.push_back({id, labels[id]});
    if (const auto at = (box.style >> 8) & 15; at < task.buttons.size()) task.preferred = task.buttons[at].id;
    if (box.style & 0xf0) task.icon = 32512 + ((box.style & 0xf0) >> 4); // IDI_HAND to IDI_ASTERISK
    if (name.starts_with("MessageBoxTimeout") && Word(c.arg(5)) != ~Word{}) task.timeout = std::max(Word(c.arg(5)), 1u);
    return task;
}

} // namespace transmute::win64::dialogs
