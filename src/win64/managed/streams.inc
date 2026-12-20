// MemoryStream always references a real managed byte[]. An exposed buffer
// aliases subsequent writes; growing an expandable stream replaces it rather
// than resizing an array that may have escaped to user code.
    StreamState& stream_state(Value self, bool writing = false) {
        auto& item = object(self,Item::Stream);
        if (!item.stream) fail("uninitialized managed stream");
        auto& state = *item.stream;
        if (!state.open) fault("System.ObjectDisposedException","closed stream");
        if (writing && !state.writable) fault("System.NotSupportedException","stream is read-only");
        return state;
    }
    void stream_ctor(const Method& m, std::span<const Value> args) {
        const auto self = args[0];
        auto& owner = object(self,Item::Stream);
        if (owner.stream) fail("repeated stream constructor");
        heap_.grow(self,sizeof(StreamState));
        owner.stream = std::make_unique<StreamState>();
        auto& state = *owner.stream;
        if (args.size() == 1 || (args.size() == 2 && m.signature.args[0].kind == I4)) {
            const auto capacity = args.size() == 2 ? nonnegative(args[1]) : 0;
            state.expandable = state.exposed = true;
            owner.inner = sequence(capacity,{U1});
            state.capacity = static_cast<Word>(capacity);
            return;
        }
        if (args.size() < 2 || args.size() > 6) fail("unsupported memory stream constructor");
        const auto& array = require_array(args[1]);
        if (array.content.kind != U1) fail("invalid stream buffer type");
        owner.inner = args[1];
        if (args.size() <= 3) {
            state.length = state.capacity = static_cast<Word>(array.elements.size());
            if (args.size() == 3) state.writable = args[2].integer() != 0;
        } else {
            const auto start = nonnegative(args[2]), count = nonnegative(args[3]);
            check_range(array.elements.size(),start,count);
            state.origin = static_cast<Word>(start);
            state.length = state.capacity = static_cast<Word>(count);
            if (args.size() >= 5) state.writable = args[4].integer() != 0;
            if (args.size() == 6) state.exposed = args[5].integer() != 0;
        }
    }
    static Word available(const StreamState& state) {
        return state.length > state.position ? state.length-state.position : 0;
    }
    void stream_reserve(Value self, Va size, bool exact = false) {
        auto& item = object(self,Item::Stream);
        auto& state = *item.stream;
        if (!exact && size <= state.capacity) return;
        if (size < state.length) fault("System.ArgumentOutOfRangeException","capacity below stream length");
        if (size == state.capacity) return;
        if (!state.expandable) fault("System.NotSupportedException","fixed stream capacity");
        if (!exact) size = std::max<Va>(size,std::max<Va>(256,2ull*state.capacity));
        const auto replacement = sequence(size,{U1});
        const auto& old = require_array(item.inner).elements;
        auto& fresh = require_array(replacement).elements;
        std::copy_n(old.begin()+state.origin,state.length,fresh.begin());
        item.inner = replacement;
        state.capacity = static_cast<Word>(size);
    }
    Value stream_snapshot(Value self) {
        auto& item = object(self,Item::Stream);
        const auto& state = *item.stream;
        const auto result = sequence(state.length,{U1});
        const auto& source = require_array(item.inner).elements;
        auto& dest = require_array(result).elements;
        std::copy_n(source.begin()+state.origin,state.length,dest.begin());
        return result;
    }
    void stream_write(Value self, Bytes bytes) {
        auto& state = stream_state(self,true);
        if (state.file) return file_stream_write(state,bytes);
        const Va end = state.position+bytes.size();
        if (end > INT32_MAX-state.origin) fault("System.IO.IOException","stream too long");
        stream_reserve(self,end);
        auto& dest = require_array(object(self).inner).elements;
        if (state.position > state.length)
            std::fill(dest.begin()+state.origin+state.length,dest.begin()+state.origin+state.position,Value::i4(0));
        for (auto byte : bytes) dest[state.origin+state.position++] = Value::i4(byte);
        state.length = std::max(state.length,state.position);
    }
    std::vector<Byte> stream_read(Value self, Va count) {
        auto& state = stream_state(self);
        if (state.file) return file_stream_read(state,count);
        const auto& source = require_array(object(self).inner).elements;
        std::vector<Byte> result(std::min<Va>(count,available(state)));
        for (auto& byte : result) byte = static_cast<Byte>(source[state.origin+state.position++].integer());
        return result;
    }
    Value stream_api(const Method& m, std::span<const Value> args) {
        if (!m.signature.instance || args.empty()) fail("invalid stream call");
        const auto self = args[0];
        const auto& name = m.name;
        if (name == ".ctor") {
            if (m.type == "System.IO.FileStream") file_stream_ctor(m,args);
            else stream_ctor(m,args);
            return {};
        }
        auto& owner = object(self,Item::Stream);
        if (!owner.stream) fail("uninitialized stream");
        auto& state = *owner.stream;
        if (args.size() == 1) {
            if (name == "Dispose" || name == "Close") {
                close_stream(state);
                return {};
            }
            if (name == "get_CanRead") return Value::i4(state.open && state.readable);
            if (name == "get_CanSeek") return Value::i4(state.open);
            if (state.file_backed && name == "get_Name") return owner.inner;
            if (state.file_backed && name == "get_IsAsync") return Value::i4(0);
            if (!state.file_backed && name == "Flush") return {};
            if (name == "get_CanWrite") return Value::i4(state.open && state.writable);
            if (name == "get_CanTimeout") return Value::i4(0);
            if (name == "GetBuffer") {
                if (!state.exposed) fault("System.UnauthorizedAccessException","inaccessible stream buffer");
                return owner.inner;
            }
            if (name == "ToArray" && !state.file_backed) return stream_snapshot(self);
        }
        stream_state(self);
        if (state.file && name == "Flush" && (args.size() == 1 || args.size() == 2)) {
            if (state.writable && (args.size() == 1 || args[1].bits)) cursor_action(state,StreamAction::Flush);
            return {};
        }
        if (args.size() == 1) {
            if (name == "get_Length")
                return {state.file ? cursor_action(state,StreamAction::Length) : state.length,Kind::Long};
            if (name == "get_Position") return {stream_position(state),Kind::Long};
            if (name == "get_Capacity" && !state.file) return Value::i4(state.capacity);
            if (name == "ReadByte") {
                if (state.file) {
                    const auto byte = file_stream_read(state,1);
                    return Value::i4(byte.empty() ? UINT32_MAX : byte[0]);
                }
                if (!available(state)) return Value::i4(UINT32_MAX);
                return require_array(owner.inner).elements[state.origin+state.position++];
            }
        }
        if (args.size() == 2 && (name == "set_Position" || name == "SetLength" || name == "set_Capacity")) {
            const auto size = nonnegative(args[1]);
            if (state.file) {
                if (name == "set_Position") file_seek(state,static_cast<std::int64_t>(size),0);
                else if (name == "SetLength") {
                    stream_state(self,true);
                    if (size < state.append_floor) fault("System.IO.IOException","truncate before append start");
                    cursor_action(state,StreamAction::SetLength,static_cast<std::int64_t>(size));
                    if (stream_position(state) > size) restore_position(state,size);
                } else fail("unsupported file stream capacity");
                return {};
            }
            if (size > INT32_MAX-state.origin) fault("System.ArgumentOutOfRangeException","invalid stream length");
            if (name == "set_Position") state.position = static_cast<Word>(size);
            else if (name == "set_Capacity") stream_reserve(self,size,true);
            else {
                stream_state(self,true);
                stream_reserve(self,size);
                if (size > state.length) {
                    auto& data = require_array(owner.inner).elements;
                    std::fill(data.begin()+state.origin+state.length,data.begin()+state.origin+size,Value::i4(0));
                }
                state.length = static_cast<Word>(size);
                state.position = std::min(state.position,state.length);
            }
            return {};
        }
        if (name == "Seek" && args.size() == 3) {
            const auto offset = args[1].integer(), origin = args[2].integer();
            if (state.file) return {file_seek(state,offset,origin),Kind::Long};
            if (origin < 0 || origin > 2) fault("System.ArgumentException","invalid seek origin");
            const auto base = origin == 0 ? 0 : origin == 1 ? state.position : state.length;
            if (offset < -static_cast<std::int64_t>(base)) fault("System.IO.IOException","seek before stream");
            if (offset > INT32_MAX-state.origin-base) fault("System.ArgumentOutOfRangeException","seek too large");
            state.position = static_cast<Word>(offset+base);
            return {state.origin+state.position,Kind::Long};
        }
        if (name == "WriteByte" && args.size() == 2) {
            const Byte value = static_cast<Byte>(args[1].integer());
            stream_write(self,{&value,1});
            return {};
        }
        if ((name == "Write" || name == "Read") && args.size() == 4) {
            auto& target = require_array(args[1]);
            if (target.content.kind != U1) fail("expected byte array buffer");
            const auto start = nonnegative(args[2]), count = nonnegative(args[3]);
            check_range(target.elements.size(),start,count);
            if (name == "Write") {
                std::vector<Byte> bytes(count);
                for (std::size_t i = 0; i < count; ++i) bytes[i] = static_cast<Byte>(target.elements[start+i].integer());
                stream_write(self,bytes);
                return {};
            }
            const auto bytes = stream_read(self,count);
            for (std::size_t i = 0; i < bytes.size(); ++i) target.elements[start+i] = Value::i4(bytes[i]);
            return Value::i4(bytes.size());
        }
        if ((name == "CopyTo" || name == "WriteTo") && (args.size() == 2 || args.size() == 3)) {
            if (args[1] == Value::ref()) fault("System.ArgumentNullException","null destination stream");
            if (args.size() == 3 && args[2].integer() <= 0)
                fault("System.ArgumentOutOfRangeException","invalid copy buffer size");
            stream_state(args[1],true);
            if (state.file) {
                if (name != "CopyTo") fail("unsupported FileStream copy method");
                const auto position = stream_position(state), length = cursor_action(state,StreamAction::Length);
                const Va chunk = args.size() == 3 ? std::min<Va>(65536,args[2].bits) : 65536;
                // Bound the loop by the initially available bytes, even if
                // the destination aliases a file being read.
                for (Va left = length > position ? length-position : 0; left;) {
                    const auto bytes = stream_read(self,std::min(chunk,left));
                    if (bytes.empty()) break;
                    stream_write(args[1],bytes);
                    left -= bytes.size();
                }
                return {};
            }
            const auto old = state.position;
            if (name == "WriteTo") state.position = 0;
            const auto bytes = stream_read(self,state.length);
            if (name == "WriteTo") state.position = old;
            stream_write(args[1],bytes);
            return {};
        }
        fail("unsupported stream member " + name);
    }
