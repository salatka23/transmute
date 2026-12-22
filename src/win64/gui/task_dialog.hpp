#pragma once

#include "win64/gui/dialogs.hpp"

#include <map>

namespace transmute::win64::dialogs {

// TASKDIALOGCONFIG is packed to one byte even on Win64. Read the fields
// at their wire offsets so unaligned guest addresses never become C++ refs.
struct Task {
    struct Choice {
        Word id{};
        std::u16string label;
        bool enabled{true};
    };
    Va parent{}, callback{}, cookie{};
    Word flags{}, radio{};
    Word preferred{};              // the default button; 0 for the first one
    Word timeout{};                // milliseconds; 0 for none
    Va icon{};                     // the number of a system icon
    bool checked{};
    std::u16string title, instruction, content, verification;
    std::vector<Choice> buttons, radios;
    static constexpr Word invalid = 0x80070057u;
    static constexpr Word interactive = 0x800705b3u;
    static constexpr Va timer = 1;
    static constexpr Word timed_out = 32000; // MB_TIMEDOUT

    static Task parse(Call& c, ResourceApi* resources, Va scratch) {
        const auto address = c.arg(0);
        auto word = [&](Va offset) { return c.memory.read<Word>(address + offset); };
        auto pointer = [&](Va offset) { return c.memory.read<Va>(address + offset); };
        if (!address || word(0) != 160) throw Invalid{87};
        const auto module = pointer(12);
        auto string = [&](Va value) {
            if (value > 0xffff) return c.wide(value);
            if (!value) return std::u16string{};
            if (!resources) throw Invalid{1812};
            const std::array<Va, 4> args{module, value, scratch, 0};
            Call query(c.memory, args);
            auto count = resources->dispatch("LoadStringW", query).value();
            if (!count) throw Invalid{1814};
            std::u16string result(count, 0);
            c.memory.read(c.memory.read<Va>(scratch), result.data(), count * 2);
            return result;
        };
        auto choices = [&](Word count, Va array) {
            if (count > 128 || (count && !array)) throw Invalid{87};
            std::vector<Choice> items;
            for (Word i = 0; i < count; ++i) {
                auto p = array + 12 * i;
                auto id = c.memory.read<Word>(p);
                if (!id || std::ranges::find(items, id, &Choice::id) != items.end()) throw Invalid{87};
                items.push_back({id, string(c.memory.read<Va>(p + 4))});
            }
            return items;
        };
        Task t;
        t.parent = pointer(4);
        t.flags = word(20);
        t.title = string(pointer(28));
        t.instruction = string(pointer(44));
        t.content = string(pointer(52));
        t.buttons = choices(word(60), pointer(64));
        t.radios = choices(word(76), pointer(80));
        t.radio = word(88);
        if (!t.radio && !t.radios.empty() && !(t.flags & 0x4000)) t.radio = t.radios.front().id;
        t.verification = string(pointer(92));
        t.checked = t.flags & 0x100;
        t.preferred = word(72);
        if (const auto stock = pointer(36); !(t.flags & 2)) { // not TDF_USE_HICON_MAIN
            if (stock == 0xffff) t.icon = 32515;      // TD_WARNING_ICON
            else if (stock == 0xfffe) t.icon = 32513; // TD_ERROR_ICON
            else if (stock == 0xfffd) t.icon = 32516; // TD_INFORMATION_ICON
        }
        t.callback = pointer(140);
        t.cookie = pointer(148);
        const auto common = word(24);
        if (common & ~0x3fu) throw Invalid{87};
        constexpr Word ids[]{1, 6, 7, 2, 4, 8};
        constexpr const char16_t* labels[]{u"OK", u"Yes", u"No", u"Cancel", u"Retry", u"Close"};
        for (unsigned i = 0; i < std::size(ids); ++i)
            if (common & (1u << i)) t.buttons.push_back({ids[i], labels[i]});
        if (t.buttons.empty()) t.buttons.push_back({1, u"OK"});
        return t;
    }

    Word notify(Call& c, Va hwnd, Word id, Va first = 0, Va second = 0) {
        if (!callback) return 0;
        return Word(c.callback(callback, std::array<Va, 5>{hwnd, id, first, second, cookie}));
    }

    std::optional<Va> message(Call& c, Va hwnd, State& state, Word id, Va first, Va second) {
        if (id == 0x113 && first == timer && timeout && !state.result) {
            state.result = timed_out;
            return 0;
        }
        if (id == 0x111) { // WM_COMMAND from a child control
            if ((first >> 16) & 0xffff) return 0;
            first &= 0xffff;
            if (first == 0xfffe) return message(c, hwnd, state, 0x471, !checked, 0);
            // A box with one button closes with it, whatever the user presses.
            if (first == 2 && buttons.size() == 1) first = buttons.front().id;
            id = std::ranges::find(radios, first, &Choice::id) == radios.end() ? 0x466 : 0x46e;
        }
        if (id == 0x471) { // TDM_CLICK_VERIFICATION
            if (!verification.empty()) {
                checked = first != 0;
                notify(c, hwnd, 8, checked);
            }
            return 0;
        }
        if (id != 0x466 && id != 0x46e && id != 0x46f && id != 0x470) return {};
        auto& choices = id == 0x466 || id == 0x46f ? buttons : radios;
        auto at = std::ranges::find(choices, Word(first), &Choice::id);
        if (at == choices.end()) return 0;
        if (id == 0x46f || id == 0x470) { at->enabled = second != 0; return 0; }
        if (!at->enabled || state.result) return 0;
        if (id == 0x46e) {
            radio = Word(first);
            notify(c, hwnd, 6, radio);
        } else if (notify(c, hwnd, 2, Word(first)) != 1 && !state.result) {
            // S_FALSE from TDN_BUTTON_CLICKED explicitly vetoes closing.
            state.result = Word(first);
        }
        return 0;
    }
};

} // namespace transmute::win64::dialogs
