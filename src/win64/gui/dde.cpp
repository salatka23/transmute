#include "win64/gui/dde.hpp"
#include "win64/gui/scratch.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace transmute::win64::dde {
namespace {

using Word = std::uint32_t;

constexpr Word no_error = 0, invalid_parameter = 0x4006, no_conversation = 0x400a, not_processed = 0x4009,
               unadvised = 0x4010, busy = 0x4001, not_initialized = 0x4003;
constexpr Word xtyp_connect = 0x1062, xtyp_connect_confirm = 0x8072, xtyp_disconnect = 0x80c2,
               xtyp_execute = 0x4050, xtyp_poke = 0x4090, xtyp_request = 0x20b0, xtyp_advstart = 0x1030,
               xtyp_advstop = 0x8040, xtyp_advreq = 0x2022, xtyp_advdata = 0x4010, xtyp_register = 0x80a2,
               xtyp_unregister = 0x80d2;
constexpr Word fack = 0x8000, fbusy = 0x4000;
constexpr Word app_owned = 1;

constexpr std::string_view names[]{
    "DdeInitializeW", "DdeInitializeA", "DdeUninitialize", "DdeCreateStringHandleW", "DdeCreateStringHandleA",
    "DdeFreeStringHandle", "DdeKeepStringHandle", "DdeQueryStringW", "DdeQueryStringA", "DdeCmpStringHandles",
    "DdeCreateDataHandle", "DdeGetData", "DdeAccessData", "DdeUnaccessData", "DdeFreeDataHandle", "DdeAddData", "DdeGetLastError", "DdeNameService",
    "DdeConnect", "DdeDisconnect", "DdeClientTransaction", "DdePostAdvise", "DdeQueryConvInfo",
    "DdeAbandonTransaction", "DdeEnableCallback", "DdeImpersonateClient", "DdeSetUserHandle",
    "PackDDElParam", "UnpackDDElParam", "ReuseDDElParam", "FreeDDElParam"};

struct Instance {
    Va callback{};
    Word flags{}, error{};
    std::vector<Va> services;
};
struct Text { std::u16string text; Word references{}; };
struct Data { std::vector<std::uint8_t> bytes; Va item{}; Word format{}, flags{}; Word owner{};
              Staging* view{}; /* DdeAccessData; released explicitly, because these
              tables outlive the guest memory */ };
struct Conversation { Word instance{}; Va partner{}, service{}, topic{}; bool client{}; };
struct Link { Va client_conversation{}, item{}; Word format{}; };

struct State {
    std::mutex lock;
    std::map<Word, Instance> instances;
    std::map<Va, Text> strings;
    std::map<Va, Data> datas;
    std::map<Va, Conversation> conversations;
    std::vector<Link> links;
    std::map<Va, std::pair<Va, Va>> packed;
};
State& state() { // created on first use, not at launch
    static State value;
    return value;
}
Word next_instance = 0x5da00;
Va next_string = 0xc000, next_data = 0x5db0000, next_conversation = 0x5dc0000, next_packed = 0x5de0000;

std::u16string fold(std::u16string text) {
    for (auto& ch : text) if (ch >= 'a' && ch <= 'z') ch = char16_t(ch - 32);
    return text;
}

Va make_string(const std::u16string& text) {
    auto& strings = state().strings;
    const auto key = fold(text);
    for (auto& [id, entry] : strings)
        if (fold(entry.text) == key) { ++entry.references; return id; }
    if (next_string > 0xffff) next_string = 0xc000;
    while (strings.contains(next_string)) ++next_string;
    strings[next_string] = {text, 1};
    return next_string++;
}

bool is_packed(Word message) { return message == 0x3e4 || message == 0x3e2 || message == 0x3e5 || message == 0x3e7; }

std::u16string read_text(Call& c, Va address, bool wide) {
    if (wide) return c.wide(address, 256);
    std::u16string out;
    for (unsigned char ch : c.narrow(address, 256)) out.push_back(char16_t(ch));
    return out;
}

} // namespace

bool supports(std::string_view name) {
    return std::ranges::find(names, name) != std::end(names);
}

std::optional<Va> dispatch(std::string_view name, Call& c) {
    if (!supports(name)) return std::nullopt;
    auto& [lock, instances, strings, datas, conversations, links, packed] = state();
    std::unique_lock guard(lock);
    auto instance = [&](Va id) -> Instance* {
        auto it = instances.find(Word(id));
        return it == instances.end() ? nullptr : &it->second;
    };
    auto failed = [&](Instance* owner, Word error) -> Va {
        if (owner) owner->error = error;
        return 0;
    };
    // Calls a guest DDE callback without holding the service lock.
    auto call = [&](Va callback, Word type, Word format, Va conversation, Va first, Va second, Va data, Va one, Va two) {
        guard.unlock();
        const auto result = c.callback(callback, std::array<Va, 8>{type, format, conversation, first, second, data, one, two});
        guard.lock();
        return result;
    };

    // lParam packing for the DDE window messages.
    if (name == "PackDDElParam") {
        const Word message = Word(c.arg(0));
        if (!is_packed(message)) return (c.arg(1) & 0xffff) | ((c.arg(2) & 0xffff) << 16);
        packed[next_packed] = {c.arg(1), c.arg(2)};
        return next_packed++;
    }
    if (name == "UnpackDDElParam") {
        const Word message = Word(c.arg(0));
        Va low{}, high{};
        if (is_packed(message)) {
            auto it = packed.find(c.arg(1));
            if (it == packed.end()) return 0;
            std::tie(low, high) = it->second;
        } else if (message == 0x3e8) {
            high = c.arg(1); // WM_DDE_EXECUTE carries the command handle itself
        } else {
            low = c.arg(1) & 0xffff;
            high = (c.arg(1) >> 16) & 0xffff;
        }
        if (c.arg(2)) c.memory.write<Va>(c.arg(2), low);
        if (c.arg(3)) c.memory.write<Va>(c.arg(3), high);
        return 1;
    }
    if (name == "FreeDDElParam") {
        if (is_packed(Word(c.arg(0)))) packed.erase(c.arg(1));
        return 1;
    }
    if (name == "ReuseDDElParam") {
        // (lParam, message in, message out, low, high)
        const bool in = is_packed(Word(c.arg(1))), out = is_packed(Word(c.arg(2)));
        if (in && out) {
            auto it = packed.find(c.arg(0));
            if (it == packed.end()) return 0;
            it->second = {c.arg(3), c.arg(4)};
            return c.arg(0);
        }
        if (in) packed.erase(c.arg(0));
        if (!out) return (c.arg(3) & 0xffff) | ((c.arg(4) & 0xffff) << 16);
        packed[next_packed] = {c.arg(3), c.arg(4)};
        return next_packed++;
    }

    if (name.starts_with("DdeInitialize")) {
        // (instance in/out, callback, commands, reserved)
        if (!c.arg(0) || !c.arg(1) || c.arg(3)) return invalid_parameter;
        const Word existing = c.memory.read<Word>(c.arg(0));
        if (existing) {
            auto* owner = instance(existing);
            if (!owner) return invalid_parameter;
            owner->flags = Word(c.arg(2));
            return no_error;
        }
        const Word id = next_instance++;
        instances[id] = {c.arg(1), Word(c.arg(2)), 0, {}};
        c.memory.write<Word>(c.arg(0), id);
        return no_error;
    }
    if (name == "DdeGetLastError") {
        auto* owner = instance(c.arg(0));
        if (!owner) return not_initialized;
        return std::exchange(owner->error, 0);
    }
    if (name.starts_with("DdeCreateStringHandle")) {
        auto* owner = instance(c.arg(0));
        if (!owner) return 0;
        if (!c.arg(1)) return failed(owner, invalid_parameter);
        const auto text = read_text(c, c.arg(1), name.ends_with('W') && Word(c.arg(2)) != 1004);
        if (text.empty() || text.size() > 255) return failed(owner, invalid_parameter);
        return make_string(text);
    }
    if (name == "DdeFreeStringHandle" || name == "DdeKeepStringHandle") {
        auto* owner = instance(c.arg(0));
        auto it = strings.find(c.arg(1));
        if (!owner || it == strings.end()) return failed(owner, invalid_parameter);
        if (name == "DdeKeepStringHandle") ++it->second.references;
        else if (!--it->second.references) strings.erase(it);
        return 1;
    }
    if (name.starts_with("DdeQueryString")) {
        // (instance, string, buffer, characters, code page): the length without the terminator
        auto it = strings.find(c.arg(1));
        if (!instance(c.arg(0)) || it == strings.end()) return 0;
        const auto& text = it->second.text;
        if (!c.arg(2)) return text.size();
        const auto room = Word(c.arg(3));
        if (!room) return 0;
        const std::size_t n = std::min<std::size_t>(text.size(), room - 1);
        const bool wide = name.ends_with('W') && Word(c.arg(4)) != 1004;
        for (std::size_t i = 0; i < n; ++i) {
            if (wide) c.memory.write<char16_t>(c.arg(2) + 2 * i, text[i]);
            else c.memory.write<char>(c.arg(2) + i, text[i] < 0x80 ? char(text[i]) : '?');
        }
        if (wide) c.memory.write<char16_t>(c.arg(2) + 2 * n, 0);
        else c.memory.write<char>(c.arg(2) + n, 0);
        return n;
    }
    if (name == "DdeCmpStringHandles") {
        if (c.arg(0) == c.arg(1)) return 0;
        if (!c.arg(0)) return Va(-1);
        if (!c.arg(1)) return 1;
        auto a = strings.find(c.arg(0)), b = strings.find(c.arg(1));
        const auto left = a == strings.end() ? std::u16string{} : fold(a->second.text);
        const auto right = b == strings.end() ? std::u16string{} : fold(b->second.text);
        return left < right ? Va(-1) : left == right ? 0 : 1;
    }
    if (name == "DdeCreateDataHandle") {
        // (instance, source, bytes, offset, item, format, commands)
        auto* owner = instance(c.arg(0));
        if (!owner) return 0;
        const Word size = Word(c.arg(2)), offset = Word(c.arg(3));
        if (size > (64u << 20)) return failed(owner, 0x4008); // DMLERR_MEMORY_ERROR
        Data data{std::vector<std::uint8_t>(std::size_t(offset) + size), c.arg(4), Word(c.arg(5)), Word(c.arg(6)), Word(c.arg(0))};
        if (c.arg(1) && size) c.memory.read(c.arg(1), data.bytes.data() + offset, size);
        datas[next_data] = std::move(data);
        return next_data++;
    }
    if (name == "DdeAddData") {
        // (data, source, bytes, offset): grows as needed
        auto it = datas.find(c.arg(0));
        if (it == datas.end() || !c.arg(1)) return 0;
        const Word size = Word(c.arg(2)), offset = Word(c.arg(3));
        if (std::size_t(offset) + size > (64u << 20)) return 0;
        if (it->second.bytes.size() < std::size_t(offset) + size) it->second.bytes.resize(std::size_t(offset) + size);
        c.memory.read(c.arg(1), it->second.bytes.data() + offset, size);
        return c.arg(0);
    }
    if (name == "DdeGetData") {
        // (data, destination, maximum, offset): bytes copied, or the size
        auto it = datas.find(c.arg(0));
        if (it == datas.end()) return 0;
        const auto& bytes = it->second.bytes;
        const Word offset = Word(c.arg(3));
        if (offset > bytes.size()) return 0;
        const std::size_t available = bytes.size() - offset;
        if (!c.arg(1)) return available;
        const std::size_t n = std::min<std::size_t>(available, Word(c.arg(2)));
        c.memory.write(c.arg(1), bytes.data() + offset, n);
        return n;
    }
    if (name == "DdeAccessData") { // (data, size*): a view until DdeUnaccessData
        auto it = datas.find(c.arg(0));
        if (it == datas.end()) return 0;
        auto& data = it->second;
        if (!data.view) {
            data.view = new Staging(c.memory, data.bytes.size());
            c.memory.write(data.view->address, data.bytes.data(), data.bytes.size());
        }
        if (c.arg(1)) c.memory.write(c.arg(1), Word(data.bytes.size()));
        return data.view->address;
    }
    if (name == "DdeUnaccessData") {
        auto it = datas.find(c.arg(0));
        if (it == datas.end()) return 0;
        if (it->second.view) { // the owner may have written through the view
            c.memory.read(it->second.view->address, it->second.bytes.data(), it->second.bytes.size());
            delete std::exchange(it->second.view, nullptr);
        }
        return 1;
    }
    if (name == "DdeFreeDataHandle") {
        auto it = datas.find(c.arg(0));
        if (it == datas.end()) return 0;
        delete it->second.view;
        datas.erase(it);
        return 1;
    }
    if (name == "DdeEnableCallback" || name == "DdeSetUserHandle" || name == "DdeAbandonTransaction") {
        auto* owner = instance(c.arg(0));
        if (!owner) return 0;
        return 1; // callbacks are always enabled; transactions are synchronous
    }
    if (name == "DdeImpersonateClient") return 0;
    if (name == "DdeNameService") {
        // (instance, service, reserved, DNS_REGISTER 1 / UNREGISTER 2 / FILTERON 4 / FILTEROFF 8)
        auto* owner = instance(c.arg(0));
        if (!owner) return 0;
        const Word command = Word(c.arg(3));
        const Va service = c.arg(1);
        if (command & 1) {
            if (!strings.contains(service)) return failed(owner, invalid_parameter);
            if (std::ranges::find(owner->services, service) == owner->services.end()) {
                owner->services.push_back(service);
                ++strings[service].references;
            }
            // Other instances hear of the registration through XTYP_REGISTER.
            std::vector<Va> others;
            for (auto& [id, other] : instances)
                if (id != Word(c.arg(0)) && !(other.flags & 0x10)) others.push_back(other.callback); // not CLIENTONLY
            for (auto callback : others) call(callback, xtyp_register, 0, 0, service, service, 0, 0, 0);
        } else if (command & 2) {
            auto* again = instance(c.arg(0));
            if (!again) return 0;
            auto& list = again->services;
            auto drop = [&](Va s) {
                if (auto it = strings.find(s); it != strings.end() && !--it->second.references) strings.erase(it);
            };
            if (!service) { for (auto s : list) drop(s); list.clear(); }
            else if (auto it = std::ranges::find(list, service); it != list.end()) { drop(*it); list.erase(it); }
            std::vector<Va> others;
            for (auto& [id, other] : instances)
                if (id != Word(c.arg(0))) others.push_back(other.callback);
            for (auto callback : others) call(callback, xtyp_unregister, 0, 0, service, service, 0, 0, 0);
        } else if (!(command & 12)) return failed(owner, invalid_parameter);
        return 1;
    }
    if (name == "DdeConnect") {
        // (instance, service, topic, CONVCONTEXT)
        auto* owner = instance(c.arg(0));
        if (!owner) return 0;
        const Va service = c.arg(1), topic = c.arg(2);
        std::vector<std::pair<Word, Va>> servers;
        for (auto& [id, other] : instances)
            for (auto s : other.services)
                if (!service || s == service) { servers.emplace_back(id, s); break; }
        for (auto [server, service_name] : servers) {
            auto* host = instance(server);
            if (!host) continue;
            const auto accepted = call(host->callback, xtyp_connect, 0, 0, topic, service_name, 0, c.arg(3),
                                       server == Word(c.arg(0)));
            if (!accepted || !instance(server) || !instance(c.arg(0))) continue;
            const Va mine = next_conversation++, theirs = next_conversation++;
            conversations[mine] = {Word(c.arg(0)), theirs, service_name, topic, true};
            conversations[theirs] = {server, mine, service_name, topic, false};
            for (Va s : {service_name, topic}) if (auto it = strings.find(s); it != strings.end()) it->second.references += 2;
            call(instance(server)->callback, xtyp_connect_confirm, 0, theirs, topic, service_name, 0, 0,
                 server == Word(c.arg(0)));
            return mine;
        }
        return failed(instance(c.arg(0)), no_conversation);
    }
    auto release_conversation = [&](Va id) {
        auto it = conversations.find(id);
        if (it == conversations.end()) return;
        for (Va s : {it->second.service, it->second.topic})
            if (auto text = strings.find(s); text != strings.end() && !--text->second.references) strings.erase(text);
        std::erase_if(links, [&](const Link& l) { return l.client_conversation == id; });
        conversations.erase(it);
    };
    if (name == "DdeDisconnect") {
        auto it = conversations.find(c.arg(0));
        if (it == conversations.end()) return 0;
        const auto partner = it->second.partner;
        release_conversation(c.arg(0));
        if (auto other = conversations.find(partner); other != conversations.end()) {
            const auto callback = instance(other->second.instance) ? instance(other->second.instance)->callback : 0;
            release_conversation(partner);
            if (callback) call(callback, xtyp_disconnect, 0, partner, 0, 0, 0, 0, 0);
        }
        return 1;
    }
    if (name == "DdeQueryConvInfo") return 0;
    if (name == "DdeUninitialize") {
        const Word id = Word(c.arg(0));
        if (!instance(id)) return 0;
        std::vector<Va> mine;
        for (auto& [conv, entry] : conversations) if (entry.instance == id) mine.push_back(conv);
        for (auto conv : mine) {
            auto it = conversations.find(conv);
            if (it == conversations.end()) continue;
            const auto partner = it->second.partner;
            release_conversation(conv);
            if (auto other = conversations.find(partner); other != conversations.end()) {
                const auto callback = instance(other->second.instance) ? instance(other->second.instance)->callback : 0;
                release_conversation(partner);
                if (callback) call(callback, xtyp_disconnect, 0, partner, 0, 0, 0, 0, 0);
            }
        }
        if (auto* owner = instance(id))
            for (auto s : owner->services)
                if (auto text = strings.find(s); text != strings.end() && !--text->second.references) strings.erase(text);
        std::erase_if(datas, [&](const auto& entry) { return entry.second.owner == id; });
        instances.erase(id);
        return 1;
    }
    if (name == "DdePostAdvise") {
        // (instance, topic, item): the server's data goes to every advise link.
        const Word id = Word(c.arg(0));
        auto* owner = instance(id);
        if (!owner) return 0;
        std::vector<std::pair<Link, Va>> due; // link and server conversation
        for (const auto& link : links) {
            auto client = conversations.find(link.client_conversation);
            if (client == conversations.end()) continue;
            auto server = conversations.find(client->second.partner);
            if (server == conversations.end() || server->second.instance != id) continue;
            if ((c.arg(1) && client->second.topic != c.arg(1)) || (c.arg(2) && link.item != c.arg(2))) continue;
            due.emplace_back(link, client->second.partner);
        }
        for (auto [link, server_conv] : due) {
            auto server = conversations.find(server_conv);
            if (server == conversations.end() || !instance(id)) continue;
            const auto topic = server->second.topic;
            const auto data = call(instance(id)->callback, xtyp_advreq, link.format, server_conv, topic, link.item, 0, 1, 0);
            if (!data) continue;
            auto client = conversations.find(link.client_conversation);
            if (client == conversations.end()) { datas.erase(data); continue; }
            auto* receiver = instance(client->second.instance);
            if (receiver) call(receiver->callback, xtyp_advdata, link.format, link.client_conversation, topic, link.item, data, 0, 0);
            if (auto it = datas.find(data); it != datas.end() && !(it->second.flags & app_owned)) datas.erase(it);
        }
        return 1;
    }
    // DdeClientTransaction(data, bytes, conversation, item, format, type, timeout, result)
    auto client = conversations.find(c.arg(2));
    if (client == conversations.end() || !client->second.client) return 0;
    auto* owner = instance(client->second.instance);
    const Word type = Word(c.arg(5)), format = Word(c.arg(4)), timeout = Word(c.arg(6));
    if (timeout == 0xffffffff) return failed(owner, invalid_parameter); // asynchronous transactions are not offered
    auto server = conversations.find(client->second.partner);
    if (server == conversations.end()) return failed(owner, no_conversation);
    auto* host = instance(server->second.instance);
    if (!host) return failed(owner, no_conversation);
    const Va server_conv = client->second.partner, topic = client->second.topic, item = c.arg(3);
    Va data{};
    bool supplied_handle = false;
    if (type == xtyp_execute || type == xtyp_poke) {
        if (Word(c.arg(1)) == 0xffffffff) {
            data = c.arg(0);
            supplied_handle = true;
            if (!datas.contains(data)) return failed(owner, invalid_parameter);
        } else {
            Data copy{std::vector<std::uint8_t>(Word(c.arg(1))), item, format, 0, client->second.instance};
            if (c.arg(0) && !copy.bytes.empty()) c.memory.read(c.arg(0), copy.bytes.data(), copy.bytes.size());
            data = next_data++;
            datas[data] = std::move(copy);
        }
    } else if (type != xtyp_request && type != xtyp_advstop && (type & ~0xcu) != xtyp_advstart) {
        return failed(owner, invalid_parameter);
    }
    const Word base = (type & ~0xcu) == xtyp_advstart ? xtyp_advstart : type; // XTYPF_NODATA, XTYPF_ACKREQ
    const auto answer = call(host->callback, base == xtyp_advstart ? xtyp_advstart : type, format, server_conv, topic,
                             item, data, 0, 0);
    if (data && (!supplied_handle || !(datas.contains(data) && (datas[data].flags & app_owned)))) datas.erase(data);
    if (c.arg(7)) c.memory.write<Word>(c.arg(7), Word(answer & 0xffff));
    if (type == xtyp_request) {
        if (!answer || !datas.contains(answer)) return failed(instance(client->second.instance), not_processed);
        return answer;
    }
    if (base == xtyp_advstart) {
        if (!answer) return failed(instance(client->second.instance), not_processed);
        links.push_back({c.arg(2), item, format});
        return 1;
    }
    if (type == xtyp_advstop) {
        const auto before = links.size();
        std::erase_if(links, [&](const Link& l) { return l.client_conversation == c.arg(2) && l.item == item; });
        return before == links.size() ? failed(instance(client->second.instance), unadvised) : 1;
    }
    if (Word(answer) & fack) return 1;
    return failed(instance(client->second.instance), (Word(answer) & fbusy) ? busy : not_processed);
}

} // namespace transmute::win64::dde
